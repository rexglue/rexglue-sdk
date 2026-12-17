/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the device extension requests out of VulkanDevice
 */

#pragma once

#include <algorithm>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/assert.h>
#include <rex/types.h>
#include "gpu/xenos/host/vulkan/vulkan_device.h"

namespace rex {
namespace gpu {
namespace vulkan {

/**
 * Returns the Vulkan API version used with a device: the device version, at most
 * VulkanDevice::kHighestUsedAPIVersion (1.0 with a 1.0 instance), keeping the device patch.
 */
inline u32 ResolveDeviceApiVersion(const u32 instance_api_version, const u32 device_api_version) {
  const u32 device_minor_version = VK_MAKE_API_VERSION(VK_API_VERSION_VARIANT(device_api_version),
                                                       VK_API_VERSION_MAJOR(device_api_version),
                                                       VK_API_VERSION_MINOR(device_api_version), 0);
  const u32 highest_minor_version = instance_api_version >= VK_MAKE_API_VERSION(0, 1, 1, 0)
                                        ? VulkanDevice::kHighestUsedAPIVersion
                                        : VK_MAKE_API_VERSION(0, 1, 0, 0);
  const u32 used_minor_version = std::min(device_minor_version, highest_minor_version);
  return VK_MAKE_API_VERSION(
      VK_API_VERSION_VARIANT(used_minor_version), VK_API_VERSION_MAJOR(used_minor_version),
      VK_API_VERSION_MINOR(used_minor_version), VK_API_VERSION_PATCH(device_api_version));
}

struct DeviceRequestInput {
  /** The used API version, from ResolveDeviceApiVersion. */
  u32 api_version = VK_MAKE_API_VERSION(0, 1, 0, 0);
  /** Whether the instance has VK_KHR_get_physical_device_properties2 or Vulkan 1.1. */
  bool instance_properties2 = false;
  bool with_gpu_emulation = false;
  bool with_swapchain = false;
  /** gpu.vulkan.device_fault: request VK_EXT_device_fault for fault reports on device loss. */
  bool device_fault = false;
  /** gpu.xenos.zero_copy_shared_memory: request VK_EXT_external_memory_host to import guest memory.
   */
  bool external_memory_host = false;
  /** gpu.vulkan.compute_subgroup_size_64: request VK_EXT_subgroup_size_control. */
  bool subgroup_size_control = false;
};

/** Extensions only needed while creating the device, true when enabled or core. */
struct DeviceCreationExtensions {
  bool ext_KHR_portability_subset = false;
  bool ext_1_2_KHR_driver_properties = false;
  bool ext_1_2_KHR_sampler_mirror_clamp_to_edge = false;
  bool ext_1_1_KHR_maintenance1 = false;
  bool ext_1_2_KHR_shader_float_controls = false;
  bool ext_EXT_fragment_shader_interlock = false;
  bool ext_1_3_EXT_shader_demote_to_helper_invocation = false;
};

struct DeviceRequest {
  u32 api_version = VK_MAKE_API_VERSION(0, 1, 0, 0);
  VulkanDevice::Extensions extensions;
  DeviceCreationExtensions creation;
  /** Names for VkDeviceCreateInfo, in the order the device lists them. */
  std::vector<std::string> enabled_extensions;
  /** Requested names the device lacks, sorted, without VK_KHR_portability_subset. */
  std::vector<std::string> missing_extensions;

