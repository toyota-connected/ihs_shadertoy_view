/*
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
 */

// The ihs_pv face of the engine: publishes "views/shadertoy-view" and adapts
// the registry's per-view callbacks onto the shared GL engine. Dart dlopens
// this library and calls stv_register_ihs_pv() once before the first view.

#include <drm_fourcc.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

#include "ihs/platform_view.h"
#include "standard_codec.h"
#include "stv_api.h"
#include "stv_gl_engine.h"
#include "stv_vk_producer.h"

namespace plugin_shadertoy_view {
namespace {

constexpr const char* kTag = "[shadertoy_view]";
constexpr const char* kViewType = "views/shadertoy-view";

// The embedder packs pointer coordinates in the Android PointerCoords layout,
// where x is the 8th double of a contact's row and y the 9th
// (platform_view_touch.h reads exactly these indices for getX/getY).
constexpr size_t kCoordIndexX = 7;
constexpr size_t kCoordIndexY = 8;
constexpr size_t kMinCoordsPerContact = 9;

int32_t IdOf(void* user_data) {
  return static_cast<int32_t>(reinterpret_cast<intptr_t>(user_data));
}

// What renegotiation needs to re-run ihs_pv_negotiate for a view.
struct ViewRecord {
  IhsPlatformView* view{nullptr};
  bool needs_alpha{false};
};

// Live views by id. The factory and every callback run on the platform thread,
// and this is touched from nowhere else, so it needs no lock.
std::unordered_map<int32_t, ViewRecord>& LiveViews() {
  static std::unordered_map<int32_t, ViewRecord> views;
  return views;
}

// Read @key from the decoded params as a double, leaving @out alone when the
// key is absent, empty, or not a number.
bool ParamDouble(const std::unordered_map<std::string, std::string>& params,
                 const char* key,
                 double& out) {
  const auto it = params.find(key);
  if (it == params.end() || it->second.empty()) {
    return false;
  }
  char* end = nullptr;
  const double value = std::strtod(it->second.c_str(), &end);
  if (end == it->second.c_str()) {
    return false;  // no conversion; leave the default in place
  }
  out = value;
  return true;
}

// Read @key as a boolean. Accepts the Dart bool spellings plus "1"/"0".
bool ParamBool(const std::unordered_map<std::string, std::string>& params,
               const char* key,
               bool& out) {
  const auto it = params.find(key);
  if (it == params.end()) {
    return false;
  }
  const std::string& value = it->second;
  if (value == "true" || value == "1") {
    out = true;
    return true;
  }
  if (value == "false" || value == "0") {
    out = false;
    return true;
  }
  return false;
}

void ParamString(const std::unordered_map<std::string, std::string>& params,
                 const char* key,
                 std::string& out) {
  if (const auto it = params.find(key); it != params.end()) {
    out = it->second;
  }
}

ViewConfig DecodeConfig(const IhsPvCreateInfo* info) {
  ViewConfig config;
  if (info->params == nullptr || info->params_size == 0) {
    return config;
  }
  const auto params = DecodeStringMap(info->params, info->params_size);
  ParamString(params, "shader", config.shader_source);
  ParamString(params, "shader_path", config.shader_path);
  ParamString(params, "media_dir", config.media_dir);
  ParamDouble(params, "time_scale", config.time_scale);
  ParamDouble(params, "target_fps", config.target_fps);
  ParamBool(params, "paused", config.paused);
  ParamBool(params, "audio", config.audio_enabled);
  ParamBool(params, "needs_alpha", config.needs_alpha);
  return config;
}

// Ask for a zero-copy dma-buf path with explicit fences where they exist.
//
// The software floor is deliberately NOT in the requirement yet: without the
// SOFTWARE_SHM bit a negotiation can hard-fail with IHS_PV_ERR_UNSUPPORTED,
// which is the honest outcome for now — a CPU-rendered Shadertoy frame is not
// a useful fallback, and pretending otherwise would hide a real failure. The
// four GPU backends all offer TEXTURE_DMABUF_IMPORT.
bool Negotiate(IhsPlatformView* view, bool needs_alpha, IhsPvGrant& grant) {
  IhsPvRequirements requirements{};
  requirements.struct_size = sizeof(IhsPvRequirements);
  requirements.kinds = IHS_PV_KIND_TEXTURE_DMABUF_IMPORT;
  requirements.formats = nullptr;
  requirements.format_count = 0;  // empty list: any format the backend offers
  requirements.needs_alpha = needs_alpha ? 1 : 0;
  requirements.sync = IHS_PV_SYNC_EXPLICIT_PREFERRED;
  requirements.z_order = IHS_PV_Z_BELOW_FLUTTER;

  grant = IhsPvGrant{};
  grant.struct_size = sizeof(IhsPvGrant);
  const int result = ihs_pv_negotiate(view, &requirements, &grant);
  if (result != IHS_PV_OK) {
    std::fprintf(stderr,
                 "%s negotiate failed (%d); this backend cannot grant a "
                 "dma-buf import path\n",
                 kTag, result);
    return false;
  }
  if (grant.granted_kind != IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) {
    std::fprintf(stderr, "%s unexpected granted kind 0x%x\n", kTag,
                 grant.granted_kind);
    return false;
  }

  // A requirement with an empty format list means "any format the backend
  // offers", and the grant is documented to carry the chosen fourcc. In
  // practice it can come back zeroed — the backend never picked one. gbm will
  // happily allocate against a zero fourcc, but eglCreateImageKHR rejects it
  // with EGL_BAD_MATCH, so the failure surfaces much later and looks like a
  // driver problem. Choose the format here instead.
  if (grant.format.fourcc == 0) {
    grant.format.fourcc =
        needs_alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
    std::fprintf(stderr, "%s the grant named no format; using %s\n", kTag,
                 needs_alpha ? "ARGB8888" : "XRGB8888");
  }
  return true;
}

void OnResize(void* user_data, double width, double height) {
  if (width <= 0.0 || height <= 0.0) {
    return;
  }
  // Documented as PHYSICAL device pixels, already DPR-scaled.
  const int32_t id = IdOf(user_data);
  const auto w = static_cast<uint32_t>(width);
  const auto h = static_cast<uint32_t>(height);
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->Resize(w, h);
    return;
  }
  StvGlEngine::Instance().ResizeView(id, w, h);
}

void OnTouch(void* user_data,
             int32_t action,
             int32_t point_count,
             size_t pointer_data_size,
             const double* pointer_data) {
  if (pointer_data == nullptr || point_count <= 0) {
    return;
  }
  // The ABI comment reads as though pointer_data_size were the per-contact
  // stride, but the registry passes the TOTAL length of the coordinate vector
  // (platform_views_handler.cc hands it getRawPointerCoords().size()). Treat it
  // as the total and derive the stride, which is correct under either reading
  // for the single contact Shadertoy can use.
  const size_t stride = pointer_data_size / static_cast<size_t>(point_count);
  if (stride < kMinCoordsPerContact) {
    return;
  }
  // Shadertoy has no multi-touch concept, so only the first contact is used.
  const int32_t id = IdOf(user_data);
  const double x = pointer_data[kCoordIndexX];
  const double y = pointer_data[kCoordIndexY];
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->OnTouch(action, x, y);
    return;
  }
  StvGlEngine::Instance().OnTouch(id, action, x, y);
}

