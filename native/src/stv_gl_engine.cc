/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * The single-engine-thread / N-views structure follows maplibre_view's
 * gl_map_engine.cc.
 */

#include "stv_gl_engine.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shadertoy/gl_renderer.hpp"
#include "shadertoy/inputs.hpp"
#include "shadertoy/loader.hpp"
#include "shadertoy/program.hpp"

#include "dmabuf_ring.h"
#include "mouse_state.h"
#include "pausable_clock.h"
#include "render_scale.h"
#include "stv_shared_audio.h"

namespace plugin_shadertoy_view {
namespace {

constexpr const char* kTag = "[shadertoy_view] gl:";

// Embedder motion-event actions delivered through IhsPvCallbacks::on_touch.
constexpr int32_t kActionDown = 0;
constexpr int32_t kActionUp = 1;
constexpr int32_t kActionMove = 2;
constexpr int32_t kActionCancel = 3;

constexpr double kDefaultTargetFps = 60.0;
// A shader is not obliged to be cheap; below this the pacing math stops being
// meaningful and a typo like SetTargetFps(0.0001) would park the view for
// hours.
constexpr double kMinTargetFps = 1.0;
constexpr double kMaxTargetFps = 240.0;

// Idle wait when no view is due, so a queued command is picked up promptly.
constexpr auto kIdleWait = std::chrono::milliseconds(50);

// Thread-safe, libc-portable errno text; std::strerror is neither, and this
// runs on the engine thread alongside the platform thread.
std::string ErrnoText(int error_number) {
  return std::generic_category().message(error_number);
}

double ClampFps(double fps) {
  if (!(fps > 0.0)) {  // also catches NaN
    return kDefaultTargetFps;
  }
  return std::clamp(fps, kMinTargetFps, kMaxTargetFps);
}

// Fill iDate: (year, month [0-11], day, seconds since midnight).
void FillDate(shadertoy::ShaderInputs& inputs) {
  const auto now = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
  std::tm local{};
  if (localtime_r(&seconds, &local) == nullptr) {
    return;
  }
  inputs.date_y = static_cast<float>(local.tm_year + 1900);
  inputs.date_m = static_cast<float>(local.tm_mon);
  inputs.date_d = static_cast<float>(local.tm_mday);
  inputs.date_s = static_cast<float>((local.tm_hour * 3600) +
                                     (local.tm_min * 60) + local.tm_sec);
}

// Load a shader from @path into @out: a Shadertoy export/API `.json` becomes a
// full multi-pass program (Common tab, Buffer A..D, channel bindings), and
// anything else is read as a bare Image body. Returns false with a reason in
// @error on an I/O or parse failure.
bool LoadProgramFromPath(const std::string& path,
                         shadertoy::ShaderProgram& out,
                         std::string* error) {
  constexpr std::string_view kJsonSuffix = ".json";
  const bool is_json = path.size() >= kJsonSuffix.size() &&
                       std::string_view(path).substr(
                           path.size() - kJsonSuffix.size()) == kJsonSuffix;
  if (is_json) {
    return shadertoy::LoadShadertoyJsonFile(path, out, error);
  }
  std::string source = shadertoy::LoadShaderFile(path);
  if (source.empty()) {
    if (error != nullptr) {
      *error = "could not read shader file: " + path;
    }
    return false;
  }
  out = shadertoy::MakeSinglePass(std::move(source), path);
  return true;
}

// Forward declaration so Renderable can name the view state it inspects.
struct ViewState;

// Telemetry and the last diagnostic, shared between the engine thread (which
// writes) and any thread calling the control ABI (which reads).
struct SharedState {
  mutable std::mutex mutex;
  StvStats stats{};
  std::string last_error;
};

// Everything about one view that only the engine thread touches.
struct ViewState {
  IhsPlatformView* view{nullptr};
  int32_t id{0};
  IhsPvGrant grant{};

  shadertoy::GlRenderer renderer;
  DmabufRing ring;
  PausableClock clock;
  MouseState mouse;

  // The size the shader renders at: the view's physical size times
  // render_scale. Everything downstream -- the ring, iResolution, the mouse --
  // works in this size; the shell scales the frame up to the view.
  uint32_t width{0};
  uint32_t height{0};
  // The view's physical size, as the resize callback last reported it.
  uint32_t view_width{0};
  uint32_t view_height{0};
  double render_scale{kDefaultRenderScale};
  double logical_width{0.0};
  double logical_height{0.0};
  std::string media_dir;
  // Handle on the process-wide capture device. Held per view so the device is
  // released when the last view using audio goes away, rather than staying
  // open for the life of the process.
  std::shared_ptr<shadertoy::AudioSource> audio;
  // Capture is permitted for this view (policy), and the program running in it
  // actually samples an audio channel (fact). Both must hold to take a handle.
  bool audio_enabled{true};
  bool program_uses_audio{false};

