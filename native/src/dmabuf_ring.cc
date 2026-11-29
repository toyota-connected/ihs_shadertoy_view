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
 * gl_map_renderer.cc; see dmabuf_ring.h.
 */

#include "dmabuf_ring.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace plugin_shadertoy_view {
namespace {

constexpr const char* kTag = "[shadertoy_view] ring:";

// A compositor that has not released a buffer within this long is wedged;
// carrying on with a torn frame beats deadlocking the render thread forever.
constexpr int kReleaseFenceTimeoutMs = 1000;

// Standard DRM render-node minor range, scanned when EGL will not name its own
// device.
constexpr int kRenderNodeMinFirst = 128;
constexpr int kRenderNodeMinLast = 191;

// Describe @error_number. std::strerror is not thread safe and the two
// strerror_r variants disagree across libcs (glibc returns char*, musl and XSI
// return int), so go through <system_error>, which is both thread safe and
// portable.
std::string ErrnoText(int error_number) {
  return std::generic_category().message(error_number);
}

// Close @fd and clear it. A close(2) failure is not actionable here, and
// retrying a failed close is itself unsafe (the descriptor may already have
// been reused), so the result is deliberately discarded.
void CloseFd(int& fd) {
  if (fd >= 0) {
    static_cast<void>(close(fd));
    fd = -1;
  }
}

// Has @fence_fd signaled? A sync_file becomes readable when it signals, so a
// zero-timeout poll is the test. Never blocks: one engine thread drives every
// view, so waiting here would stall the other views behind whichever one the
// compositor happens to be holding.
bool FenceSignaled(int fence_fd) {
  if (fence_fd < 0) {
    return true;  // nothing outstanding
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

// Wait for @fence_fd to signal, then close it. A sync_file becomes readable
// when it signals, so poll() is the wait. Only teardown blocks like this —
// freeing memory the compositor is still scanning out is not survivable, so
// there the wait is mandatory.
void WaitAndCloseFence(int& fence_fd) {
  if (fence_fd < 0) {
    return;
  }
  pollfd entry{};
  entry.fd = fence_fd;
  entry.events = POLLIN;
  for (;;) {
    const int rc = poll(&entry, 1, kReleaseFenceTimeoutMs);
    if (rc < 0 && errno == EINTR) {
      continue;  // a signal, not a failure — resume the wait
    }
    if (rc == 0) {
      std::fprintf(stderr, "%s release fence timed out after %d ms\n", kTag,
                   kReleaseFenceTimeoutMs);
    } else if (rc < 0) {
      std::fprintf(stderr, "%s poll on release fence failed: %s\n", kTag,
                   ErrnoText(errno).c_str());
    }
    break;
  }
  CloseFd(fence_fd);
}

bool HasEglExtension(EGLDisplay display, const char* name) {
  // A NULL display queries the client extensions, which is where the device
  // extensions live.
  const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
  if (extensions == nullptr) {
    return false;
  }
  const std::string haystack(extensions);
  const std::string needle(name);
  size_t pos = haystack.find(needle);
  while (pos != std::string::npos) {
    // Match on whole space-separated tokens so "EGL_KHR_fence" does not match
    // inside "EGL_KHR_fence_sync".
    const bool start_ok = (pos == 0) || (haystack[pos - 1] == ' ');
    const size_t end = pos + needle.size();
    const bool end_ok = (end == haystack.size()) || (haystack[end] == ' ');
    if (start_ok && end_ok) {
      return true;
    }
    pos = haystack.find(needle, pos + 1);
  }
  return false;
}

}  // namespace

DmabufRing::~DmabufRing() {
  Destroy();
}

bool DmabufRing::ResolveEglFunctions() {
  if (create_image_ != nullptr) {
    return true;
  }
  create_image_ =
      reinterpret_cast<PfnCreateImage>(eglGetProcAddress("eglCreateImageKHR"));
  destroy_image_ = reinterpret_cast<PfnDestroyImage>(
      eglGetProcAddress("eglDestroyImageKHR"));
  image_target_texture_ = reinterpret_cast<PfnImageTargetTexture>(
      eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  if (create_image_ == nullptr || destroy_image_ == nullptr ||
      image_target_texture_ == nullptr) {
    std::fprintf(stderr,
                 "%s EGL_EXT_image_dma_buf_import unavailable; no zero-copy "
                 "path on this driver\n",
                 kTag);
    create_image_ = nullptr;
    return false;
  }

  // Explicit-sync fence export is optional and all-or-nothing: without the
  // full trio the ring CPU-waits instead.
  create_sync_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
      eglGetProcAddress("eglCreateSyncKHR"));
  destroy_sync_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
      eglGetProcAddress("eglDestroySyncKHR"));
  dup_native_fence_fd_ = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
      eglGetProcAddress("eglDupNativeFenceFDANDROID"));
  if (create_sync_ == nullptr || destroy_sync_ == nullptr ||
      dup_native_fence_fd_ == nullptr) {
    create_sync_ = nullptr;
    destroy_sync_ = nullptr;
    dup_native_fence_fd_ = nullptr;
    std::fprintf(stderr,
                 "%s EGL_ANDROID_native_fence_sync unavailable; falling back "
                 "to a CPU wait per frame\n",
                 kTag);
  }
  return true;
}

