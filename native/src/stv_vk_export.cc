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
 * The exportable-image allocation follows maplibre_view's dmabuf_export.cc;
 * see stv_vk_export.h.
 */

#include "stv_vk_export.h"

#include <drm_fourcc.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace plugin_shadertoy_view {
namespace {

constexpr const char* kTag = "[shadertoy_view] vk-export:";

// B8G8R8A8_UNORM pairs with DRM_FORMAT_ARGB8888: both are byte-order BGRA on a
// little-endian host, which is what a compositor's sampler expects.
constexpr VkFormat kExportFormat = VK_FORMAT_B8G8R8A8_UNORM;

uint32_t PickDeviceLocal(const VkPhysicalDeviceMemoryProperties& props,
                         uint32_t type_bits) {
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    const bool usable = (type_bits & (1U << i)) != 0;
    const bool device_local = (props.memoryTypes[i].propertyFlags &
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    if (usable && device_local) {
      return i;
    }
  }
  return UINT32_MAX;
}

// The modifiers to offer vkCreateImage, into @out. With a @requested one (not
// DRM_FORMAT_MOD_INVALID), only that, and only if the driver lists it for the
// format with transfer support -- false, with a diagnostic, otherwise.
bool CandidateModifiers(
    const std::vector<VkDrmFormatModifierPropertiesEXT>& modifier_props,
    uint64_t requested,
    std::vector<uint64_t>* out) {
  constexpr VkFormatFeatureFlags kNeeded =
      VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
  if (requested != DRM_FORMAT_MOD_INVALID) {
    // The grant named one. Offer only that: what the driver would prefer is a
    // different question from what the compositor can import, and picking for
    // efficiency here produces a buffer nothing on the other side can read.
    //
    // It has to be one the driver lists for this format, with transfer
    // support, and its plane count may be more than one: the compositor chose
    // it from what it can import, not from what this image can be.
    const auto listed = std::ranges::find_if(
        modifier_props, [requested](const auto& candidate) {
          return candidate.drmFormatModifier == requested;
        });
    if (listed == modifier_props.end() ||
        (listed->drmFormatModifierTilingFeatures & kNeeded) != kNeeded ||
        listed->drmFormatModifierPlaneCount > kMaxExportPlanes) {
      std::fprintf(stderr,
                   "%s the granted modifier 0x%016llx is not one this device "
                   "can export with transfer support for this format\n",
                   kTag, static_cast<unsigned long long>(requested));
      return false;
    }
    out->push_back(requested);
  } else {
    out->reserve(modifier_props.size() + 1);
    for (const auto& candidate : modifier_props) {
      if (candidate.drmFormatModifierPlaneCount == 1 &&
          (candidate.drmFormatModifierTilingFeatures & kNeeded) == kNeeded &&
          candidate.drmFormatModifier != DRM_FORMAT_MOD_LINEAR) {
        out->push_back(candidate.drmFormatModifier);
      }
    }
    out->push_back(DRM_FORMAT_MOD_LINEAR);
  }
  return true;
}

}  // namespace

uint32_t StvVkExporter::fourcc() {
  return DRM_FORMAT_ARGB8888;
}

VkFormat StvVkExporter::format() {
  return kExportFormat;
}