  bool suspended{false};
  bool ring_dirty{true};
  // Set when the ring could not be built at the current size. NOT a permanent
  // state: a resize or a renegotiation sets ring_dirty again, which is the
  // signal to retry. Latching this would strand a view forever on a transient
  // failure — and the first size a platform view is created at is routinely
  // not one a ring can be built at.
  bool inert{false};
  bool has_program{false};
  // Submit failures are logged once per view; a mode switch can fail every
  // frame until the grant is renegotiated, and a per-frame log would bury the
  // rest of the diagnostics.
  bool submit_error_logged{false};

  uint64_t frame{0};
  double target_fps{kDefaultTargetFps};
  std::chrono::steady_clock::time_point next_deadline;

  // Smoothed frame rate for telemetry.
  double fps_estimate{0.0};

  std::shared_ptr<SharedState> shared;
};

// Is there any point servicing @state this pass?
bool Renderable(const ViewState& state) {
  // Parked outside the composited scene: no clock, no GPU.
  if (state.suspended) {
    return false;
  }
  // No size yet. A platform view is created before layout runs, so there is
  // nothing meaningful to allocate a ring for until the first resize.
  if (state.width == 0 || state.height == 0) {
    return false;
  }
  // A previous ring build failed. Retry only once something has changed;
  // otherwise this would re-attempt, and re-log, every frame.
  if (state.inert && !state.ring_dirty) {
    return false;
  }
  // Paused: the ABI promises a held clock stops consuming GPU, and the
  // compositor goes on showing the last buffer submitted. Re-rendering the
  // same frame at 60fps would burn a GPU to produce identical pixels — and it
  // keeps the ring cycling, so a paused view is not even quiescent.
  //
  // ring_dirty still lets one frame through, so a view resized while paused
  // does not sit there showing the old size.
  if (!state.clock.running() && !state.ring_dirty) {
    return false;
  }
  return true;
}

}  // namespace

struct StvGlEngine::Impl {
  // ── Platform-thread side ─────────────────────────────────────────────────
  std::mutex mutex;
  std::condition_variable signal;
  std::deque<std::function<void()>> commands;
  bool running{false};
  std::thread thread;

  // Host EGL objects captured on the platform thread before the engine starts.
  EGLDisplay host_display{EGL_NO_DISPLAY};
  EGLContext host_context{EGL_NO_CONTEXT};
  EGLConfig host_config{nullptr};
  gbm_device* host_gbm{nullptr};

  // Shared telemetry, keyed by view id and reachable from any thread.
  mutable std::mutex shared_mutex;
  std::unordered_map<int32_t, std::shared_ptr<SharedState>> shared_states;

  // ── Engine-thread side ───────────────────────────────────────────────────
  EGLContext context{EGL_NO_CONTEXT};
  EGLSurface surface{EGL_NO_SURFACE};  // 1x1 pbuffer when surfaceless is absent
  std::vector<std::unique_ptr<ViewState>> views;

  void Post(std::function<void()> command) {
    {
      const std::scoped_lock lock(mutex);
      commands.push_back(std::move(command));
    }
    signal.notify_all();
  }

  // Run @command on the engine thread and wait for it. Used by teardown, where
  // returning before the GL objects are gone would race the shell tearing down
  // the EGL display.
  //
  // With no engine thread running — the context never came up, or the last view
  // already stopped it — the command runs inline instead. Waiting on a thread
  // that will never drain the queue would hang the platform thread, and with no
  // engine thread there is nothing to race against. Only the platform thread
  // clears `running`, and it is the caller here, so the check cannot go stale.
  void PostAndWait(const std::function<void()>& command) {
    bool engine_running = false;
    {
      const std::scoped_lock lock(mutex);
      engine_running = running;
    }
    if (!engine_running) {
      command();
      return;
    }

    std::mutex done_mutex;
    std::condition_variable done_signal;
    bool done = false;
    Post([&]() {
      command();
      const std::scoped_lock lock(done_mutex);
      done = true;
      done_signal.notify_all();
    });
    std::unique_lock<std::mutex> lock(done_mutex);
    done_signal.wait(lock, [&]() { return done; });
  }

