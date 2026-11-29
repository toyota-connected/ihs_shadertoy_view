/*
 * Copyright 2026 Toyota Connected North America
 * Copyright 2026 Joel Winarske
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
 * The gbm-import ring follows the scheme proven in maplibre_view's
 * gl_map_renderer.cc: allocate the dma-buf with gbm, import it AS a GL texture,
 * and render into that texture — rather than rendering to a GL texture and
 * exporting it, which hands the compositor a stale snapshot.
 */

#ifndef STV_DMABUF_RING_H_
#define STV_DMABUF_RING_H_

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
// GLeglImageOES and PFNGLEGLIMAGETARGETTEXTURE2DOESPROC are extension symbols;
// gl3.h does not declare them.
#include <GLES2/gl2ext.h>

#include <array>
#include <cstdint>

struct gbm_device;
struct gbm_bo;

namespace plugin_shadertoy_view {

// The most planes one buffer can have: the EGL and ihs_pv limit alike.
inline constexpr uint32_t kMaxPlanes = 4;

// One ring slot's dma-buf, described for ihs_pv_submit.
//
// A tiled modifier can carry more than one plane even for a single-plane
// fourcc -- AMD's DCC modifiers add a compression-metadata plane to XRGB8888
// -- and every one of them has to reach both the import and the submit. All
// planes live in the one dma-buf @fd, at their own offset and stride.
struct ExportedBuffer {
  uint32_t fourcc{0};
  uint64_t modifier{0};
  uint32_t width{0};
  uint32_t height{0};
  uint32_t plane_count{0};
  std::array<uint32_t, kMaxPlanes> offsets{};
  std::array<uint32_t, kMaxPlanes> strides{};
  // The ring owns this fd for the slot's lifetime. The registry CONSUMES the fd
  // it is handed on import, so a caller must dup() before every submit and must
  // never pass this one directly.
  int fd{-1};
  uint32_t buffer_id{0};
};

// A ring of dma-buf-backed framebuffers a Shadertoy Image pass renders directly
// into, so the pixels the compositor imports are the pixels the shader wrote —
// no blit, no readback.
//
// Frame pacing lives here because the ring is what creates backpressure: on an
// explicit-sync grant each submitted slot comes back with a release fence, and
// Acquire() blocks on that fence before handing the slot out again. Without it
// a Shadertoy shader — which will happily consume an entire GPU — would run
// ahead of the compositor and starve the Flutter raster thread.
//
// All methods require the owning thread's EGL context to be current.
class DmabufRing {
 public:
  // Triple-buffered: two in flight is not enough to keep the GPU fed when the
  // compositor holds one for scanout.
  static constexpr int kRingSize = 3;

  DmabufRing() = default;
  ~DmabufRing();

  DmabufRing(const DmabufRing&) = delete;
  DmabufRing& operator=(const DmabufRing&) = delete;
  DmabufRing(DmabufRing&&) = delete;
  DmabufRing& operator=(DmabufRing&&) = delete;

  // Allocate the ring at @width x @height in the granted @fourcc/@modifier.
  //
  // @host_gbm is the backend's gbm_device on a DRM/KMS backend and nullptr on
  // wayland-egl, where the ring opens its own render node instead. Returns
  // false with a diagnostic on stderr if the ring could not be built; the view
  // is then inert rather than silently blank.
  [[nodiscard]] bool Init(EGLDisplay display,
                          gbm_device* host_gbm,
                          uint32_t width,
                          uint32_t height,
                          uint32_t fourcc,
                          uint64_t modifier);

  void Destroy();

  // Close every outstanding release fence without waiting on it. For when the
  // host that would have signaled them is gone, so Destroy() has nothing to
  // wait for.
  void DropReleaseFences();

  // Take the next slot, if the compositor has released it. Returns the slot
  // index, or -1 when the ring is not initialized OR the next slot is still in
  // flight — the caller skips the frame and retries at its next deadline
  // rather than blocking, since one engine thread drives every view.
  [[nodiscard]] int Acquire();