void OnRejectGesture(void* user_data) {
  // The sequence was taken away from this view; drop the drag so the shader
  // does not see a contact that never lifts.
  const int32_t id = IdOf(user_data);
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->CancelTouch();
    return;
  }
  StvGlEngine::Instance().CancelTouch(id);
}

void OnSetSuspended(void* user_data, uint8_t suspended) {
  const int32_t id = IdOf(user_data);
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->SetSuspended(suspended != 0);
    return;
  }
  StvGlEngine::Instance().SetSuspended(id, suspended != 0);
}

// The grant was revoked — an output or mode switch, a plane change, a lease
// withdrawn. Negotiate again and hand the engine the new format so it rebuilds
// its ring; the old buffers are torn down as part of that.
void OnRenegotiate(void* user_data) {
  const int32_t id = IdOf(user_data);
  const auto& views = LiveViews();
  const auto it = views.find(id);
  if (it == views.end()) {
    return;
  }
  IhsPvGrant grant{};
  if (!Negotiate(it->second.view, it->second.needs_alpha, grant)) {
    // Nothing more to try: the view stays up but stops producing, with the
    // reason already logged by Negotiate.
    std::fprintf(stderr,
                 "%s view %d: renegotiation failed; the view will stop "
                 "producing frames\n",
                 kTag, id);
    return;
  }
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->Renegotiated(grant);
    return;
  }
  StvGlEngine::Instance().Renegotiated(id, grant);
}

void OnDispose(void* user_data) {
  const int32_t id = IdOf(user_data);
  LiveViews().erase(id);
  // Both paths block until the render thread has released its GPU objects. The
  // shell tears the backend down right after this returns, so returning early
  // would leave a thread touching a dead device or display.
  if (StvFindVkProducer(id) != nullptr) {
    StvRemoveVkProducer(id);
    return;
  }
  // At shutdown the shell removes the platform-view host before it disposes
  // the views. The release fences of the frames still out then never signal,
  // and waiting on them holds the exit up by a timeout per buffer. Dispose
  // runs on the platform thread, so the capability query can be asked here,
  // and it answers NO_REGISTRY exactly when the host is gone.
  IhsPvCapabilities caps{};
  caps.struct_size = sizeof(IhsPvCapabilities);
  const bool host_gone =
      ihs_pv_query_capabilities(&caps) == IHS_PV_ERR_NO_REGISTRY;
  StvGlEngine::Instance().RemoveView(id, host_gone);
}

