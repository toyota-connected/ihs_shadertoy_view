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
 * The render/copy/release/submit sequence follows maplibre_view's
 * mlv_ihs_pv.cc; see stv_vk_producer.h.
 */

#include "stv_vk_producer.h"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "shadertoy/inputs.hpp"
#include "shadertoy/loader.hpp"
#include "shadertoy/program.hpp"
#include "shadertoy/vk_offscreen_renderer.hpp"

#include "mouse_state.h"
#include "pausable_clock.h"
#include "render_scale.h"
#include "stv_shared_audio.h"
#include "stv_vk_export.h"

namespace plugin_shadertoy_view {
namespace {

constexpr const char* kTag = "[shadertoy_view] vk:";

constexpr int kRingSize = 3;
constexpr double kDefaultTargetFps = 60.0;
constexpr double kMinTargetFps = 1.0;
constexpr double kMaxTargetFps = 240.0;
constexpr auto kIdleWait = std::chrono::milliseconds(50);

constexpr int32_t kActionDown = 0;
constexpr int32_t kActionUp = 1;
constexpr int32_t kActionMove = 2;
constexpr int32_t kActionCancel = 3;

double ClampFps(double fps) {
  if (!(fps > 0.0)) {  // also catches NaN
    return kDefaultTargetFps;
  }
  return std::clamp(fps, kMinTargetFps, kMaxTargetFps);
}

std::string ErrnoText(int error_number) {
  return std::generic_category().message(error_number);
}

void CloseFd(int& fd) {
  if (fd >= 0) {
    static_cast<void>(close(fd));
    fd = -1;
  }
}

/// Has @fence_fd signaled? Never blocks — see the GL ring for the reasoning;
/// here each view has its own thread, but blocking would still stall this
/// view's pacing behind the compositor rather than skipping a frame.
bool FenceSignaled(int fence_fd) {
  if (fence_fd < 0) {
    return true;
  }
  pollfd entry{};
  entry.fd = fence_fd;
  entry.events = POLLIN;
  for (;;) {
    const int rc = poll(&entry, 1, 0);
    if (rc < 0 && errno == EINTR) {
      continue;
    }
    return rc > 0;
  }
}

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

/// Assign one entry point, casting from the loader's generic signature.
/// A template rather than a macro so the member's own type drives the cast.
template <typename Fn>
void Resolve(Fn& slot, PFN_vkVoidFunction raw) {
  slot = reinterpret_cast<Fn>(raw);
}

/// The producer's own dispatch table. The renderer and the exporter each hold
/// theirs; this one covers the per-frame command recording and submission that
/// belong to neither.
struct ProducerApi {
  PFN_vkCreateCommandPool CreateCommandPool = nullptr;
  PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
  PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
  PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkDestroyFence DestroyFence = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkGetFenceStatus GetFenceStatus = nullptr;
  PFN_vkCreateSemaphore CreateSemaphore = nullptr;
  PFN_vkDestroySemaphore DestroySemaphore = nullptr;
  PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR = nullptr;
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
  PFN_vkCmdCopyImage CmdCopyImage = nullptr;
  PFN_vkCreateImage CreateImage = nullptr;
  PFN_vkDestroyImage DestroyImage = nullptr;
  PFN_vkCreateImageView CreateImageView = nullptr;
  PFN_vkDestroyImageView DestroyImageView = nullptr;
  PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
  PFN_vkBindImageMemory BindImageMemory = nullptr;
  PFN_vkAllocateMemory AllocateMemory = nullptr;
  PFN_vkFreeMemory FreeMemory = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties =
      nullptr;

  [[nodiscard]] bool Load(PFN_vkGetInstanceProcAddr gipa,
                          VkInstance instance,
                          VkDevice device);
};

bool ProducerApi::Load(PFN_vkGetInstanceProcAddr gipa,
                       VkInstance instance,
                       VkDevice device) {
  if (gipa == nullptr) {
    return false;
  }
  auto device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  if (device_proc == nullptr) {
    return false;
  }
  GetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));

  Resolve(CreateCommandPool, device_proc(device, "vkCreateCommandPool"));
  Resolve(DestroyCommandPool, device_proc(device, "vkDestroyCommandPool"));
  Resolve(AllocateCommandBuffers,
          device_proc(device, "vkAllocateCommandBuffers"));
  Resolve(BeginCommandBuffer, device_proc(device, "vkBeginCommandBuffer"));
  Resolve(EndCommandBuffer, device_proc(device, "vkEndCommandBuffer"));
  Resolve(ResetCommandBuffer, device_proc(device, "vkResetCommandBuffer"));
  Resolve(CreateFence, device_proc(device, "vkCreateFence"));
  Resolve(DestroyFence, device_proc(device, "vkDestroyFence"));
  Resolve(WaitForFences, device_proc(device, "vkWaitForFences"));
  Resolve(ResetFences, device_proc(device, "vkResetFences"));
  Resolve(GetFenceStatus, device_proc(device, "vkGetFenceStatus"));
  Resolve(CreateSemaphore, device_proc(device, "vkCreateSemaphore"));
  Resolve(DestroySemaphore, device_proc(device, "vkDestroySemaphore"));
  Resolve(GetSemaphoreFdKHR, device_proc(device, "vkGetSemaphoreFdKHR"));
  Resolve(QueueSubmit, device_proc(device, "vkQueueSubmit"));
  Resolve(CmdPipelineBarrier, device_proc(device, "vkCmdPipelineBarrier"));
  Resolve(CmdCopyImage, device_proc(device, "vkCmdCopyImage"));
  Resolve(CreateImage, device_proc(device, "vkCreateImage"));
  Resolve(DestroyImage, device_proc(device, "vkDestroyImage"));
  Resolve(CreateImageView, device_proc(device, "vkCreateImageView"));
  Resolve(DestroyImageView, device_proc(device, "vkDestroyImageView"));
  Resolve(GetImageMemoryRequirements,
          device_proc(device, "vkGetImageMemoryRequirements"));
  Resolve(BindImageMemory, device_proc(device, "vkBindImageMemory"));
  Resolve(AllocateMemory, device_proc(device, "vkAllocateMemory"));
  Resolve(FreeMemory, device_proc(device, "vkFreeMemory"));