bool StvVkExporter::Init(VkInstance instance,
                         VkPhysicalDevice physical_device,
                         VkDevice device,
                         PFN_vkGetInstanceProcAddr gipa) {
  if (gipa == nullptr || device == VK_NULL_HANDLE) {
    return false;
  }
  instance_ = instance;
  physical_device_ = physical_device;

  auto get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  if (get_device_proc == nullptr) {
    std::fprintf(stderr, "%s could not resolve vkGetDeviceProcAddr\n", kTag);
    return false;
  }

  memory_properties_ =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
  format_properties2_ =
      reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
          gipa(instance, "vkGetPhysicalDeviceFormatProperties2"));

  create_image_ = reinterpret_cast<PFN_vkCreateImage>(
      get_device_proc(device, "vkCreateImage"));
  destroy_image_ = reinterpret_cast<PFN_vkDestroyImage>(
      get_device_proc(device, "vkDestroyImage"));
  image_memory_requirements_ =
      reinterpret_cast<PFN_vkGetImageMemoryRequirements>(
          get_device_proc(device, "vkGetImageMemoryRequirements"));
  allocate_memory_ = reinterpret_cast<PFN_vkAllocateMemory>(
      get_device_proc(device, "vkAllocateMemory"));
  free_memory_ = reinterpret_cast<PFN_vkFreeMemory>(
      get_device_proc(device, "vkFreeMemory"));
  bind_image_memory_ = reinterpret_cast<PFN_vkBindImageMemory>(
      get_device_proc(device, "vkBindImageMemory"));
  image_subresource_layout_ = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(
      get_device_proc(device, "vkGetImageSubresourceLayout"));
  drm_modifier_properties_ =
      reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
          get_device_proc(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
  memory_fd_ = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
      get_device_proc(device, "vkGetMemoryFdKHR"));

  // The modifier and external-memory entry points are the ones that actually
  // gate the dma-buf path — they are null when the host's device was created
  // without VK_EXT_image_drm_format_modifier / VK_KHR_external_memory_fd, and a
  // plugin cannot add extensions to someone else's device after the fact.
  if (format_properties2_ == nullptr || drm_modifier_properties_ == nullptr ||
      memory_fd_ == nullptr) {
    std::fprintf(stderr,
                 "%s the host's device lacks VK_EXT_image_drm_format_modifier "
                 "or VK_KHR_external_memory_fd; no dma-buf export is possible "
                 "on it\n",
                 kTag);
    return false;
  }
  if (memory_properties_ == nullptr || create_image_ == nullptr ||
      allocate_memory_ == nullptr || bind_image_memory_ == nullptr ||
      image_subresource_layout_ == nullptr) {
    std::fprintf(stderr, "%s core entry points missing\n", kTag);
    return false;
  }

  device_ = device;
  return true;
}