  /** Whether VkPhysicalDeviceDynamicRenderingFeatures is chained instead of the 1.3 features. */
  bool ChainsDynamicRenderingFeatures() const {
    return api_version < VK_MAKE_API_VERSION(0, 1, 3, 0) &&
           extensions.ext_1_3_KHR_dynamic_rendering;
  }
};

/** Picks the device extensions to enable from those the device supports. */
inline DeviceRequest ResolveDeviceRequest(const DeviceRequestInput& input,
                                          std::span<const VkExtensionProperties> supported) {
  DeviceRequest request;
  request.api_version = input.api_version;
  const u32 api_version = input.api_version;
  const bool get_physical_device_properties2_supported = input.instance_properties2;
  const bool with_gpu_emulation = input.with_gpu_emulation;
  const bool with_swapchain = input.with_swapchain;

  std::unordered_map<std::string, bool*> requested_extensions;

  const auto request_promoted_extension = [&](const char* const name, u32 const major,
                                              u32 const minor, bool* const supported_ptr) {
    REX_ASSERT(supported_ptr != nullptr);
    if (api_version >= VK_MAKE_API_VERSION(0, major, minor, 0)) {
      *supported_ptr = true;
    } else {
      requested_extensions.emplace(name, supported_ptr);
    }
  };

#define REX_VK_STRUCT_EXTENSION(name) \
  requested_extensions.emplace("VK_" #name, &request.extensions.ext_##name);
#define REX_VK_LOCAL_EXTENSION(name) \
  requested_extensions.emplace("VK_" #name, &request.creation.ext_##name);
#define REX_VK_STRUCT_PROMOTED_EXTENSION(name, major, minor) \
  request_promoted_extension("VK_" #name, major, minor,      \
                             &request.extensions.ext_##major##_##minor##_##name);
#define REX_VK_LOCAL_PROMOTED_EXTENSION(name, major, minor) \
  request_promoted_extension("VK_" #name, major, minor,     \
                             &request.creation.ext_##major##_##minor##_##name);

  if (get_physical_device_properties2_supported) {
    // Must be enabled when the physical device is a portability subset device.
    REX_VK_LOCAL_EXTENSION(KHR_portability_subset)
    REX_VK_LOCAL_PROMOTED_EXTENSION(KHR_driver_properties, 1, 2)
  }

  REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_dedicated_allocation, 1, 1)
  // Required by VK_KHR_dedicated_allocation and VK_KHR_sampler_ycbcr_conversion.
  REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_get_memory_requirements2, 1, 1)
  // Required by VK_KHR_sampler_ycbcr_conversion.
  REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_bind_memory2, 1, 1)
  if (get_physical_device_properties2_supported) {
    REX_VK_STRUCT_EXTENSION(EXT_memory_budget)
    if (input.device_fault) {
      // Driver fault description after VK_ERROR_DEVICE_LOST.
      REX_VK_STRUCT_EXTENSION(EXT_device_fault)
    }
  }
  if (api_version >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_maintenance4, 1, 3)
  }

  if (with_swapchain) {
    REX_VK_STRUCT_EXTENSION(KHR_swapchain)
  }

  if (with_gpu_emulation) {
    REX_VK_LOCAL_PROMOTED_EXTENSION(KHR_sampler_mirror_clamp_to_edge, 1, 2)
    // Required by VK_KHR_sampler_ycbcr_conversion.
    REX_VK_LOCAL_PROMOTED_EXTENSION(KHR_maintenance1, 1, 1)
    REX_VK_STRUCT_EXTENSION(EXT_shader_stencil_export)
    REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_image_format_list, 1, 2)
    if (get_physical_device_properties2_supported) {
      REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_sampler_ycbcr_conversion, 1, 1)
      // Required by VK_KHR_spirv_1_4.
      REX_VK_LOCAL_PROMOTED_EXTENSION(KHR_shader_float_controls, 1, 2)
      REX_VK_LOCAL_EXTENSION(EXT_fragment_shader_interlock)
      // Its dependencies are core from 1.2.
      if (api_version >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
        REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_dynamic_rendering, 1, 3)
      }
      REX_VK_LOCAL_PROMOTED_EXTENSION(EXT_shader_demote_to_helper_invocation, 1, 3)
      // Required for nonblack YCbCr border color parity with D3D12.
      REX_VK_STRUCT_EXTENSION(EXT_custom_border_color)
      // Defines opaque black and custom border colors with swizzled image views.
      REX_VK_STRUCT_EXTENSION(EXT_border_color_swizzle)
      // Required for true null descriptors in bindless texture bindings.
      REX_VK_STRUCT_EXTENSION(EXT_robustness2)
      // Resets occlusion queries on the host once their results are read.
      REX_VK_STRUCT_PROMOTED_EXTENSION(EXT_host_query_reset, 1, 2)
      // Predicates draws on visibility query results.
      REX_VK_STRUCT_EXTENSION(EXT_conditional_rendering)
      // Exact depth bias in constant units on floating point depth buffers.
      REX_VK_STRUCT_EXTENSION(EXT_depth_bias_control)
      // Programmable sample locations for the Xenos MSAA pattern.
      REX_VK_STRUCT_EXTENSION(EXT_sample_locations)
      // Barycentric coordinates for exact interpolation of equal vertex values.
      REX_VK_STRUCT_EXTENSION(KHR_fragment_shader_barycentric)
      // Flat shading from the last vertex of a primitive.
      REX_VK_STRUCT_EXTENSION(EXT_provoking_vertex)
    }
    if (api_version >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
      REX_VK_STRUCT_PROMOTED_EXTENSION(KHR_spirv_1_4, 1, 2)
      if (get_physical_device_properties2_supported && input.external_memory_host) {
        // Imports guest memory as the shared memory buffer. Needs the 1.1 external memory.
        REX_VK_STRUCT_EXTENSION(EXT_external_memory_host)
      }
      if (get_physical_device_properties2_supported && input.subgroup_size_control) {
        REX_VK_STRUCT_PROMOTED_EXTENSION(EXT_subgroup_size_control, 1, 3)
      }
    }
  }

#undef REX_VK_STRUCT_EXTENSION
#undef REX_VK_LOCAL_EXTENSION
#undef REX_VK_STRUCT_PROMOTED_EXTENSION
#undef REX_VK_LOCAL_PROMOTED_EXTENSION