int DmabufRing::OpenRenderNode() const {
  // Preferred: ask EGL which DRM render node backs this display. Hardcoding
  // renderD128 picks the wrong GPU on any multi-device host (a laptop with an
  // iGPU and a dGPU, or an SoC whose display and render nodes are separate).
#if defined(EGL_EXT_device_query) && defined(EGL_EXT_device_drm_render_node)
  if (HasEglExtension(EGL_NO_DISPLAY, "EGL_EXT_device_query")) {
    auto query_display_attrib =
        reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
            eglGetProcAddress("eglQueryDisplayAttribEXT"));
    auto query_device_string = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
        eglGetProcAddress("eglQueryDeviceStringEXT"));
    EGLAttrib device_attrib = 0;
    if (query_display_attrib != nullptr && query_device_string != nullptr &&
        query_display_attrib(display_, EGL_DEVICE_EXT, &device_attrib) ==
            EGL_TRUE) {
      // EGL hands the device back as an EGLAttrib, so the round trip through
      // an integer is the API's, not a choice made here.
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      auto* device = reinterpret_cast<EGLDeviceEXT>(device_attrib);
      const char* path =
          query_device_string(device, EGL_DRM_RENDER_NODE_FILE_EXT);
      if (path != nullptr) {
        const int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
          return fd;
        }
        std::fprintf(stderr, "%s open(%s) named by EGL failed: %s\n", kTag,
                     path, ErrnoText(errno).c_str());
      }
    }
  }
#endif

  // Fallback: scan the render-node minor range.
  for (int minor = kRenderNodeMinFirst; minor <= kRenderNodeMinLast; ++minor) {
    std::array<char, 32> path{};
    std::snprintf(path.data(), path.size(), "/dev/dri/renderD%d", minor);
    const int fd = open(path.data(), O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      return fd;
    }
  }
  std::fprintf(stderr, "%s no usable DRM render node found\n", kTag);
  return -1;
}

bool DmabufRing::EnsureGbmDevice(gbm_device* host_gbm) {
  if (gbm_ != nullptr) {
    return true;
  }
  // On a DRM/KMS backend the shell hands us its device; borrow it so the
  // buffers come from the same allocator the display controller scans out of.
  if (host_gbm != nullptr) {
    gbm_ = host_gbm;
    return true;
  }
  // wayland-egl: the shell has no gbm device, so open a render node ourselves.
  render_node_fd_ = OpenRenderNode();
  if (render_node_fd_ < 0) {
    return false;
  }
  owned_gbm_ = gbm_create_device(render_node_fd_);
  if (owned_gbm_ == nullptr) {
    std::fprintf(stderr, "%s gbm_create_device failed\n", kTag);
    CloseFd(render_node_fd_);
    return false;
  }
  gbm_ = owned_gbm_;
  return true;
}