  // GetSemaphoreFdKHR is deliberately not required: without
  // VK_KHR_external_semaphore_fd the producer falls back to waiting on a fence
  // before submitting, which is correct, just synchronous. Some targets ship
  // without it.
  return CreateCommandPool != nullptr && QueueSubmit != nullptr &&
         CmdCopyImage != nullptr && CreateFence != nullptr &&
         GetPhysicalDeviceMemoryProperties != nullptr;
}

/// Telemetry shared with the platform thread.
struct SharedState {
  mutable std::mutex mutex;
  StvStats stats{};
  std::string last_error;
};

// Describe every memory plane of @image in @frame, each with its own dup of
// the image's dma-buf: the planes share it, but the registry consumes each
// plane's fd. On failure nothing has been handed over, so the dups made so far
// are closed here and false is returned.
bool FillPlanes(const StvExportImage& image, int32_t view_id, IhsFrame* frame) {
  frame->plane_count = image.plane_count;
  for (uint32_t i = 0; i < image.plane_count; ++i) {
    frame->plane_fd[i] = fcntl(image.dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    frame->plane_offset[i] = image.offsets.at(i);
    frame->plane_stride[i] = image.strides.at(i);
    if (frame->plane_fd[i] < 0) {
      std::fprintf(stderr, "%s view %d: dup of the dma-buf fd failed: %s\n",
                   kTag, view_id, ErrnoText(errno).c_str());
      for (uint32_t j = 0; j < i; ++j) {
        CloseFd(frame->plane_fd[j]);
      }
      return false;
    }
  }
  return true;
}

}  // namespace

// ══════════════════════════════════════════════════════════════════════════════

struct StvVkProducer::Impl {
  // ── Host objects, borrowed ────────────────────────────────────────────────
  IhsPlatformView* view{nullptr};
  int32_t id{0};
  IhsPvGrant grant{};
  VkInstance instance{VK_NULL_HANDLE};
  VkPhysicalDevice physical_device{VK_NULL_HANDLE};
  VkDevice device{VK_NULL_HANDLE};
  VkQueue queue{VK_NULL_HANDLE};
  uint32_t queue_family{0};
  void (*queue_lock)(){nullptr};
  void (*queue_unlock)(){nullptr};

  ProducerApi api{};
  StvVkExporter exporter;
  std::unique_ptr<shadertoy::VkOffscreenRenderer> renderer;

  // ── Per-view state, producer thread only ──────────────────────────────────
  PausableClock clock;
  MouseState mouse;
  // The size the shader renders at: the view's physical size times
  // render_scale. The ring, iResolution and the mouse all work in this size;
  // the shell scales the frame up to the view.
  uint32_t width{0};
  uint32_t height{0};
  // The view's physical size, as the resize callback last reported it.
  uint32_t view_width{0};
  uint32_t view_height{0};
  double render_scale{kDefaultRenderScale};
  double logical_width{0.0};
  double logical_height{0.0};
  std::string media_dir;
  bool audio_enabled{true};
  // Whether the running program actually samples an audio channel. Capture is
  // taken only when it does and audio_enabled permits it.
  bool program_uses_audio{false};
  // Handle on the process-wide capture device; see ApplySharedAudio.
  std::shared_ptr<shadertoy::AudioSource> audio;
  bool suspended{false};
  bool ring_dirty{true};
  bool inert{false};
  bool has_program{false};
  // Retained so SetMediaDir can re-apply it: texture channels are resolved
  // while the program is built, so changing the media dir afterwards has no
  // effect until the program is rebuilt.
  shadertoy::ShaderProgram program{};
  bool submit_error_logged{false};
  uint64_t frame{0};
  double target_fps{kDefaultTargetFps};
  double fps_estimate{0.0};
  std::chrono::steady_clock::time_point next_deadline;

  // Rendered into, then copied out. One is enough: the copy rides in the same
  // submit as the render, and the slot fence below keeps the next frame from
  // overwriting it while that submit is still in flight.
  VkImage render_image{VK_NULL_HANDLE};
  VkDeviceMemory render_memory{VK_NULL_HANDLE};
  VkImageView render_view{VK_NULL_HANDLE};

  struct Slot {
    StvExportImage image;
    VkCommandBuffer cmd{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    VkSemaphore done{VK_NULL_HANDLE};
    /// Release fence from ihs_pv_submit; waited on before the slot is reused.
    int release_fence_fd{-1};
    bool submitted{false};
  };
  std::array<Slot, kRingSize> slots{};
  int next_slot{0};
  // ihs_pv buffer_id of slot 0 in the current ring, and of the next ring.
  // Every ring takes a fresh range: the registry's import cache is keyed on
  // the id alone, so a rebuilt ring reusing ids would be sampled through the
  // previous ring's stale imports. Never reset, so ids stay unique per view.
  uint32_t id_base{0};
  uint32_t next_id_base{0};
  VkCommandPool command_pool{VK_NULL_HANDLE};