  for (const VkExtensionProperties& supported_extension : supported) {
    const auto requested_extension_it =
        requested_extensions.find(supported_extension.extensionName);
    if (requested_extension_it == requested_extensions.cend()) {
      continue;
    }
    REX_ASSERT(requested_extension_it->second != nullptr);
    if (!*requested_extension_it->second) {
      request.enabled_extensions.emplace_back(requested_extension_it->first);
      *requested_extension_it->second = true;
    }
  }

  for (const auto& [name, enabled] : requested_extensions) {
    // Only present on portability devices.
    if (!*enabled && name != "VK_KHR_portability_subset") {
      request.missing_extensions.push_back(name);
    }
  }
  std::sort(request.missing_extensions.begin(), request.missing_extensions.end());

  return request;
}

/**
 * Picks a queue family for copies to host memory apart from the graphics and compute family: the
 * first family with transfer but neither graphics nor compute, else the first with compute but not
 * graphics, else the first other family. Graphics and compute families can transfer whether or not
 * they report it. Returns UINT32_MAX when there is none.
 */
inline u32 SelectReadbackTransferQueueFamily(std::span<const VkQueueFamilyProperties> families,
                                             const u32 graphics_compute_family) {
  constexpr VkQueueFlags kGraphicsCompute = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  constexpr VkQueueFlags kAnyTransfer = kGraphicsCompute | VK_QUEUE_TRANSFER_BIT;
  u32 transfer_only = UINT32_MAX, compute = UINT32_MAX, other = UINT32_MAX;
  for (u32 i = 0; i < static_cast<u32>(families.size()); ++i) {
    const VkQueueFlags flags = families[i].queueFlags;
    if (i == graphics_compute_family || !families[i].queueCount || !(flags & kAnyTransfer)) {
      continue;
    }
    if (!(flags & kGraphicsCompute)) {
      transfer_only = std::min(transfer_only, i);
    } else if (!(flags & VK_QUEUE_GRAPHICS_BIT)) {
      compute = std::min(compute, i);
    } else {
      other = std::min(other, i);
    }
  }
  if (transfer_only != UINT32_MAX) {
    return transfer_only;
  }
  return compute != UINT32_MAX ? compute : other;
}

/**
 * Whether fragmentShaderBarycentric may be enabled on the driver. MoltenVK advertises it, but
 * SPIRV-Cross does not lower the PerVertexKHR inputs used for interpolation to MSL.
 */
inline bool IsFragmentShaderBarycentricUsable(const VkDriverId driver_id) {
  return driver_id != VK_DRIVER_ID_MOLTENVK;
}

/**
 * Whether dynamic rendering without attachments rasterizes at the sample count of the pipeline.
 * MoltenVK rasterizes it at 1 sample, and a render pass without attachments at the sample count of
 * the pipeline last created for it.
 */
inline bool IsAttachmentlessDynamicRenderingMultisampled(const VkDriverId driver_id) {
  return driver_id != VK_DRIVER_ID_MOLTENVK;
}

/**
 * Whether fine derivatives tell apart the pixels of a quad, as the early interlock depth test needs
 * to keep whole quads executing. SPIRV-Cross lowers them to Metal's dfdx and dfdy, with which
 * pixels of a quad stop executing on MoltenVK.
 */
inline bool AreFineDerivativesPerPixel(const VkDriverId driver_id) {
  return driver_id != VK_DRIVER_ID_MOLTENVK;
}

/**
 * Whether image views of the 4:2:2 formats may have a component swizzle. MoltenVK fails to create
 * them.
 */
inline bool AreSwizzled422ImageViewsSupported(const VkDriverId driver_id) {
  return driver_id != VK_DRIVER_ID_MOLTENVK;
}

/**
 * Whether the driver contracts only sums with a product as a direct operand in shaders that
 * preserve infinity and NaN. MoltenVK compiles those in Metal's safe math mode, and turns every
 * operation with NoContraction into a function call.
 */
inline bool ContractsOnlyDirectProducts(const VkDriverId driver_id) {
  return driver_id == VK_DRIVER_ID_MOLTENVK;
}

/** Whether fragment shaders may use OpGroupNonUniformQuadSwap. */
inline bool AreFragmentQuadSwapsSupported(
    const VkShaderStageFlags subgroup_supported_stages,
    const VkSubgroupFeatureFlags subgroup_supported_operations) {
  return (subgroup_supported_stages & VK_SHADER_STAGE_FRAGMENT_BIT) &&
         (subgroup_supported_operations & VK_SUBGROUP_FEATURE_QUAD_BIT);
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace rex
