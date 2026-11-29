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

#ifndef STV_GL_ENGINE_H_
#define STV_GL_ENGINE_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "ihs/platform_view.h"
#include "stv_api.h"

namespace plugin_shadertoy_view {

// Per-view settings decoded from the platform view's creationParams.
struct ViewConfig {
  std::string shader_source;  // inline Shadertoy Image body
  std::string shader_path;    // .json (multi-pass) or .frag; wins over source
  std::string media_dir;      // resolves Shadertoy channel media paths
  double time_scale{1.0};
  double target_fps{60.0};
  // Fraction of the view's physical size the shader renders at; the shell
  // scales the frame back up. See render_scale.h.
  double render_scale{1.0};
  bool paused{false};
  bool audio_enabled{false};
  // Shadertoy's Image pass is opaque, so the default requests an opaque format
  // and masks alpha writes. A shader that deliberately emits alpha for
  // compositing under Flutter chrome sets this.
  bool needs_alpha{false};
};

// One thread, one EGL context, N Shadertoy views.
//
// Every view is a shadertoy::GlRenderer plus its own dma-buf ring, driven in
// turn on a single thread that shares one EGL context with the shell's. The
// alternative — a context and thread per view — is what raced on vc4/v3d in
// maplibre_view and left cells blank; driving the renderers sequentially
// removes the race outright and lets every view share one context, one media
// texture cache, and one audio capture.
//
// All public methods are called from the platform thread and hand work to the
// engine thread through a command queue, so GL only ever runs on the engine
// thread. The control-ABI setters are additionally safe to call from any Dart
// isolate thread.
class StvGlEngine {
 public:
  static StvGlEngine& Instance();

  StvGlEngine(const StvGlEngine&) = delete;
  StvGlEngine& operator=(const StvGlEngine&) = delete;
  StvGlEngine(StvGlEngine&&) = delete;
  StvGlEngine& operator=(StvGlEngine&&) = delete;

  // True when an EGL backend is active and the engine can render. Checked by
  // the factory before it claims a view.
  [[nodiscard]] static bool BackendAvailable();

  // Adopt @view (already negotiated by the caller on the platform thread) and
  // start rendering it at @width x @height physical pixels. @logical_width and
  // @logical_height are the size Flutter created the view at, in logical
  // pixels; their ratio to the physical size is what maps touch coordinates
  // into shader space.
  void AddView(IhsPlatformView* view,
               int32_t id,
               const IhsPvGrant& grant,
               uint32_t width,
               uint32_t height,
               double logical_width,
               double logical_height,
               const ViewConfig& config);

  // Retire the view owning @id. BLOCKS until the engine thread has released
  // the view's GL objects, and stops and joins the thread when the last view
  // goes. Called from the dispose callback, before the shell tears down the
  // EGL display it shares with us — returning early would leave the engine
  // making GL calls against a dead display.
  //
  // @host_gone says the platform-view host was already removed, as it is at
  // shutdown: no release fence still out will ever signal, so teardown does
  // not wait on them.
  void RemoveView(int32_t id, bool host_gone);

  // New physical size; the ring is rebuilt at this size on the next frame.
  void ResizeView(int32_t id, uint32_t width, uint32_t height);

  // The view left (true) or re-entered (false) the composited scene. A
  // suspended view stops rendering and holds its clock, so it costs no GPU and
  // its animation does not jump on resume.
  void SetSuspended(int32_t id, bool suspended);

  // The grant was revoked and re-negotiated; rebuild the ring against @grant.
  void Renegotiated(int32_t id, const IhsPvGrant& grant);

  // Pointer input, in view-local logical pixels. @action follows the embedder's
  // Android motion-event convention: 0 down, 1 up, 2 move, 3 cancel.
  void OnTouch(int32_t id, int32_t action, double x, double y);

  // The gesture arena took the sequence away; drop any in-progress drag.
  void CancelTouch(int32_t id);

  // ── Control ABI (stv_api.h). Queued to the engine thread. ─────────────────
  void SetShaderSource(int32_t id, std::string source);
  void SetShaderFile(int32_t id, std::string path);
  void SetPaused(int32_t id, bool paused);
  void SetTimeScale(int32_t id, double scale);
  void RestartTime(int32_t id);
  void SetMediaDir(int32_t id, std::string dir);
  void SetAudioEnabled(int32_t id, bool enabled);
  void SetTargetFps(int32_t id, double fps);
  void SetRenderScale(int32_t id, double scale);

  // ── Telemetry. Read a snapshot the engine thread publishes each frame. ────
  [[nodiscard]] bool Stats(int32_t id, StvStats* out) const;

  // Copies the last compile diagnostic into @buf, NUL-terminated and truncated
  // to @len. Returns bytes written excluding the terminator, or a negative
  // StvResult.
  [[nodiscard]] int32_t LastError(int32_t id, char* buf, size_t len) const;

 private:
  StvGlEngine();
  ~StvGlEngine();

  struct Impl;
  Impl* impl_;
};

}  // namespace plugin_shadertoy_view

#endif  // STV_GL_ENGINE_H_