  std::shared_ptr<SharedState> shared;

  // ── Thread plumbing ───────────────────────────────────────────────────────
  std::mutex mutex;
  std::condition_variable signal;
  std::deque<std::function<void()>> commands;
  bool running{false};
  std::thread thread;

  void Post(std::function<void()> command) {
    {
      const std::scoped_lock lock(mutex);
      commands.push_back(std::move(command));
    }
    signal.notify_all();
  }

  void DrainCommands() {
    std::deque<std::function<void()>> pending;
    {
      const std::scoped_lock lock(mutex);
      pending.swap(commands);
    }
    for (auto& command : pending) {
      command();
    }
  }

  [[nodiscard]] bool FindMemoryType(uint32_t bits,
                                    VkMemoryPropertyFlags want,
                                    uint32_t* out) const;
  [[nodiscard]] bool CreateRenderTarget();
  [[nodiscard]] bool EnsureRing();
  // Recompute width/height from the view size and render_scale, and mark the
  // ring for a rebuild only when they changed.
  void ApplyRenderSize();
  void RetireRing() const;
  /// Block until every submit this producer made has finished on the GPU.
  void WaitForSubmits();
  void DestroyRing();
  void ApplyProgram(const shadertoy::ShaderProgram& program, int32_t io_result);
  /// Give the renderer the shared capture device, or take it away, according
  /// to audio_enabled and program_uses_audio.
  ///
  /// One device serves every view. Unlike the GL engine, whose views share one
  /// thread, each producer here has its own -- so several of them call Fill on
  /// the same source concurrently, which is why the shared wrapper serializes
  /// rather than merely being shared.
  void ApplySharedAudio();
  void RenderFrame();
  void PublishStats();
  void ThreadMain();
};

bool StvVkProducer::Impl::FindMemoryType(uint32_t bits,
                                         VkMemoryPropertyFlags want,
                                         uint32_t* out) const {
  VkPhysicalDeviceMemoryProperties props{};
  api.GetPhysicalDeviceMemoryProperties(physical_device, &props);
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    if ((bits & (1U << i)) != 0 &&
        (props.memoryTypes[i].propertyFlags & want) == want) {
      *out = i;
      return true;
    }
  }
  return false;
}

// The intermediate the shader renders into, before the copy into an exported
// image. Plain optimal tiling on purpose: a DRM-modifier image constrains
// tiling in ways rendering directly into it does not always survive.
bool StvVkProducer::Impl::CreateRenderTarget() {
  VkImageCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = StvVkExporter::format();
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (api.CreateImage(device, &info, nullptr, &render_image) != VK_SUCCESS) {
    std::fprintf(stderr, "%s view %d: render target %ux%u failed\n", kTag, id,
                 width, height);
    return false;
  }
  VkMemoryRequirements req{};
  api.GetImageMemoryRequirements(device, render_image, &req);
  uint32_t type_index = 0;
  if (!FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                      &type_index)) {
    return false;
  }
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = type_index;
  if (api.AllocateMemory(device, &alloc, nullptr, &render_memory) !=
          VK_SUCCESS ||
      api.BindImageMemory(device, render_image, render_memory, 0) !=
          VK_SUCCESS) {
    std::fprintf(stderr, "%s view %d: render target memory failed\n", kTag, id);
    return false;
  }
  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = render_image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = StvVkExporter::format();
  view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return api.CreateImageView(device, &view_info, nullptr, &render_view) ==
         VK_SUCCESS;
}

bool StvVkProducer::Impl::EnsureRing() {
  if (!ring_dirty && slots[0].image.image != VK_NULL_HANDLE) {
    return true;
  }
  ring_dirty = false;
  RetireRing();
  DestroyRing();
  if (width == 0 || height == 0) {
    return false;
  }
  id_base = next_id_base;
  next_id_base += static_cast<uint32_t>(kRingSize);

  if (!CreateRenderTarget()) {
    return false;
  }

  if (command_pool == VK_NULL_HANDLE) {
    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = queue_family;
    if (api.CreateCommandPool(device, &pool, nullptr, &command_pool) !=
        VK_SUCCESS) {
      return false;
    }
  }

  // Only when the grant honored explicit sync. The ABI specifies an acquire
  // fence of -1 on an implicit-sync grant, and a registry that was not promised
  // one does not take ownership of it — passing one anyway leaks a sync_file
  // per frame.
  const bool can_export_sync =
      api.GetSemaphoreFdKHR != nullptr && grant.sync != IHS_PV_SYNC_IMPLICIT;
  for (Slot& slot : slots) {
    if (!exporter.Create(width, height, grant.format.modifier, &slot.image)) {
      return false;
    }
    VkCommandBufferAllocateInfo cba{};
    cba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cba.commandPool = command_pool;
    cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cba.commandBufferCount = 1;
    if (api.AllocateCommandBuffers(device, &cba, &slot.cmd) != VK_SUCCESS) {
      return false;
    }
    VkFenceCreateInfo fence{};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (api.CreateFence(device, &fence, nullptr, &slot.fence) != VK_SUCCESS) {
      return false;
    }
    if (can_export_sync) {
      VkExportSemaphoreCreateInfo export_info{};
      export_info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
      export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
      VkSemaphoreCreateInfo sem{};
      sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      sem.pNext = &export_info;
      if (api.CreateSemaphore(device, &sem, nullptr, &slot.done) !=
          VK_SUCCESS) {
        // Not fatal: fall back to the synchronous path for every slot.
        slot.done = VK_NULL_HANDLE;
      }
    }
  }

  mouse.SetHeight(static_cast<float>(height));
  const float scale_x =
      logical_width > 0.0
          ? static_cast<float>(static_cast<double>(width) / logical_width)
          : 1.0F;
  const float scale_y =
      logical_height > 0.0
          ? static_cast<float>(static_cast<double>(height) / logical_height)
          : 1.0F;
  mouse.SetScale(scale_x, scale_y);
  next_slot = 0;
  inert = false;
  return true;
}

