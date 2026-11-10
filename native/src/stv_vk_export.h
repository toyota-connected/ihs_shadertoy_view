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
 * The exportable-image allocation follows maplibre_view's dmabuf_export.cc:
 * offer the driver every single-plane modifier it can both write and read, let
 * it choose, and keep LINEAR appended so creation cannot fail for want of one.
 */

#ifndef STV_VK_EXPORT_H_
#define STV_VK_EXPORT_H_

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>

namespace plugin_shadertoy_view {

/// The most memory planes an exported image can have: the VK_EXT
/// MEMORY_PLANE_0..3 aspects, and the ihs_pv frame's limit.
inline constexpr uint32_t kMaxExportPlanes = 4;

/// An image on the host's device whose memory is exported as a dma-buf, so the
/// compositor imports the very memory the shader wrote — no copy at the
/// boundary.
///
/// The image is TRANSFER_DST/TRANSFER_SRC rather than a color attachment: a
/// DRM-format-modifier image constrains tiling in ways that rendering directly
/// into it does not always survive, so the producer renders into a plain
/// optimal-tiled target and copies here. That copy is on-device and is what the
/// proven path does; rendering straight into the exported image is a later
/// optimization, not a correctness requirement.
struct StvExportImage {
  VkImage image{VK_NULL_HANDLE};
  VkDeviceMemory memory{VK_NULL_HANDLE};
  /// Owned by the exporter and stable for the image's life. The registry
  /// consumes the fd it is handed, so dup before every submit -- once per
  /// plane, since every plane lives in this one dma-buf.
  int dmabuf_fd{-1};
  uint64_t modifier{0};
  /// Memory planes of @modifier. Usually 1, but a compressed modifier keeps
  /// its metadata in extra planes -- AMD's DCC modifiers have 2 or 3 for a
  /// single-plane format -- and the compositor cannot import the image
  /// without all of them.
  uint32_t plane_count{0};
  std::array<uint32_t, kMaxExportPlanes> offsets{};
  std::array<uint32_t, kMaxExportPlanes> strides{};
  uint32_t width{0};
  uint32_t height{0};
};

/// Allocates dma-buf-exportable images on a device it does not own.
///
/// Every entry point resolves through the host's vkGetInstanceProcAddr, for the
/// same reason the renderer does: a host that serializes a shared queue by
/// interposing vkQueueSubmit is only correct if everyone goes through its
/// loader.
class StvVkExporter {
 public:
  StvVkExporter() = default;
  ~StvVkExporter() = default;

  // Non-copyable and non-movable: it holds borrowed device handles and is
  // owned by the producer for that producer's lifetime.
  StvVkExporter(const StvVkExporter&) = delete;
  StvVkExporter& operator=(const StvVkExporter&) = delete;
  StvVkExporter(StvVkExporter&&) = delete;
  StvVkExporter& operator=(StvVkExporter&&) = delete;

  /// Resolve entry points against the host's device. Returns false when the
  /// device was created without the external-memory / modifier extensions —
  /// which cannot be added after the fact, so the caller then has no dma-buf
  /// path at all and should say so rather than degrade silently.
  [[nodiscard]] bool Init(VkInstance instance,
                          VkPhysicalDevice physical_device,
                          VkDevice device,
                          PFN_vkGetInstanceProcAddr gipa);

  [[nodiscard]] bool ready() const { return device_ != VK_NULL_HANDLE; }

  /// Allocate an exportable image.
  ///
  /// @requested_modifier constrains the choice. Pass the modifier the grant
  /// named; the driver will otherwise pick whatever suits it, which is not the
  /// same question as what the compositor can import. On a Pi 5 that produced a
  /// Broadcom modifier outside the set the scanout plane advertises, and the
  /// view composited as nothing.
  ///
  /// A requested modifier must be one the driver lists for the format with
  /// transfer support; creation fails with a diagnostic otherwise, since
  /// passing it anyway is invalid usage. It may have several memory planes.
  ///
  /// DRM_FORMAT_MOD_INVALID means "no constraint" — offer the driver every
  /// single-plane modifier it can read and write and let it choose. Only safe
  /// when the grant really did negotiate one.
  [[nodiscard]] bool Create(uint32_t width,
                            uint32_t height,
                            uint64_t requested_modifier,
                            StvExportImage* out) const;

  void Destroy(StvExportImage* image) const;

  /// The DRM fourcc the exported images carry, matching their VkFormat.
  [[nodiscard]] static uint32_t fourcc();

  /// The VkFormat the exported images are allocated with.
  [[nodiscard]] static VkFormat format();

 private:
  VkInstance instance_{VK_NULL_HANDLE};
  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};

  PFN_vkGetPhysicalDeviceMemoryProperties memory_properties_{nullptr};
  PFN_vkGetPhysicalDeviceFormatProperties2 format_properties2_{nullptr};
  PFN_vkCreateImage create_image_{nullptr};
  PFN_vkDestroyImage destroy_image_{nullptr};
  PFN_vkGetImageMemoryRequirements image_memory_requirements_{nullptr};
  PFN_vkAllocateMemory allocate_memory_{nullptr};
  PFN_vkFreeMemory free_memory_{nullptr};
  PFN_vkBindImageMemory bind_image_memory_{nullptr};
  PFN_vkGetImageSubresourceLayout image_subresource_layout_{nullptr};
  PFN_vkGetImageDrmFormatModifierPropertiesEXT drm_modifier_properties_{
      nullptr};
  PFN_vkGetMemoryFdKHR memory_fd_{nullptr};
};

}  // namespace plugin_shadertoy_view

#endif  // STV_VK_EXPORT_H_