int ShadertoyFactory(const IhsPvCreateInfo* info,
                     void* /*factory_user_data*/,
                     IhsPlatformView* view,
                     IhsPvCallbacks* out_callbacks,
                     void** out_user_data) {
  if (info == nullptr || view == nullptr || out_callbacks == nullptr ||
      out_user_data == nullptr) {
    return IHS_PV_ERR_INVALID;
  }
  // Probe rather than switch on the backend key: each native-context accessor
  // answers only for the backend that provides it, which is exactly the
  // question being asked. EGL first — that path is the more exercised of the
  // two — then Vulkan.
  const bool use_gl = StvGlEngine::BackendAvailable();
  const bool use_vulkan = !use_gl && StvVulkanBackendAvailable();
  if (!use_gl && !use_vulkan) {
    std::fprintf(stderr,
                 "%s neither an EGL nor a Vulkan backend is active; view %d "
                 "cannot be created\n",
                 kTag, info->id);
    return IHS_PV_ERR_UNSUPPORTED;
  }

  const ViewConfig config = DecodeConfig(info);

  IhsPvGrant grant{};
  if (!Negotiate(view, config.needs_alpha, grant)) {
    return IHS_PV_ERR_UNSUPPORTED;
  }

  // The create rect is in logical pixels; the resize callback reports physical.
  // Until the first resize arrives, assume a 1:1 ratio.
  //
  // A platform view is routinely created before layout has run, so this size is
  // often 0. Pass that through rather than substituting a placeholder: the
  // engine reads "no size" as "not renderable yet" and waits for the resize,
  // whereas a 1x1 stand-in would have it try, and fail, to build a 1x1 ring.
  const double logical_width = info->width > 0.0 ? info->width : 0.0;
  const double logical_height = info->height > 0.0 ? info->height : 0.0;

  LiveViews()[info->id] =
      ViewRecord{.view = view, .needs_alpha = config.needs_alpha};

  if (use_vulkan) {
    auto producer = StvVkProducer::Create(
        view, info->id, grant, static_cast<uint32_t>(logical_width),
        static_cast<uint32_t>(logical_height), logical_width, logical_height,
        config);
    if (!producer) {
      LiveViews().erase(info->id);
      return IHS_PV_ERR_UNSUPPORTED;
    }
    StvRegisterVkProducer(info->id, std::move(producer));
  } else {
    StvGlEngine::Instance().AddView(view, info->id, grant,
                                    static_cast<uint32_t>(logical_width),
                                    static_cast<uint32_t>(logical_height),
                                    logical_width, logical_height, config);
  }

  out_callbacks->struct_size = sizeof(IhsPvCallbacks);
  out_callbacks->resize = OnResize;
  out_callbacks->on_touch = OnTouch;
  // accept_gesture is a no-op for this view: nothing changes when the arena
  // awards us a sequence we are already tracking. reject_gesture matters.
  // Both are currently left unwired by the registry (kListener passes null),
  // so the cancel touch action is what actually resets a drag today.
  out_callbacks->accept_gesture = nullptr;
  out_callbacks->reject_gesture = OnRejectGesture;
  out_callbacks->set_suspended = OnSetSuspended;
  out_callbacks->renegotiate = OnRenegotiate;
  out_callbacks->dispose = OnDispose;

  // The engine owns the view; carry only the id so the callbacks can address
  // it without a dangling pointer if teardown races. The ABI types user_data as
  // void*, so stuffing an integer into it is the ABI's shape, not a choice
  // made here.
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  *out_user_data = reinterpret_cast<void*>(static_cast<intptr_t>(info->id));
  return IHS_PV_OK;
}

void RegisterFactory(void* /*user_data*/) {
  const int result =
      ihs_pv_register_factory(kViewType, ShadertoyFactory, nullptr);
  if (result != IHS_PV_OK) {
    std::fprintf(stderr,
                 "%s ihs_pv_register_factory failed (%d); no shadertoy view "
                 "can be created\n",
                 kTag, result);
  }
}

}  // namespace
}  // namespace plugin_shadertoy_view

// Dart calls this on its UI thread, but ihs_pv_register_factory is
// platform-thread only. Post it there. Ordering is safe: the task lands on the
// platform runner's queue now, ahead of the flutter/platform_views "create"
// that Dart can only send after this returns, and that queue is FIFO.
//
// Both helpers are weak imports. A host that predates them gets the direct
// call from the calling thread, which is what earlier versions of this plugin
// always did.
extern "C" STV_EXPORT void stv_register_ihs_pv(void) {
  using plugin_shadertoy_view::RegisterFactory;
  if (ihs_pv_is_platform_thread != nullptr &&
      ihs_pv_is_platform_thread() != 0) {
    RegisterFactory(nullptr);
    return;
  }
  if (ihs_pv_post_platform_task != nullptr) {
    const int result = ihs_pv_post_platform_task(RegisterFactory, nullptr);
    if (result == IHS_PV_OK) {
      return;
    }
    std::fprintf(stderr,
                 "%s could not post registration to the platform thread (%d); "
                 "registering from the calling thread\n",
                 plugin_shadertoy_view::kTag, result);
  }
  RegisterFactory(nullptr);
}