void StvVkProducer::Impl::RetireRing() const {
  // Tell the registry the current ring's buffers are finished with so it drops
  // their imports rather than caching them for the life of the view. The next
  // ring takes fresh ids, so this bounds the cache rather than being needed for
  // correctness -- which is also why a host without ihs_pv_retire_buffer (a
  // weak import) needs nothing in its place. Retiring an id the registry never
  // saw is a no-op.
  if (slots[0].image.image == VK_NULL_HANDLE ||
      ihs_pv_retire_buffer == nullptr) {
    return;
  }
  for (uint32_t slot = 0; slot < static_cast<uint32_t>(kRingSize); ++slot) {
    static_cast<void>(ihs_pv_retire_buffer(view, id_base + slot));
  }
}

void StvVkProducer::Impl::WaitForSubmits() {
  // This producer's own submits, not the device. The device and its queue are
  // the shell's: vkDeviceWaitIdle needs every queue of the device externally
  // synchronized, the interposed loader cannot wrap it, and the ihs_pv
  // contract says a plugin on the shell's device never calls it. Every command
  // buffer this producer records -- the shader passes, the copy and the
  // ownership release -- rides a slot submit that signals the slot's fence,
  // and the renderer's own setup and texture uploads are waited on when they
  // are made, so these fences cover all GPU work that can still reference the
  // ring or the renderer's program. Unbounded, as vkDeviceWaitIdle was:
  // freeing what a submit still uses is not recoverable.
  if (device == VK_NULL_HANDLE) {
    return;
  }
  for (Slot& slot : slots) {
    if (slot.submitted && slot.fence != VK_NULL_HANDLE) {
      api.WaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
      api.ResetFences(device, 1, &slot.fence);
      slot.submitted = false;
    }
  }
}

void StvVkProducer::Impl::DestroyRing() {
  if (device == VK_NULL_HANDLE) {
    return;
  }
  WaitForSubmits();
  for (Slot& slot : slots) {
    CloseFd(slot.release_fence_fd);
    if (slot.fence != VK_NULL_HANDLE) {
      api.DestroyFence(device, slot.fence, nullptr);
      slot.fence = VK_NULL_HANDLE;
    }
    if (slot.done != VK_NULL_HANDLE) {
      api.DestroySemaphore(device, slot.done, nullptr);
      slot.done = VK_NULL_HANDLE;
    }
    slot.cmd = VK_NULL_HANDLE;  // freed with the pool
    slot.submitted = false;
    exporter.Destroy(&slot.image);
  }
  if (renderer && render_view != VK_NULL_HANDLE) {
    renderer->ForgetTarget(render_view);
  }
  if (render_view != VK_NULL_HANDLE) {
    api.DestroyImageView(device, render_view, nullptr);
    render_view = VK_NULL_HANDLE;
  }
  if (render_image != VK_NULL_HANDLE) {
    api.DestroyImage(device, render_image, nullptr);
    render_image = VK_NULL_HANDLE;
  }
  if (render_memory != VK_NULL_HANDLE) {
    api.FreeMemory(device, render_memory, nullptr);
    render_memory = VK_NULL_HANDLE;
  }
}

void StvVkProducer::Impl::ApplySharedAudio() {
  if (!renderer) {
    return;
  }
  // Dropping the handle here is what closes the device: once no view running
  // an audio shader holds one, the last reference goes and capture stops.
  audio = audio_enabled && program_uses_audio ? StvSharedAudio::Acquire()
                                              : StvSharedAudio::Silence();
  renderer->SetAudioSource(audio);
}

void StvVkProducer::Impl::ApplyProgram(const shadertoy::ShaderProgram& program,
                                       int32_t io_result) {
  int32_t result = io_result;
  std::string error;
  if (result == STV_OK) {
    // SetProgram destroys the old program's pipelines, descriptor pool and
    // buffers, and leaves it to the caller that no submitted frame still uses
    // them. A program swapped mid-run -- the example's initial shader replacing
    // the default, a playlist step -- otherwise frees them under a frame still
    // on the GPU (VUID-vkDestroyPipeline-pipeline-00765).
    WaitForSubmits();
    if (renderer && renderer->SetProgram(program)) {
      has_program = true;
      this->program = program;
      // Re-asked per program, not per view: a view switched to a shader with
      // no audio channel must give the device back.
      program_uses_audio = ProgramUsesAudio(program);
      ApplySharedAudio();
    } else {
      result = STV_ERR_COMPILE;
      // The compiler's own diagnostic, so stv_last_error can say which pass
      // failed and on what line rather than only that something did. Falls
      // back when a build predates the renderer reporting one, or when the
      // failure was not the compiler's to explain.
      error = renderer ? renderer->last_compile_log() : std::string();
      if (error.empty()) {
        error = "shader failed to compile or link";
      }
    }
  } else {
    error = "shader could not be read or parsed";
  }
  if (shared) {
    const std::scoped_lock lock(shared->mutex);
    shared->stats.last_result = result;
    ++shared->stats.shader_generation;
    shared->last_error = error;
  }
}