  // The framebuffer for @slot — bind this as the Image pass's render target.
  [[nodiscard]] GLuint Framebuffer(int slot) const;

  // Describe @slot for submission. The fd in the result is the ring's; dup it.
  [[nodiscard]] ExportedBuffer Describe(int slot) const;

  // Hand back the release fence ihs_pv_submit returned for @slot. The ring
  // takes ownership and waits on it before reusing the slot. Pass -1 on an
  // implicit-sync grant.
  void SetReleaseFence(int slot, int fence_fd);

  // Export a sync_file naming the completion of the GL work just recorded, for
  // the submit's acquire fence. Returns -1 when the driver has no
  // EGL_ANDROID_native_fence_sync, having already CPU-waited instead, so the
  // buffer is ready either way.
  [[nodiscard]] int ExportAcquireFence();

  // The ihs_pv buffer_id of @slot in the current ring. Each Init() takes a
  // fresh range, so a rebuilt ring never reuses an id the registry has
  // already imported for the previous ring's buffers -- its import cache is
  // keyed on the id alone, and a reused id would be sampled through the
  // stale import. The caller retires the old range (ihs_pv_retire_buffer)
  // before rebuilding.
  [[nodiscard]] uint32_t BufferId(int slot) const {
    return id_base_ + static_cast<uint32_t>(slot);
  }

  [[nodiscard]] bool ok() const { return initialized_; }
  [[nodiscard]] uint32_t width() const { return width_; }
  [[nodiscard]] uint32_t height() const { return height_; }

 private:
  struct Slot {
    gbm_bo* bo{nullptr};
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    GLuint texture{0};
    GLuint framebuffer{0};
    int dmabuf_fd{-1};
    uint32_t plane_count{0};
    std::array<uint32_t, kMaxPlanes> offsets{};
    std::array<uint32_t, kMaxPlanes> strides{};
    // Fence from the last submit of this slot; waited on and closed before the
    // slot is handed out again.
    int release_fence_fd{-1};
  };

  [[nodiscard]] bool ResolveEglFunctions();
  [[nodiscard]] bool EnsureGbmDevice(gbm_device* host_gbm);
  [[nodiscard]] bool AllocateSlot(Slot& slot);
  [[nodiscard]] bool ImportSlot(Slot& slot);
  void DestroySlot(Slot& slot);

  // Open the render node backing @display_, preferring the one EGL itself
  // names so a multi-GPU host allocates on the device that will render.
  [[nodiscard]] int OpenRenderNode() const;

  using PfnCreateImage = PFNEGLCREATEIMAGEKHRPROC;
  using PfnDestroyImage = PFNEGLDESTROYIMAGEKHRPROC;
  using PfnImageTargetTexture = PFNGLEGLIMAGETARGETTEXTURE2DOESPROC;

  PfnCreateImage create_image_{nullptr};
  PfnDestroyImage destroy_image_{nullptr};
  PfnImageTargetTexture image_target_texture_{nullptr};
  PFNEGLCREATESYNCKHRPROC create_sync_{nullptr};
  PFNEGLDESTROYSYNCKHRPROC destroy_sync_{nullptr};
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence_fd_{nullptr};

  EGLDisplay display_{EGL_NO_DISPLAY};
  gbm_device* gbm_{nullptr};
  // Set only when this ring created the device; a borrowed host device is not
  // destroyed here.
  gbm_device* owned_gbm_{nullptr};
  int render_node_fd_{-1};

  std::array<Slot, kRingSize> slots_{};
  int next_slot_{0};
  // First buffer_id of the current ring, and of the next one Init() builds.
  // Not reset by Destroy(): the ids must stay unique for the view's life.
  uint32_t id_base_{0};
  uint32_t next_id_base_{0};
  uint32_t width_{0};
  uint32_t height_{0};
  uint32_t fourcc_{0};
  uint64_t modifier_{0};
  bool initialized_{false};
};

}  // namespace plugin_shadertoy_view

#endif  // STV_DMABUF_RING_H_