bool DmabufRing::AllocateSlot(Slot& slot) {
  // A real (non-LINEAR, non-INVALID) modifier from the grant means the
  // compositor picked a tiling it can import; honor it so the GPU is not forced
  // into a linear write path.
  if (modifier_ != DRM_FORMAT_MOD_LINEAR &&
      modifier_ != DRM_FORMAT_MOD_INVALID) {
    const std::array<uint64_t, 1> modifiers{modifier_};
    slot.bo = gbm_bo_create_with_modifiers(gbm_, width_, height_, fourcc_,
                                           modifiers.data(), modifiers.size());
    if (slot.bo != nullptr) {
      return true;
    }
    std::fprintf(
        stderr, "%s modifier 0x%llx rejected for %ux%u; retrying LINEAR\n",
        kTag, static_cast<unsigned long long>(modifier_), width_, height_);
  }

  // LINEAR via usage flags. SCANOUT is what lets vc4 and the other
  // CMA/display-contiguous drivers hand back a buffer the display controller
  // can actually scan out; without it AddFB2 rejects the fd and every frame
  // falls back to GL composition.
  slot.bo = gbm_bo_create(
      gbm_, width_, height_, fourcc_,
      GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR);
  if (slot.bo == nullptr) {
    // Some drivers refuse scanout for large or unusual sizes. A buffer the
    // compositor samples as a texture is still zero-copy, so drop SCANOUT
    // rather than the whole view.
    slot.bo = gbm_bo_create(gbm_, width_, height_, fourcc_,
                            GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
  }
  if (slot.bo == nullptr) {
    std::fprintf(stderr, "%s gbm_bo_create %ux%u fourcc 0x%x failed\n", kTag,
                 width_, height_, fourcc_);
    return false;
  }
  // The allocation was made LINEAR by usage flag, so its layout is linear
  // whatever the driver reports. vc4 answers DRM_FORMAT_MOD_INVALID for a
  // usage-flag allocation, which AddFB2WithModifiers then rejects; say LINEAR
  // explicitly so the compositor can build its framebuffer.
  modifier_ = DRM_FORMAT_MOD_LINEAR;
  return true;
}

bool DmabufRing::ImportSlot(Slot& slot) {
  slot.dmabuf_fd = gbm_bo_get_fd(slot.bo);
  if (slot.dmabuf_fd < 0) {
    std::fprintf(stderr, "%s gbm_bo_get_fd failed\n", kTag);
    return false;
  }
  const uint64_t bo_modifier = gbm_bo_get_modifier(slot.bo);
  if (bo_modifier != DRM_FORMAT_MOD_INVALID) {
    modifier_ = bo_modifier;
  }
  // Every plane the allocator laid out, not just plane 0: a DCC modifier puts
  // its compression metadata in a second plane, and an import that omits it is
  // refused with EGL_BAD_MATCH.
  const int planes = gbm_bo_get_plane_count(slot.bo);
  if (planes < 1 || std::cmp_greater(planes, kMaxPlanes)) {
    std::fprintf(stderr, "%s gbm reports %d planes for modifier 0x%llx\n", kTag,
                 planes, static_cast<unsigned long long>(modifier_));
    return false;
  }
  slot.plane_count = static_cast<uint32_t>(planes);
  for (uint32_t i = 0; i < slot.plane_count; ++i) {
    slot.offsets.at(i) = gbm_bo_get_offset(slot.bo, static_cast<int>(i));
    slot.strides.at(i) =
        gbm_bo_get_stride_for_plane(slot.bo, static_cast<int>(i));
  }

  // Import the dma-buf as an EGLImage and bind it to a texture. Writes to that
  // texture land in the shared memory the compositor imports.
  struct PlaneAttribs {
    EGLint fd;
    EGLint offset;
    EGLint pitch;
    EGLint modifier_lo;
    EGLint modifier_hi;
  };
  static constexpr std::array<PlaneAttribs, kMaxPlanes> kPlaneAttribs{{
      {.fd = EGL_DMA_BUF_PLANE0_FD_EXT,
       .offset = EGL_DMA_BUF_PLANE0_OFFSET_EXT,
       .pitch = EGL_DMA_BUF_PLANE0_PITCH_EXT,
       .modifier_lo = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
       .modifier_hi = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
      {.fd = EGL_DMA_BUF_PLANE1_FD_EXT,
       .offset = EGL_DMA_BUF_PLANE1_OFFSET_EXT,
       .pitch = EGL_DMA_BUF_PLANE1_PITCH_EXT,
       .modifier_lo = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
       .modifier_hi = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
      {.fd = EGL_DMA_BUF_PLANE2_FD_EXT,
       .offset = EGL_DMA_BUF_PLANE2_OFFSET_EXT,
       .pitch = EGL_DMA_BUF_PLANE2_PITCH_EXT,
       .modifier_lo = EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
       .modifier_hi = EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
      {.fd = EGL_DMA_BUF_PLANE3_FD_EXT,
       .offset = EGL_DMA_BUF_PLANE3_OFFSET_EXT,
       .pitch = EGL_DMA_BUF_PLANE3_PITCH_EXT,
       .modifier_lo = EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
       .modifier_hi = EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
  }};
  std::vector<EGLint> attribs = {
      EGL_WIDTH,
      static_cast<EGLint>(width_),
      EGL_HEIGHT,
      static_cast<EGLint>(height_),
      EGL_LINUX_DRM_FOURCC_EXT,
      static_cast<EGLint>(fourcc_),
  };
  for (uint32_t i = 0; i < slot.plane_count; ++i) {
    const PlaneAttribs& names = kPlaneAttribs.at(i);
    attribs.insert(attribs.end(),
                   {names.fd, slot.dmabuf_fd, names.offset,
                    static_cast<EGLint>(slot.offsets.at(i)), names.pitch,
                    static_cast<EGLint>(slot.strides.at(i))});
    if (modifier_ != DRM_FORMAT_MOD_INVALID) {
      attribs.insert(
          attribs.end(),
          {names.modifier_lo, static_cast<EGLint>(modifier_ & 0xFFFFFFFFU),
           names.modifier_hi, static_cast<EGLint>(modifier_ >> 32U)});
    }
  }
  attribs.push_back(EGL_NONE);

  slot.image =
      create_image_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                    static_cast<EGLClientBuffer>(nullptr), attribs.data());
  if (slot.image == EGL_NO_IMAGE_KHR) {
    // Print the whole descriptor: an import rejection is almost always a
    // format/modifier mismatch, and the fourcc and modifier are the only way to
    // tell which.
    const uint32_t fourcc_bytes = fourcc_;
    std::fprintf(stderr,
                 "%s eglCreateImageKHR(dmabuf) failed: 0x%x — %ux%u fourcc "
                 "0x%08x '%c%c%c%c' modifier 0x%016llx (gbm reported "
                 "0x%016llx) %u plane(s), plane 0 stride %u offset %u\n",
                 kTag, eglGetError(), width_, height_, fourcc_,
                 static_cast<char>(fourcc_bytes & 0xFF),
                 static_cast<char>((fourcc_bytes >> 8) & 0xFF),
                 static_cast<char>((fourcc_bytes >> 16) & 0xFF),
                 static_cast<char>((fourcc_bytes >> 24) & 0xFF),
                 static_cast<unsigned long long>(modifier_),
                 static_cast<unsigned long long>(bo_modifier), slot.plane_count,
                 slot.strides[0], slot.offsets[0]);
    return false;
  }

  glGenTextures(1, &slot.texture);
  glBindTexture(GL_TEXTURE_2D, slot.texture);
  image_target_texture_(GL_TEXTURE_2D, static_cast<GLeglImageOES>(slot.image));
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);

  glGenFramebuffers(1, &slot.framebuffer);
  glBindFramebuffer(GL_FRAMEBUFFER, slot.framebuffer);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         slot.texture, 0);
  const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    std::fprintf(stderr, "%s ring framebuffer incomplete: 0x%x\n", kTag,
                 status);
    return false;
  }
  return true;
}

bool DmabufRing::Init(EGLDisplay display,
                      gbm_device* host_gbm,
                      uint32_t width,
                      uint32_t height,
                      uint32_t fourcc,
                      uint64_t modifier) {
  Destroy();
  if (width == 0 || height == 0) {
    return false;
  }
  display_ = display;
  width_ = width;
  height_ = height;
  fourcc_ = fourcc;
  modifier_ = modifier;

  if (!ResolveEglFunctions() || !EnsureGbmDevice(host_gbm)) {
    Destroy();
    return false;
  }
  for (Slot& slot : slots_) {
    if (!AllocateSlot(slot) || !ImportSlot(slot)) {
      Destroy();
      return false;
    }
  }
  next_slot_ = 0;
  id_base_ = next_id_base_;
  next_id_base_ += static_cast<uint32_t>(kRingSize);
  initialized_ = true;
  return true;
}

void DmabufRing::DestroySlot(Slot& slot) {
  if (slot.framebuffer != 0) {
    glDeleteFramebuffers(1, &slot.framebuffer);
  }
  if (slot.texture != 0) {
    glDeleteTextures(1, &slot.texture);
  }
  if (slot.image != EGL_NO_IMAGE_KHR && destroy_image_ != nullptr &&
      display_ != EGL_NO_DISPLAY) {
    destroy_image_(display_, slot.image);
  }
  // The compositor may still hold this buffer. Waiting on the outstanding
  // release fence before freeing the memory it names is what keeps teardown
  // from pulling a buffer out from under an in-flight scanout.
  WaitAndCloseFence(slot.release_fence_fd);
  // gbm_bo_get_fd hands out a new fd the ring owns; gbm_bo_destroy does not
  // close it.
  CloseFd(slot.dmabuf_fd);
  if (slot.bo != nullptr) {
    gbm_bo_destroy(slot.bo);
  }
  slot = Slot{};
}

void DmabufRing::DropReleaseFences() {
  for (Slot& slot : slots_) {
    CloseFd(slot.release_fence_fd);
  }
}

void DmabufRing::Destroy() {
  for (Slot& slot : slots_) {
    DestroySlot(slot);
  }
  if (owned_gbm_ != nullptr) {
    gbm_device_destroy(owned_gbm_);
    owned_gbm_ = nullptr;
  }
  CloseFd(render_node_fd_);
  gbm_ = nullptr;
  initialized_ = false;
  next_slot_ = 0;
  width_ = 0;
  height_ = 0;
}

int DmabufRing::Acquire() {
  if (!initialized_) {
    return -1;
  }
  const int slot_index = next_slot_;
  Slot& slot = slots_[static_cast<size_t>(slot_index)];
  // Backpressure: never overwrite a buffer the compositor has not released.
  // Reporting "not ready" rather than waiting is what keeps one view's slow
  // compositor from stalling every other view on the shared engine thread —
  // the caller simply retries at its next deadline, which is the frame it
  // would have rendered anyway.
  if (!FenceSignaled(slot.release_fence_fd)) {
    return -1;
  }
  CloseFd(slot.release_fence_fd);
  next_slot_ = (next_slot_ + 1) % kRingSize;
  return slot_index;
}

GLuint DmabufRing::Framebuffer(int slot) const {
  if (!initialized_ || slot < 0 || slot >= kRingSize) {
    return 0;
  }
  return slots_[static_cast<size_t>(slot)].framebuffer;
}

ExportedBuffer DmabufRing::Describe(int slot) const {
  ExportedBuffer out;
  if (!initialized_ || slot < 0 || slot >= kRingSize) {
    return out;
  }
  const Slot& source = slots_[static_cast<size_t>(slot)];
  out.fourcc = fourcc_;
  out.modifier = modifier_;
  out.width = width_;
  out.height = height_;
  out.plane_count = source.plane_count;
  out.offsets = source.offsets;
  out.strides = source.strides;
  out.fd = source.dmabuf_fd;
  // Stable per slot for the ring's lifetime, so the registry imports each
  // buffer once and reuses the import on every later submit; fresh for every
  // ring, so a rebuild is never sampled through the old ring's imports.
  out.buffer_id = BufferId(slot);
  return out;
}

void DmabufRing::SetReleaseFence(int slot, int fence_fd) {
  if (!initialized_ || slot < 0 || slot >= kRingSize) {
    CloseFd(fence_fd);
    return;
  }
  Slot& target = slots_[static_cast<size_t>(slot)];
  // A submit should not hand back a second fence for a slot whose previous one
  // was never consumed, but leaking an fd if it does would be unbounded.
  CloseFd(target.release_fence_fd);
  target.release_fence_fd = fence_fd;
}

int DmabufRing::ExportAcquireFence() {
  if (create_sync_ != nullptr) {
    // EGLSyncKHR is itself a pointer typedef; a const here would qualify the
    // pointer rather than the pointee and reads as a mistake.
    EGLSyncKHR sync =
        create_sync_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (sync != EGL_NO_SYNC_KHR) {
      // The fence command has to reach the GL server AFTER the sync object is
      // inserted, or eglDupNativeFenceFDANDROID returns -1.
      glFlush();
      const int fence_fd = dup_native_fence_fd_(display_, sync);
      destroy_sync_(display_, sync);
      if (fence_fd >= 0) {
        return fence_fd;  // ownership passes to the caller
      }
    }
  }
  // No explicit sync: the buffer has to be ready by the time it is submitted,
  // so wait on the GPU here instead.
  GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  if (fence != nullptr) {
    constexpr GLuint64 kFenceTimeoutNs = 1'000'000'000;  // 1 s safety cap
    glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, kFenceTimeoutNs);
    glDeleteSync(fence);
  } else {
    glFinish();
  }
  return -1;
}

}  // namespace plugin_shadertoy_view