void StvVkProducer::Impl::PublishStats() {
  if (!shared) {
    return;
  }
  const std::scoped_lock lock(shared->mutex);
  StvStats& stats = shared->stats;
  stats.fps = fps_estimate;
  stats.frame = frame;
  stats.width = width;
  stats.height = height;
  stats.renderer =
      static_cast<uint8_t>(inert ? STV_RENDERER_NONE : STV_RENDERER_VULKAN);
  stats.paused = static_cast<uint8_t>(clock.running() ? 0 : 1);
  stats.suspended = static_cast<uint8_t>(suspended ? 1 : 0);
  stats.explicit_sync =
      static_cast<uint8_t>(grant.sync == IHS_PV_SYNC_IMPLICIT ? 0 : 1);
}

void StvVkProducer::Impl::RenderFrame() {
  if (!EnsureRing() || !has_program) {
    inert = true;
    return;
  }
  Slot& slot = slots[static_cast<size_t>(next_slot)];

  // Backpressure: never overwrite a buffer the compositor still holds.
  if (!FenceSignaled(slot.release_fence_fd)) {
    return;
  }
  CloseFd(slot.release_fence_fd);

  // And never overwrite one whose own submit is still running.
  if (slot.submitted) {
    if (api.GetFenceStatus(device, slot.fence) != VK_SUCCESS) {
      return;  // still executing; try again at the next deadline
    }
    api.ResetFences(device, 1, &slot.fence);
    slot.submitted = false;
  }

  shadertoy::ShaderInputs inputs;
  const double delta = clock.Tick();
  inputs.res_x = static_cast<float>(width);
  inputs.res_y = static_cast<float>(height);
  inputs.res_z = 1.0F;
  inputs.time = static_cast<float>(clock.elapsed());
  inputs.time_delta = static_cast<float>(delta);
  inputs.frame_rate = static_cast<float>(target_fps);
  inputs.frame = static_cast<int32_t>(frame);
  mouse.Sample(inputs.mouse_x, inputs.mouse_y, inputs.mouse_z, inputs.mouse_w);
  FillDate(inputs);

  api.ResetCommandBuffer(slot.cmd, 0);
  VkCommandBufferBeginInfo begin{};
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (api.BeginCommandBuffer(slot.cmd, &begin) != VK_SUCCESS) {
    return;
  }

  shadertoy::VkOffscreenTarget target{};
  target.image = render_image;
  target.view = render_view;
  target.width = width;
  target.height = height;
  if (!renderer->RecordRender(slot.cmd, inputs, target)) {
    api.EndCommandBuffer(slot.cmd);
    return;
  }
  // The renderer leaves the target in TRANSFER_SRC_OPTIMAL and its render pass
  // already ordered that transition against TRANSFER, so the copy needs no
  // barrier on the source.

  VkImageMemoryBarrier to_dst{};
  to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.image = slot.image.image;
  to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  to_dst.srcAccessMask = 0;
  to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  api.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);

  VkImageCopy copy{};
  copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.extent = {width, height, 1};
  api.CmdCopyImage(slot.cmd, render_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   slot.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);

  // Release the exported image to the external queue family. Without this the
  // compositor's device sees contents this queue family still owns, which is
  // undefined — the dma-buf crosses a device boundary even when both sides run
  // on the same GPU.
  VkImageMemoryBarrier release{};
  release.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  release.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  release.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  release.srcQueueFamilyIndex = queue_family;
  release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
  release.image = slot.image.image;
  release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  release.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  release.dstAccessMask = 0;
  api.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &release);

  if (api.EndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    return;
  }

  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.cmd;
  if (slot.done != VK_NULL_HANDLE) {
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &slot.done;
  }
  // The queue is shared with the Flutter engine and the backend. Resolving
  // through the interposed loader is what makes this take the shared-queue
  // lock; the explicit lock is only needed to make a multi-call sequence
  // atomic, which this is not.
  if (api.QueueSubmit(queue, 1, &submit, slot.fence) != VK_SUCCESS) {
    std::fprintf(stderr, "%s view %d: vkQueueSubmit failed\n", kTag, id);
    return;
  }
  slot.submitted = true;

  int acquire_fence = -1;
  if (slot.done != VK_NULL_HANDLE) {
    VkSemaphoreGetFdInfoKHR get{};
    get.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    get.semaphore = slot.done;
    get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    if (api.GetSemaphoreFdKHR(device, &get, &acquire_fence) != VK_SUCCESS) {
      acquire_fence = -1;
    }
  }
  if (acquire_fence < 0) {
    // No fence to hand over — either the grant is implicit, or the device has
    // no VK_KHR_external_semaphore_fd. The buffer still has to be ready by the
    // time the compositor reads it, so wait here. Correct, just synchronous.
    constexpr uint64_t kTimeoutNs = 1'000'000'000;
    api.WaitForFences(device, 1, &slot.fence, VK_TRUE, kTimeoutNs);
    api.ResetFences(device, 1, &slot.fence);
    slot.submitted = false;
  }

  IhsFrame ihs_frame{};
  ihs_frame.struct_size = sizeof(IhsFrame);
  ihs_frame.format.fourcc = StvVkExporter::fourcc();
  ihs_frame.format.modifier = slot.image.modifier;
  ihs_frame.color_space = IHS_COLOR_SPACE_DEFAULT;
  ihs_frame.color_range = IHS_COLOR_RANGE_DEFAULT;
  ihs_frame.width = slot.image.width;
  ihs_frame.height = slot.image.height;
  ihs_frame.hdr = nullptr;
  ihs_frame.buffer_id = id_base + static_cast<uint32_t>(next_slot);
  // Every memory plane of the modifier: a compressed one keeps its metadata
  // in extra planes. They share the one dma-buf, but the registry consumes
  // each plane's fd, so each gets its own dup; the ring keeps the original.
  if (!FillPlanes(slot.image, id, &ihs_frame)) {
    CloseFd(acquire_fence);
    return;
  }

  int release_fence = -1;
  const int result =
      ihs_pv_submit(view, &ihs_frame, acquire_fence, &release_fence);
  if (result != IHS_PV_OK) {
    // ihs_pv_submit consumed plane_fd and the acquire fence even though it
    // failed; closing them here would be a double close. See the matching
    // note in stv_gl_engine.cc.
    if (!submit_error_logged) {
      submit_error_logged = true;
      std::fprintf(stderr,
                   "%s view %d: ihs_pv_submit failed (%d); further failures "
                   "for this view will not be logged\n",
                   kTag, id, result);
    }
    return;
  }
  submit_error_logged = false;
  slot.release_fence_fd = release_fence;
  next_slot = (next_slot + 1) % kRingSize;

  ++frame;
  if (frame == 1) {
    std::fprintf(stderr,
                 "%s view %d: first frame submitted, %ux%u, %s sync, modifier "
                 "0x%llx, %u plane(s)\n",
                 kTag, id, slot.image.width, slot.image.height,
                 release_fence >= 0 ? "explicit" : "implicit",
                 static_cast<unsigned long long>(slot.image.modifier),
                 slot.image.plane_count);
  }
  if (delta > 0.0) {
    constexpr double kSmoothing = 0.1;
    const double instant = 1.0 / delta;
    fps_estimate = fps_estimate == 0.0 ? instant
                                       : (fps_estimate * (1.0 - kSmoothing)) +
                                             (instant * kSmoothing);
  }
  PublishStats();
}