  [[nodiscard]] ViewState* Find(int32_t id) {
    const auto it = std::ranges::find_if(
        views,
        [id](const std::unique_ptr<ViewState>& v) { return v->id == id; });
    return it == views.end() ? nullptr : it->get();
  }

  // Queue @action against the view owning @id, ignoring it if the view is gone.
  void PostToView(int32_t id, std::function<void(ViewState&)> action) {
    Post([this, id, action = std::move(action)]() {
      if (ViewState* state = Find(id); state != nullptr) {
        action(*state);
      }
    });
  }

  [[nodiscard]] std::shared_ptr<SharedState> SharedFor(int32_t id) const {
    const std::scoped_lock lock(shared_mutex);
    const auto it = shared_states.find(id);
    return it == shared_states.end() ? nullptr : it->second;
  }

  [[nodiscard]] bool MakeContext();
  void DestroyContext();
  void ThreadMain();
  void DrainCommands();
  void RenderView(ViewState& state) const;
  [[nodiscard]] bool EnsureRing(ViewState& state) const;
  // Hand @p state the shared capture device, or take it away, according to
  // its audio_enabled and program_uses_audio.
  //
  // An injected source is "custom" to the renderer, which then leaves Start
  // and Stop to whoever injected it -- so what a view gets is expressed by
  // which source it is handed rather than by calling SetAudioEnabled, which
  // the renderer ignores once a source has been set.
  static void ApplySharedAudio(ViewState& state);