bool StvVkExporter::Create(uint32_t width,
                           uint32_t height,
                           uint64_t requested_modifier,
                           StvExportImage* out) const {
  if (!ready() || out == nullptr || width == 0 || height == 0) {
    return false;
  }
  *out = StvExportImage{};

  // Offer every single-plane modifier the driver can both write and read, and
  // let it choose — typically a tiled one, faster for both the copy in and the
  // compositor's sample. LINEAR is appended last as the guaranteed fallback so
  // creation cannot fail for want of a usable modifier.
  VkDrmFormatModifierPropertiesListEXT list{};
  list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
  VkFormatProperties2 props{};
  props.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  props.pNext = &list;
  format_properties2_(physical_device_, kExportFormat, &props);
  std::vector<VkDrmFormatModifierPropertiesEXT> modifier_props(
      list.drmFormatModifierCount);
  list.pDrmFormatModifierProperties = modifier_props.data();
  format_properties2_(physical_device_, kExportFormat, &props);

  std::vector<uint64_t> modifiers;
  if (!CandidateModifiers(modifier_props, requested_modifier, &modifiers)) {
    return false;
  }

  VkImageDrmFormatModifierListCreateInfoEXT modifier_list{};
  modifier_list.sType =
      VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
  modifier_list.drmFormatModifierCount =
      static_cast<uint32_t>(modifiers.size());
  modifier_list.pDrmFormatModifiers = modifiers.data();

  VkExternalMemoryImageCreateInfo external{};
  external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
  external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  external.pNext = &modifier_list;

  VkImageCreateInfo image_info{};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.pNext = &external;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = kExportFormat;
  image_info.extent = {width, height, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
  // Copied into by the producer, read by the compositor.
  image_info.usage =
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  VkImage image = VK_NULL_HANDLE;
  if (create_image_(device_, &image_info, nullptr, &image) != VK_SUCCESS) {
    std::fprintf(stderr, "%s vkCreateImage %ux%u failed\n", kTag, width,
                 height);
    return false;
  }

  VkImageDrmFormatModifierPropertiesEXT chosen{};
  chosen.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
  if (drm_modifier_properties_(device_, image, &chosen) != VK_SUCCESS) {
    destroy_image_(device_, image, nullptr);
    std::fprintf(stderr, "%s could not read back the chosen modifier\n", kTag);
    return false;
  }

  VkMemoryRequirements req{};
  image_memory_requirements_(device_, image, &req);
  VkPhysicalDeviceMemoryProperties mem_props{};
  memory_properties_(physical_device_, &mem_props);
  const uint32_t type_index = PickDeviceLocal(mem_props, req.memoryTypeBits);
  if (type_index == UINT32_MAX) {
    destroy_image_(device_, image, nullptr);
    std::fprintf(stderr, "%s no device-local memory type\n", kTag);
    return false;
  }

  // Dedicated + exportable: a dma-buf-exported image binds its memory 1:1, so
  // suballocating out of a pool is not an option here.
  VkMemoryDedicatedAllocateInfo dedicated{};
  dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated.image = image;
  VkExportMemoryAllocateInfo export_info{};
  export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
  export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  export_info.pNext = &dedicated;
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.pNext = &export_info;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = type_index;

  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (allocate_memory_(device_, &alloc, nullptr, &memory) != VK_SUCCESS) {
    destroy_image_(device_, image, nullptr);
    std::fprintf(stderr, "%s vkAllocateMemory failed\n", kTag);
    return false;
  }
  if (bind_image_memory_(device_, image, memory, 0) != VK_SUCCESS) {
    free_memory_(device_, memory, nullptr);
    destroy_image_(device_, image, nullptr);
    std::fprintf(stderr, "%s vkBindImageMemory failed\n", kTag);
    return false;
  }

  VkMemoryGetFdInfoKHR fd_info{};
  fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
  fd_info.memory = memory;
  fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  int fd = -1;
  if (memory_fd_(device_, &fd_info, &fd) != VK_SUCCESS || fd < 0) {
    free_memory_(device_, memory, nullptr);
    destroy_image_(device_, image, nullptr);
    std::fprintf(stderr, "%s vkGetMemoryFdKHR failed\n", kTag);
    return false;
  }

  // The chosen modifier's plane count, from the same list it was chosen from.
  // Every candidate offered above came from that list, so it is there.
  uint32_t plane_count = 0;
  for (const auto& candidate : modifier_props) {
    if (candidate.drmFormatModifier == chosen.drmFormatModifier) {
      plane_count = candidate.drmFormatModifierPlaneCount;
      break;
    }
  }
  if (plane_count == 0 || plane_count > kMaxExportPlanes) {
    static_cast<void>(close(fd));
    free_memory_(device_, memory, nullptr);
    destroy_image_(device_, image, nullptr);
    std::fprintf(
        stderr, "%s modifier 0x%016llx reports %u memory planes\n", kTag,
        static_cast<unsigned long long>(chosen.drmFormatModifier), plane_count);
    return false;
  }

  // Each plane's layout. Modifier images address their planes through the
  // MEMORY_PLANE aspects, not COLOR — asking for COLOR here returns garbage on
  // some drivers and an error on others.
  static constexpr std::array<VkImageAspectFlagBits, kMaxExportPlanes>
      kPlaneAspects{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
                    VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT,
                    VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT,
                    VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT};
  for (uint32_t i = 0; i < plane_count; ++i) {
    VkImageSubresource subresource{};
    subresource.aspectMask = kPlaneAspects.at(i);
    VkSubresourceLayout layout{};
    image_subresource_layout_(device_, image, &subresource, &layout);
    out->offsets.at(i) = static_cast<uint32_t>(layout.offset);
    out->strides.at(i) = static_cast<uint32_t>(layout.rowPitch);
  }

  out->image = image;
  out->memory = memory;
  out->dmabuf_fd = fd;
  out->modifier = chosen.drmFormatModifier;
  out->plane_count = plane_count;
  out->width = width;
  out->height = height;
  return true;
}

void StvVkExporter::Destroy(StvExportImage* image) const {
  if (image == nullptr || !ready()) {
    return;
  }
  if (image->dmabuf_fd >= 0) {
    static_cast<void>(close(image->dmabuf_fd));
  }
  if (image->image != VK_NULL_HANDLE) {
    destroy_image_(device_, image->image, nullptr);
  }
  if (image->memory != VK_NULL_HANDLE) {
    free_memory_(device_, image->memory, nullptr);
  }
  *image = StvExportImage{};
}

}  // namespace plugin_shadertoy_view