void StvVkProducer::Impl::ThreadMain() {
  for (;;) {
    DrainCommands();
    {
      const std::scoped_lock lock(mutex);
      if (!running) {
        break;
      }
    }
    const auto now = std::chrono::steady_clock::now();
    auto next_wake = now + kIdleWait;
    // A paused clock stops production, not just time — see the GL engine for
    // the reasoning. ring_dirty still lets one frame through after a resize.
    const bool renderable = !suspended && width != 0 && height != 0 &&
                            (!inert || ring_dirty) &&
                            (clock.running() || ring_dirty);
    if (renderable && now >= next_deadline) {
      RenderFrame();
      const auto interval =
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              std::chrono::duration<double>(1.0 / target_fps));
      next_deadline = std::chrono::steady_clock::now() + interval;
    }
    if (renderable) {
      next_wake = std::min(next_wake, next_deadline);
    }

    std::unique_lock<std::mutex> lock(mutex);
    if (commands.empty() && running) {
      signal.wait_until(lock, next_wake);
    }
  }

  DestroyRing();
  renderer.reset();
  // Release the view's claim on the shared capture device here rather than
  // waiting for Impl to be destroyed, so the last view to shut down closes the
  // microphone at teardown.
  audio.reset();
  if (command_pool != VK_NULL_HANDLE) {
    api.DestroyCommandPool(device, command_pool, nullptr);
    command_pool = VK_NULL_HANDLE;
  }
}

// ══════════════════════════════════════════════════════════════════════════════

StvVkProducer::StvVkProducer() : impl_(std::make_unique<Impl>()) {}

StvVkProducer::~StvVkProducer() {
  Stop();
}

bool StvVulkanBackendAvailable() {
  IhsVulkanContext vk{};
  vk.struct_size = sizeof(IhsVulkanContext);
  return ihs_pv_vulkan_context(&vk) == IHS_PV_OK && vk.device != nullptr;
}