  static void ApplyProgram(ViewState& state,
                           const shadertoy::ShaderProgram& program,
                           int32_t io_result);
  static void PublishStats(const ViewState& state);
};

namespace {

// A view's ring must survive a resize; rebuilding it is the only way to change
// the buffer size, and the previous buffers may still be held by the
// compositor, so the ring waits on their release fences as it tears down.
bool RebuildRing(ViewState& state, EGLDisplay display, gbm_device* host_gbm) {
  // Tell the registry the old buffers are finished with, so it drops their
  // imports instead of caching them for the life of the view. The new ring
  // takes fresh ids, so this is about bounding the cache, not correctness --
  // which is also why a host without ihs_pv_retire_buffer (a weak import)
  // needs nothing in its place. Retiring an id the registry never saw is a
  // no-op, so whether a slot was ever submitted does not matter.
  if (state.ring.ok() && ihs_pv_retire_buffer != nullptr) {
    for (int slot = 0; slot < DmabufRing::kRingSize; ++slot) {
      static_cast<void>(
          ihs_pv_retire_buffer(state.view, state.ring.BufferId(slot)));
    }
  }
  state.ring.Destroy();
  if (state.width == 0 || state.height == 0) {
    return false;
  }
  const bool ok =
      state.ring.Init(display, host_gbm, state.width, state.height,
                      state.grant.format.fourcc, state.grant.format.modifier);
  if (!ok) {
    std::fprintf(stderr,
                 "%s view %d: could not build a %ux%u dma-buf ring; the view "
                 "will not produce frames\n",
                 kTag, state.id, state.width, state.height);
  }
  return ok;
}

}  // namespace

bool StvGlEngine::Impl::MakeContext() {
  if (eglBindAPI(EGL_OPENGL_ES_API) == EGL_FALSE) {
    std::fprintf(stderr, "%s eglBindAPI(ES) failed\n", kTag);
    return false;
  }
  // Share with the shell's context so the buffers this engine allocates are
  // guaranteed importable by the compositor side.
  const std::array<EGLint, 3> attribs{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  context =
      eglCreateContext(host_display, host_config, host_context, attribs.data());
  if (context == EGL_NO_CONTEXT) {
    std::fprintf(stderr, "%s eglCreateContext failed: 0x%x\n", kTag,
                 eglGetError());
    return false;
  }

  // Preferred: no surface at all. Everything renders into FBOs, so a surface
  // would be pure overhead.
  if (eglMakeCurrent(host_display, EGL_NO_SURFACE, EGL_NO_SURFACE, context) ==
      EGL_TRUE) {
    return true;
  }

  // EGL_KHR_surfaceless_context is absent; fall back to a 1x1 pbuffer, which
  // is never drawn to.
  const std::array<EGLint, 5> pbuffer_attribs{EGL_WIDTH, 1, EGL_HEIGHT, 1,
                                              EGL_NONE};
  surface = eglCreatePbufferSurface(host_display, host_config,
                                    pbuffer_attribs.data());
  if (surface == EGL_NO_SURFACE) {
    std::fprintf(stderr,
                 "%s no surfaceless context and no pbuffer config: 0x%x\n",
                 kTag, eglGetError());
    eglDestroyContext(host_display, context);
    context = EGL_NO_CONTEXT;
    return false;
  }
  if (eglMakeCurrent(host_display, surface, surface, context) == EGL_FALSE) {
    std::fprintf(stderr, "%s eglMakeCurrent(pbuffer) failed: 0x%x\n", kTag,
                 eglGetError());
    eglDestroySurface(host_display, surface);
    surface = EGL_NO_SURFACE;
    eglDestroyContext(host_display, context);
    context = EGL_NO_CONTEXT;
    return false;
  }
  return true;
}

void StvGlEngine::Impl::DestroyContext() {
  eglMakeCurrent(host_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (surface != EGL_NO_SURFACE) {
    eglDestroySurface(host_display, surface);
    surface = EGL_NO_SURFACE;
  }
  if (context != EGL_NO_CONTEXT) {
    eglDestroyContext(host_display, context);
    context = EGL_NO_CONTEXT;
  }
}

void StvGlEngine::Impl::DrainCommands() {
  std::deque<std::function<void()>> pending;
  {
    const std::scoped_lock lock(mutex);
    pending.swap(commands);
  }
  for (auto& command : pending) {
    command();
  }
}

bool StvGlEngine::Impl::EnsureRing(ViewState& state) const {
  if (!state.ring_dirty && state.ring.ok()) {
    return true;
  }
  state.ring_dirty = false;
  if (!RebuildRing(state, host_display, host_gbm)) {
    state.inert = true;
    return false;
  }
  state.inert = false;
  state.mouse.SetHeight(static_cast<float>(state.height));
  // Touch arrives in logical pixels; the shader wants physical. The ratio is
  // the only DPR signal available natively — the create size is logical and the
  // resize callback is documented as physical.
  const float scale_x =
      state.logical_width > 0.0
          ? static_cast<float>(static_cast<double>(state.width) /
                               state.logical_width)
          : 1.0F;
  const float scale_y =
      state.logical_height > 0.0
          ? static_cast<float>(static_cast<double>(state.height) /
                               state.logical_height)
          : 1.0F;
  state.mouse.SetScale(scale_x, scale_y);
  return true;
}

void StvGlEngine::Impl::PublishStats(const ViewState& state) {
  if (!state.shared) {
    return;
  }
  const std::scoped_lock lock(state.shared->mutex);
  StvStats& stats = state.shared->stats;
  stats.fps = state.fps_estimate;
  stats.frame = state.frame;
  stats.width = state.width;
  stats.height = state.height;
  stats.renderer =
      static_cast<uint8_t>(state.inert ? STV_RENDERER_NONE : STV_RENDERER_GL);
  stats.paused = static_cast<uint8_t>(state.clock.running() ? 0 : 1);
  stats.suspended = static_cast<uint8_t>(state.suspended ? 1 : 0);
  stats.explicit_sync =
      static_cast<uint8_t>(state.grant.sync == IHS_PV_SYNC_IMPLICIT ? 0 : 1);
}

void StvGlEngine::Impl::RenderView(ViewState& state) const {
  if (!EnsureRing(state) || !state.has_program) {
    return;
  }
  // Acquire blocks on the oldest slot's release fence, which is what paces the
  // loop against the compositor on an explicit-sync grant.
  const int slot = state.ring.Acquire();
  if (slot < 0) {
    return;
  }

  shadertoy::ShaderInputs inputs;
  const double delta = state.clock.Tick();
  inputs.res_x = static_cast<float>(state.width);
  inputs.res_y = static_cast<float>(state.height);
  inputs.res_z = 1.0F;
  inputs.time = static_cast<float>(state.clock.elapsed());
  inputs.time_delta = static_cast<float>(delta);
  inputs.frame_rate = static_cast<float>(state.target_fps);
  inputs.frame = static_cast<int32_t>(state.frame);
  state.mouse.Sample(inputs.mouse_x, inputs.mouse_y, inputs.mouse_z,
                     inputs.mouse_w);
  FillDate(inputs);

  // The Image pass draws straight into the exported buffer — no intermediate
  // render target, no blit. Buffer A..D remain renderer-owned internally.
  state.renderer.SetOutputFramebuffer(state.ring.Framebuffer(slot));
  state.renderer.Render(inputs);

  const int acquire_fence = state.ring.ExportAcquireFence();
  const ExportedBuffer buffer = state.ring.Describe(slot);

  IhsFrame frame{};
  frame.struct_size = sizeof(IhsFrame);
  frame.format.fourcc = buffer.fourcc;
  frame.format.modifier = buffer.modifier;
  frame.color_space = IHS_COLOR_SPACE_DEFAULT;
  frame.color_range = IHS_COLOR_RANGE_DEFAULT;
  frame.width = buffer.width;
  frame.height = buffer.height;
  frame.hdr = nullptr;  // Shadertoy output is SDR sRGB
  frame.buffer_id = buffer.buffer_id;
  // Every plane the ring allocated -- a DCC modifier has a metadata plane
  // beside the color one. All of them live in the one dma-buf, but the
  // registry CONSUMES each plane's fd separately, so each gets its own dup;
  // the ring keeps the original for the slot's lifetime.
  frame.plane_count = buffer.plane_count;
  for (uint32_t i = 0; i < buffer.plane_count; ++i) {
    frame.plane_fd[i] = fcntl(buffer.fd, F_DUPFD_CLOEXEC, 0);
    frame.plane_offset[i] = buffer.offsets.at(i);
    frame.plane_stride[i] = buffer.strides.at(i);
    if (frame.plane_fd[i] >= 0) {
      continue;
    }
    // Not handed over yet, so these are still ours to close.
    std::fprintf(stderr, "%s view %d: dup of the dma-buf fd failed: %s\n", kTag,
                 state.id, ErrnoText(errno).c_str());
    for (uint32_t j = 0; j < i; ++j) {
      static_cast<void>(close(frame.plane_fd[j]));
    }
    if (acquire_fence >= 0) {
      static_cast<void>(close(acquire_fence));
    }
    return;
  }

  int release_fence = -1;
  const int result =
      ihs_pv_submit(state.view, &frame, acquire_fence, &release_fence);
  if (result != IHS_PV_OK) {
    // Do NOT close plane_fd or the acquire fence here. ihs_pv_submit consumes
    // both whatever it returns (since ivi-homescreen d7b86860), so
    // closing them again is a double close -- which surfaces several submits
    // later as some unrelated fd that reused the number being closed. The
    // only exception is a frame rejected as malformed on struct_size, which
    // this one is not. Log once per view rather than once per frame.
    if (!state.submit_error_logged) {
      state.submit_error_logged = true;
      std::fprintf(stderr,
                   "%s view %d: ihs_pv_submit failed (%d); further failures "
                   "for this view will not be logged\n",
                   kTag, state.id, result);
    }
    return;
  }
  state.submit_error_logged = false;
  state.ring.SetReleaseFence(slot, release_fence);

  ++state.frame;
  if (state.frame == 1) {
    // One line per view confirming the whole path came up: the ring built, the
    // shader rendered into it, and the compositor accepted the buffer. Silence
    // here is the symptom to look for when a view stays black.
    std::fprintf(stderr, "%s view %d: first frame submitted, %ux%u, %s sync\n",
                 kTag, state.id, buffer.width, buffer.height,
                 release_fence >= 0 ? "explicit" : "implicit");
  }
  if (delta > 0.0) {
    // Exponential smoothing; a single slow frame should not swing the readout.
    constexpr double kSmoothing = 0.1;
    const double instant = 1.0 / delta;
    state.fps_estimate = state.fps_estimate == 0.0
                             ? instant
                             : (state.fps_estimate * (1.0 - kSmoothing)) +
                                   (instant * kSmoothing);
  }
  PublishStats(state);
}

void StvGlEngine::Impl::ApplySharedAudio(ViewState& state) {
  // Dropping the handle here is what closes the device: once no view running
  // an audio shader holds one, the last reference goes and capture stops.
  state.audio = state.audio_enabled && state.program_uses_audio
                    ? StvSharedAudio::Acquire()
                    : StvSharedAudio::Silence();
  state.renderer.SetAudioSource(state.audio);
}

void StvGlEngine::Impl::ApplyProgram(ViewState& state,
                                     const shadertoy::ShaderProgram& program,
                                     int32_t io_result) {
  int32_t result = io_result;
  std::string error;
  if (result == STV_OK) {
    if (!state.media_dir.empty()) {
      state.renderer.SetMediaDir(state.media_dir);
    }
    if (state.renderer.SetProgram(program)) {
      state.has_program = true;
      // Re-asked per program, not per view: a view switched to a shader with
      // no audio channel must give the device back.
      state.program_uses_audio = ProgramUsesAudio(program);
      ApplySharedAudio(state);
    } else {
      result = STV_ERR_COMPILE;
      // The GLSL log itself, so stv_last_error names the failing pass and line
      // rather than pointing at a stderr nobody may be reading. The previous
      // program keeps running either way.
      error = state.renderer.last_compile_log();
      if (error.empty()) {
        error = "shader failed to compile or link";
      }
    }
  } else {
    error = "shader could not be read or parsed";
  }

  if (state.shared) {
    const std::scoped_lock lock(state.shared->mutex);
    state.shared->stats.last_result = result;
    ++state.shared->stats.shader_generation;
    state.shared->last_error = error;
  }
}

void StvGlEngine::Impl::ThreadMain() {
  if (!MakeContext()) {
    // Without a context nothing can render. Keep draining commands so that
    // AddView/RemoveView still complete (and PostAndWait never deadlocks)
    // rather than hanging the platform thread on teardown.
    std::fprintf(stderr, "%s engine has no GL context; views will be inert\n",
                 kTag);
    for (;;) {
      std::unique_lock<std::mutex> lock(mutex);
      signal.wait_for(lock, kIdleWait,
                      [this]() { return !commands.empty() || !running; });
      const bool stop = !running && commands.empty();
      lock.unlock();
      DrainCommands();
      if (stop) {
        return;
      }
    }
  }

  for (;;) {
    DrainCommands();
    {
      const std::scoped_lock lock(mutex);
      if (!running && views.empty()) {
        break;
      }
    }

    const auto now = std::chrono::steady_clock::now();
    auto next_wake = now + kIdleWait;
    for (const std::unique_ptr<ViewState>& view : views) {
      ViewState& state = *view;
      if (!Renderable(state)) {
        continue;
      }
      if (now >= state.next_deadline) {
        RenderView(state);
        const auto interval =
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(1.0 / state.target_fps));
        // Advance from now rather than from the old deadline: a view that fell
        // behind should not then try to catch up with a burst of frames.
        state.next_deadline = std::chrono::steady_clock::now() + interval;
      }
      next_wake = std::min(next_wake, state.next_deadline);
    }

    std::unique_lock<std::mutex> lock(mutex);
    if (commands.empty() && running) {
      signal.wait_until(lock, next_wake);
    }
  }

  // Views must go before the context they were built on.
  views.clear();
  DestroyContext();
}

// ── StvGlEngine ────────────────────────────────────────────────────────────

StvGlEngine::StvGlEngine() : impl_(new Impl) {}

StvGlEngine::~StvGlEngine() {
  delete impl_;
}

StvGlEngine& StvGlEngine::Instance() {
  static StvGlEngine instance;
  return instance;
}

bool StvGlEngine::BackendAvailable() {
  IhsEglContext egl{};
  egl.struct_size = sizeof(IhsEglContext);
  return ihs_pv_egl_context(&egl) == IHS_PV_OK &&
         egl.egl_display != EGL_NO_DISPLAY;
}

void StvGlEngine::AddView(IhsPlatformView* view,
                          int32_t id,
                          const IhsPvGrant& grant,
                          uint32_t width,
                          uint32_t height,
                          double logical_width,
                          double logical_height,
                          const ViewConfig& config) {
  // Capture the host EGL objects on the platform thread, where the accessor is
  // legal to call, before the engine thread needs them.
  IhsEglContext egl{};
  egl.struct_size = sizeof(IhsEglContext);
  if (ihs_pv_egl_context(&egl) != IHS_PV_OK) {
    std::fprintf(stderr, "%s no EGL backend; view %d will be inert\n", kTag,
                 id);
    return;
  }

  auto shared = std::make_shared<SharedState>();
  shared->stats.struct_size = sizeof(StvStats);
  {
    const std::scoped_lock lock(impl_->shared_mutex);
    impl_->shared_states[id] = shared;
  }

  {
    const std::scoped_lock lock(impl_->mutex);
    // Written only while starting the thread. Rewriting them on every AddView
    // would race the engine thread, which reads them unlocked — the values are
    // identical for the backend's lifetime, but a benign-looking race is still
    // a race, and starting the thread is the happens-before that publishes
    // them.
    if (!impl_->running) {
      impl_->host_display = static_cast<EGLDisplay>(egl.egl_display);
      impl_->host_context = static_cast<EGLContext>(egl.egl_context);
      impl_->host_config = static_cast<EGLConfig>(egl.egl_config);
      impl_->host_gbm = static_cast<gbm_device*>(egl.gbm_device);
      impl_->running = true;
      impl_->thread = std::thread([this]() { impl_->ThreadMain(); });
    }
  }

  impl_->Post([impl = impl_, view, id, grant, width, height, logical_width,
               logical_height, config, shared]() {
    auto state = std::make_unique<ViewState>();
    state->view = view;
    state->id = id;
    state->grant = grant;
    state->view_width = width;
    state->view_height = height;
    state->render_scale = ClampRenderScale(config.render_scale);
    state->width = ScaledExtent(width, state->render_scale);
    state->height = ScaledExtent(height, state->render_scale);
    state->logical_width = logical_width;
    state->logical_height = logical_height;
    state->media_dir = config.media_dir;
    state->target_fps = ClampFps(config.target_fps);
    state->shared = shared;
    state->clock.SetScale(config.time_scale);
    state->clock.SetRunning(!config.paused);
    // One capture device for every view, rather than one per view.
    state->audio_enabled = config.audio_enabled;
    Impl::ApplySharedAudio(*state);
    if (!config.media_dir.empty()) {
      state->renderer.SetMediaDir(config.media_dir);
    }

    ViewState& ref = *state;
    impl->views.push_back(std::move(state));

    // Compile now: SetProgram needs a current GL context, which this thread
    // has, and nothing else. It deliberately does NOT wait for the ring —
    // a platform view is created before layout has run, so the size is usually
    // still 0 here and the ring cannot be built until the first resize. Gating
    // the compile on the ring would leave the view with no program even after
    // it later got a valid size.
    shadertoy::ShaderProgram program;
    int32_t io_result = STV_OK;
    if (!config.shader_path.empty()) {
      std::string error;
      if (!LoadProgramFromPath(config.shader_path, program, &error)) {
        io_result = STV_ERR_IO;
        std::fprintf(stderr, "%s view %d: %s\n", kTag, id, error.c_str());
      }
    } else {
      program = shadertoy::MakeSinglePass(
          config.shader_source.empty()
              ? std::string(shadertoy::DefaultImageShader())
              : config.shader_source);
    }
    plugin_shadertoy_view::StvGlEngine::Impl::ApplyProgram(ref, program,
                                                           io_result);
  });
}

void StvGlEngine::RemoveView(int32_t id, bool host_gone) {
  bool stop_thread = false;
  // Teardown must complete before this returns: the shell tears down the EGL
  // display it shares with us right after dispose, and a still-running engine
  // would then be making GL calls against a dead display.
  impl_->PostAndWait([impl = impl_, id, host_gone, &stop_thread]() {
    const auto it = std::ranges::find_if(
        impl->views,
        [id](const std::unique_ptr<ViewState>& v) { return v->id == id; });
    if (it != impl->views.end()) {
      if (host_gone) {
        (*it)->ring.DropReleaseFences();
      }
      impl->views.erase(it);
    }
    stop_thread = impl->views.empty();
  });

  {
    const std::scoped_lock lock(impl_->shared_mutex);
    impl_->shared_states.erase(id);
  }

  if (!stop_thread) {
    return;
  }
  std::thread thread;
  {
    const std::scoped_lock lock(impl_->mutex);
    if (!impl_->running) {
      return;
    }
    impl_->running = false;
    thread = std::move(impl_->thread);
  }
  impl_->signal.notify_all();
  if (thread.joinable()) {
    thread.join();
  }
}

namespace {

// Recompute the render size from the view size and scale, and rebuild the ring
// only when it actually changed.
void ApplyRenderSize(ViewState& state) {
  const uint32_t width = ScaledExtent(state.view_width, state.render_scale);
  const uint32_t height = ScaledExtent(state.view_height, state.render_scale);
  if (state.width == width && state.height == height) {
    return;
  }
  state.width = width;
  state.height = height;
  state.ring_dirty = true;
}

}  // namespace

void StvGlEngine::ResizeView(int32_t id, uint32_t width, uint32_t height) {
  impl_->PostToView(id, [width, height](ViewState& state) {
    state.view_width = width;
    state.view_height = height;
    ApplyRenderSize(state);
  });
}

void StvGlEngine::SetRenderScale(int32_t id, double scale) {
  impl_->PostToView(id, [scale](ViewState& state) {
    state.render_scale = ClampRenderScale(scale);
    ApplyRenderSize(state);
  });
}

void StvGlEngine::SetSuspended(int32_t id, bool suspended) {
  impl_->PostToView(id, [suspended](ViewState& state) {
    state.suspended = suspended;
    // Hold the shader clock while parked so the animation resumes where it
    // left off instead of jumping forward by the parked interval.
    state.clock.SetRunning(!suspended);
    state.next_deadline = std::chrono::steady_clock::now();
  });
}

void StvGlEngine::Renegotiated(int32_t id, const IhsPvGrant& grant) {
  impl_->PostToView(id, [grant](ViewState& state) {
    state.grant = grant;
    state.ring_dirty = true;
  });
}

void StvGlEngine::OnTouch(int32_t id, int32_t action, double x, double y) {
  impl_->PostToView(id, [action, x, y](ViewState& state) {
    switch (action) {
      case kActionDown:
        state.mouse.OnDown(x, y);
        break;
      case kActionMove:
        state.mouse.OnMove(x, y);
        break;
      case kActionUp:
        state.mouse.OnUp(x, y);
        break;
      case kActionCancel:
        state.mouse.Cancel();
        break;
      default:
        break;  // hover, scroll — nothing Shadertoy consumes
    }
  });
}

void StvGlEngine::CancelTouch(int32_t id) {
  impl_->PostToView(id, [](ViewState& state) { state.mouse.Cancel(); });
}

void StvGlEngine::SetShaderSource(int32_t id, std::string source) {
  impl_->PostToView(id, [source = std::move(source)](ViewState& state) {
    Impl::ApplyProgram(state, shadertoy::MakeSinglePass(source), STV_OK);
  });
}

void StvGlEngine::SetShaderFile(int32_t id, std::string path) {
  impl_->PostToView(id, [path = std::move(path)](ViewState& state) {
    shadertoy::ShaderProgram program;
    std::string error;
    int32_t io_result = STV_OK;
    if (!LoadProgramFromPath(path, program, &error)) {
      io_result = STV_ERR_IO;
      std::fprintf(stderr, "%s view %d: %s\n", kTag, state.id, error.c_str());
    }
    plugin_shadertoy_view::StvGlEngine::Impl::ApplyProgram(state, program,
                                                           io_result);
  });
}

void StvGlEngine::SetPaused(int32_t id, bool paused) {
  impl_->PostToView(
      id, [paused](ViewState& state) { state.clock.SetRunning(!paused); });
}

void StvGlEngine::SetTimeScale(int32_t id, double scale) {
  impl_->PostToView(id,
                    [scale](ViewState& state) { state.clock.SetScale(scale); });
}

void StvGlEngine::RestartTime(int32_t id) {
  impl_->PostToView(id, [](ViewState& state) {
    state.clock.Restart();
    state.frame = 0;
  });
}

void StvGlEngine::SetMediaDir(int32_t id, std::string dir) {
  impl_->PostToView(id, [dir = std::move(dir)](ViewState& state) {
    state.media_dir = dir;
    state.renderer.SetMediaDir(dir);
  });
}

void StvGlEngine::SetAudioEnabled(int32_t id, bool enabled) {
  impl_->PostToView(id, [enabled](ViewState& state) {
    state.audio_enabled = enabled;
    Impl::ApplySharedAudio(state);
  });
}

void StvGlEngine::SetTargetFps(int32_t id, double fps) {
  impl_->PostToView(
      id, [fps](ViewState& state) { state.target_fps = ClampFps(fps); });
}

bool StvGlEngine::Stats(int32_t id, StvStats* out) const {
  const std::shared_ptr<SharedState> shared = impl_->SharedFor(id);
  if (!shared) {
    return false;
  }
  const std::scoped_lock lock(shared->mutex);
  // Copy only what the caller's struct_size admits, so an older Dart binding
  // linked against a smaller StvStats is not overrun.
  const size_t copy = std::min(out->struct_size, sizeof(StvStats));
  const size_t declared = out->struct_size;
  std::memcpy(out, &shared->stats, copy);
  out->struct_size = declared;
  return true;
}

int32_t StvGlEngine::LastError(int32_t id, char* buf, size_t len) const {
  if (buf == nullptr || len == 0) {
    return STV_ERR_INVALID;  // no room even for the terminator
  }
  const std::shared_ptr<SharedState> shared = impl_->SharedFor(id);
  if (!shared) {
    return STV_ERR_NO_VIEW;
  }
  const std::scoped_lock lock(shared->mutex);
  const size_t copy = std::min(shared->last_error.size(), len - 1);
  std::memcpy(buf, shared->last_error.data(), copy);
  buf[copy] = '\0';
  return static_cast<int32_t>(copy);
}

}  // namespace plugin_shadertoy_view