std::unique_ptr<StvVkProducer> StvVkProducer::Create(IhsPlatformView* view,
                                                     int32_t id,
                                                     const IhsPvGrant& grant,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     double logical_width,
                                                     double logical_height,
                                                     const ViewConfig& config) {
  IhsVulkanContext vk{};
  vk.struct_size = sizeof(IhsVulkanContext);
  if (ihs_pv_vulkan_context(&vk) != IHS_PV_OK || vk.device == nullptr) {
    std::fprintf(stderr, "%s view %d: no Vulkan backend\n", kTag, id);
    return nullptr;
  }

  std::unique_ptr<StvVkProducer> self(new StvVkProducer());
  Impl& impl = *self->impl_;
  impl.view = view;
  impl.id = id;
  impl.grant = grant;
  impl.instance = static_cast<VkInstance>(vk.instance);
  impl.physical_device = static_cast<VkPhysicalDevice>(vk.physical_device);
  impl.device = static_cast<VkDevice>(vk.device);
  impl.queue = static_cast<VkQueue>(vk.queue);
  impl.queue_family = vk.queue_family_index;
  impl.queue_lock = vk.queue_lock;
  impl.queue_unlock = vk.queue_unlock;
  impl.view_width = width;
  impl.view_height = height;
  impl.render_scale = ClampRenderScale(config.render_scale);
  impl.width = ScaledExtent(width, impl.render_scale);
  impl.height = ScaledExtent(height, impl.render_scale);
  impl.logical_width = logical_width;
  impl.logical_height = logical_height;
  impl.media_dir = config.media_dir;
  impl.audio_enabled = config.audio_enabled;
  impl.target_fps = ClampFps(config.target_fps);
  impl.clock.SetScale(config.time_scale);
  impl.clock.SetRunning(!config.paused);

  // The ABI offers the backend's VmaAllocator, and the header itself warns that
  // sharing it across an FFI boundary is undefined unless the plugin links an
  // ABI-compatible VMA build. An out-of-tree plugin cannot pin the host's, so
  // allocate manually and decline it.
  auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
  if (gipa == nullptr) {
    std::fprintf(stderr,
                 "%s view %d: the backend supplied no vkGetInstanceProcAddr; "
                 "submissions could not be serialized against the engine\n",
                 kTag, id);
    return nullptr;
  }
  if (!impl.api.Load(gipa, impl.instance, impl.device)) {
    std::fprintf(stderr, "%s view %d: could not resolve entry points\n", kTag,
                 id);
    return nullptr;
  }
  if (!impl.exporter.Init(impl.instance, impl.physical_device, impl.device,
                          gipa)) {
    return nullptr;
  }

  shadertoy::VkExternalDevice external{};
  external.instance = impl.instance;
  external.physical_device = impl.physical_device;
  external.device = impl.device;
  external.queue = impl.queue;
  external.queue_family_index = impl.queue_family;
  external.get_instance_proc_addr = gipa;
  shadertoy::VkOffscreenConfig renderer_config{};
  renderer_config.color_format = StvVkExporter::format();
  renderer_config.final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  impl.renderer =
      shadertoy::VkOffscreenRenderer::Create(external, renderer_config);
  if (!impl.renderer) {
    return nullptr;
  }
  // Before the first program: a texture channel's "/media/a/<hash>.png" is
  // resolved as the program is built, so setting this afterwards would leave
  // the first shader's channels black.
  impl.renderer->SetMediaDir(impl.media_dir);
  // Before the first program: this hands the renderer a source, which stops it
  // from ever opening a microphone of its own. No program is loaded yet, so
  // what it gets here is silence -- capture is taken only once a shader that
  // samples an audio channel arrives.
  impl.ApplySharedAudio();

  auto shared = std::make_shared<SharedState>();
  shared->stats.struct_size = sizeof(StvStats);
  impl.shared = shared;

  {
    const std::scoped_lock lock(impl.mutex);
    impl.running = true;
    impl.thread = std::thread([p = &impl]() { p->ThreadMain(); });
  }

  // Compile on the producer thread: the renderer is thread-affine.
  impl.Post([p = &impl, config]() {
    shadertoy::ShaderProgram program;
    int32_t io_result = STV_OK;
    if (!config.shader_path.empty()) {
      std::string error;
      if (!LoadProgramFromPath(config.shader_path, program, &error)) {
        io_result = STV_ERR_IO;
        std::fprintf(stderr, "%s view %d: %s\n", kTag, p->id, error.c_str());
      }
    } else {
      program = shadertoy::MakeSinglePass(
          config.shader_source.empty()
              ? std::string(shadertoy::DefaultImageShader())
              : config.shader_source);
    }
    p->ApplyProgram(program, io_result);
  });
  return self;
}

void StvVkProducer::Stop() {
  Impl& impl = *impl_;
  std::thread thread;
  {
    const std::scoped_lock lock(impl.mutex);
    if (!impl.running) {
      return;
    }
    impl.running = false;
    thread = std::move(impl.thread);
  }
  impl.signal.notify_all();
  if (thread.joinable()) {
    thread.join();
  }
}

void StvVkProducer::Impl::ApplyRenderSize() {
  const uint32_t w = ScaledExtent(view_width, render_scale);
  const uint32_t h = ScaledExtent(view_height, render_scale);
  if (width == w && height == h) {
    return;
  }
  width = w;
  height = h;
  ring_dirty = true;
}

void StvVkProducer::Resize(uint32_t width, uint32_t height) {
  impl_->Post([p = impl_.get(), width, height]() {
    p->view_width = width;
    p->view_height = height;
    p->ApplyRenderSize();
  });
}

void StvVkProducer::SetRenderScale(double scale) {
  impl_->Post([p = impl_.get(), scale]() {
    p->render_scale = ClampRenderScale(scale);
    p->ApplyRenderSize();
  });
}

void StvVkProducer::SetSuspended(bool suspended) {
  impl_->Post([p = impl_.get(), suspended]() {
    p->suspended = suspended;
    p->clock.SetRunning(!suspended);
    p->next_deadline = std::chrono::steady_clock::now();
  });
}

void StvVkProducer::Renegotiated(const IhsPvGrant& grant) {
  impl_->Post([p = impl_.get(), grant]() {
    p->grant = grant;
    p->ring_dirty = true;
  });
}

void StvVkProducer::OnTouch(int32_t action, double x, double y) {
  impl_->Post([p = impl_.get(), action, x, y]() {
    switch (action) {
      case kActionDown:
        p->mouse.OnDown(x, y);
        break;
      case kActionMove:
        p->mouse.OnMove(x, y);
        break;
      case kActionUp:
        p->mouse.OnUp(x, y);
        break;
      case kActionCancel:
        p->mouse.Cancel();
        break;
      default:
        break;
    }
  });
}

void StvVkProducer::CancelTouch() {
  impl_->Post([p = impl_.get()]() { p->mouse.Cancel(); });
}

void StvVkProducer::SetShaderSource(std::string source) {
  impl_->Post([p = impl_.get(), source = std::move(source)]() {
    p->ApplyProgram(shadertoy::MakeSinglePass(source), STV_OK);
  });
}

void StvVkProducer::SetShaderFile(std::string path) {
  impl_->Post([p = impl_.get(), path = std::move(path)]() {
    shadertoy::ShaderProgram program;
    std::string error;
    int32_t io_result = STV_OK;
    if (!LoadProgramFromPath(path, program, &error)) {
      io_result = STV_ERR_IO;
      std::fprintf(stderr, "%s view %d: %s\n", kTag, p->id, error.c_str());
    }
    p->ApplyProgram(program, io_result);
  });
}

void StvVkProducer::SetPaused(bool paused) {
  impl_->Post([p = impl_.get(), paused]() { p->clock.SetRunning(!paused); });
}

void StvVkProducer::SetTimeScale(double scale) {
  impl_->Post([p = impl_.get(), scale]() { p->clock.SetScale(scale); });
}

void StvVkProducer::RestartTime() {
  impl_->Post([p = impl_.get()]() {
    p->clock.Restart();
    p->frame = 0;
  });
}

void StvVkProducer::SetMediaDir(std::string dir) {
  impl_->Post([p = impl_.get(), dir = std::move(dir)]() {
    p->media_dir = dir;
    if (!p->renderer) {
      return;
    }
    p->renderer->SetMediaDir(dir);
    // Channels resolve when the program is built, so a media dir arriving
    // after the shader would otherwise never be consulted. Re-apply what is
    // running rather than making the caller reload it.
    if (p->has_program) {
      // A copy: ApplyProgram reassigns the retained program, and handing it a
      // reference to that same member would be a self-assignment to reason
      // about for no gain.
      const shadertoy::ShaderProgram current = p->program;
      p->ApplyProgram(current, STV_OK);
    }
  });
}

void StvVkProducer::SetAudioEnabled(bool enabled) {
  impl_->Post([p = impl_.get(), enabled]() {
    p->audio_enabled = enabled;
    p->ApplySharedAudio();
  });
}

void StvVkProducer::SetTargetFps(double fps) {
  impl_->Post([p = impl_.get(), fps]() { p->target_fps = ClampFps(fps); });
}

bool StvVkProducer::Stats(StvStats* out) const {
  const Impl& impl = *impl_;
  if (!impl.shared || out == nullptr) {
    return false;
  }
  const std::scoped_lock lock(impl.shared->mutex);
  const size_t declared = out->struct_size;
  const size_t copy = std::min(declared, sizeof(StvStats));
  std::memcpy(out, &impl.shared->stats, copy);
  out->struct_size = declared;
  return true;
}

namespace {

/// Live Vulkan producers by view id.
///
/// The factory and the platform-view callbacks run on the platform thread, but
/// the stv_* control ABI is called from Dart on whatever thread it likes, so
/// this needs a lock — unlike the GL engine's registry, which only the platform
/// thread touches.
std::mutex& ProducerRegistryMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<int32_t, std::unique_ptr<StvVkProducer>>& ProducerRegistry() {
  static std::map<int32_t, std::unique_ptr<StvVkProducer>> registry;
  return registry;
}

}  // namespace

void StvRegisterVkProducer(int32_t id,
                           std::unique_ptr<StvVkProducer> producer) {
  const std::scoped_lock lock(ProducerRegistryMutex());
  ProducerRegistry()[id] = std::move(producer);
}

void StvRemoveVkProducer(int32_t id) {
  std::unique_ptr<StvVkProducer> owned;
  {
    const std::scoped_lock lock(ProducerRegistryMutex());
    const auto it = ProducerRegistry().find(id);
    if (it == ProducerRegistry().end()) {
      return;
    }
    owned = std::move(it->second);
    ProducerRegistry().erase(it);
  }
  // Joined outside the lock: Stop blocks on the render thread, and that thread
  // has no reason to be blocked on this mutex, but holding it across a join is
  // the shape deadlocks come from.
  if (owned) {
    owned->Stop();
  }
}

StvVkProducer* StvFindVkProducer(int32_t id) {
  const std::scoped_lock lock(ProducerRegistryMutex());
  const auto it = ProducerRegistry().find(id);
  return it == ProducerRegistry().end() ? nullptr : it->second.get();
}

int32_t StvVkProducer::LastError(char* buf, size_t len) const {
  const Impl& impl = *impl_;
  if (buf == nullptr || len == 0) {
    return STV_ERR_INVALID;
  }
  if (!impl.shared) {
    return STV_ERR_NO_VIEW;
  }
  const std::scoped_lock lock(impl.shared->mutex);
  const size_t copy = std::min(impl.shared->last_error.size(), len - 1);
  std::memcpy(buf, impl.shared->last_error.data(), copy);
  buf[copy] = '\0';
  return static_cast<int32_t>(copy);
}

}  // namespace plugin_shadertoy_view
