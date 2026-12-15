/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/string/text.h>
#include "gpu/xenos/host/vulkan/vulkan_device.h"
#include "gpu/xenos/host/vulkan/vulkan_device_fault.h"
#include "gpu/xenos/host/vulkan/vulkan_device_request.h"
#include "gpu/xenos/host/vulkan/vulkan_objects.h"
#include "gpu/xenos/host/vulkan/vulkan_to_string.h"
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
#include <format>
#include <rex/platform/perf.h>
#endif

namespace rex {
namespace gpu {
namespace vulkan {

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
namespace {

// api_version is the device's own version, so runs compare across changes of the used version.
void PublishDeviceRunInfo(const VulkanDevice::Properties& properties, u32 api_version,
                          bool driver_properties) {
  rex::platform::SetRunInfo("backend", "vulkan");
  rex::platform::SetRunInfo("gpu", properties.deviceName);
  rex::platform::SetRunInfo("vendor_id", std::format("0x{:04X}", properties.vendorID));
  rex::platform::SetRunInfo("device_id", std::format("0x{:04X}", properties.deviceID));
  rex::platform::SetRunInfo(
      "api_version", std::format("{}.{}.{}", VK_VERSION_MAJOR(api_version),
                                 VK_VERSION_MINOR(api_version), VK_VERSION_PATCH(api_version)));
  rex::platform::SetRunInfo("driver_version", std::format("0x{:X}", properties.driverVersion));
  if (driver_properties) {
    rex::platform::SetRunInfo("driver_id",
                              std::format("{}", static_cast<u32>(properties.driverID)));
    rex::platform::SetRunInfo("driver_name", properties.driverName);
    rex::platform::SetRunInfo("driver_info", properties.driverInfo);
  }
}

}  // namespace
#endif

template <typename Structure, VkStructureType StructureType>
struct VulkanFeatures {
  Structure supported = objects::BuildStructure<Structure>(StructureType);
  Structure enabled = objects::BuildStructure<Structure>(StructureType);

  void Link(VkPhysicalDeviceFeatures2& supported_features_2,
            VkDeviceCreateInfo& device_create_info) {
    supported.pNext = supported_features_2.pNext;
    supported_features_2.pNext = &supported;
    enabled.pNext = const_cast<void*>(device_create_info.pNext);
    device_create_info.pNext = &enabled;
  }
};

std::unique_ptr<VulkanDevice> VulkanDevice::CreateIfSupported(
    const VulkanInstance* const vulkan_instance, const VkPhysicalDevice physical_device,
    const bool with_gpu_emulation, const bool with_swapchain, const VulkanSettings& settings,
    const bool import_host_memory) {
  REX_ASSERT(vulkan_instance != nullptr);
  REX_ASSERT(physical_device != nullptr);

  const VulkanInstance::Functions& ifn = vulkan_instance->GetFunctions();

  VkPhysicalDeviceProperties properties = {};
  ifn.vkGetPhysicalDeviceProperties(physical_device, &properties);

  const u32 unclamped_api_version = properties.apiVersion;
  properties.apiVersion =
      ResolveDeviceApiVersion(vulkan_instance->GetAPIVersion(), unclamped_api_version);

  VkPhysicalDeviceFeatures supported_features = {};
  ifn.vkGetPhysicalDeviceFeatures(physical_device, &supported_features);

  if (with_gpu_emulation) {
    if (!supported_features.independentBlend) {
      REXUI_WARN(
          "Vulkan device '{}' doesn't support the independentBlend feature "
          "required for GPU emulation",
          std::string_view{properties.deviceName});
      return nullptr;
    }
    if (!supported_features.fragmentStoresAndAtomics) {
      REXUI_WARN(
          "Vulkan device '{}' doesn't support fragmentStoresAndAtomics, which "
          "is required for Vulkan GPU emulation parity",
          std::string_view{properties.deviceName});
      return nullptr;
    }
    if (!supported_features.vertexPipelineStoresAndAtomics) {
      REXUI_WARN(
          "Vulkan device '{}' doesn't support vertexPipelineStoresAndAtomics, which "
          "is required for Vulkan GPU emulation parity",
          std::string_view{properties.deviceName});
      return nullptr;
    }
    if (settings.require_geometry_shader.Get() && !supported_features.geometryShader) {
      REXUI_WARN(
          "Vulkan device '{}' doesn't support geometryShader, but "
          "vulkan.require_geometry_shader=true",
          std::string_view{properties.deviceName});
      return nullptr;
    }
    if (settings.require_fill_mode_non_solid.Get() && !supported_features.fillModeNonSolid) {
      REXUI_WARN(
          "Vulkan device '{}' doesn't support fillModeNonSolid, but "
          "vulkan.require_fill_mode_non_solid=true",
          std::string_view{properties.deviceName});
      return nullptr;
    }
  }

  auto device = std::make_unique<VulkanDevice>(Key{}, vulkan_instance, physical_device);
  device->requires_geometry_shader_ = settings.require_geometry_shader.Get();
  device->requires_fill_mode_non_solid_ = settings.require_fill_mode_non_solid.Get();

  const bool get_physical_device_properties2_supported =
      vulkan_instance->GetExtensions().ext_1_1_KHR_get_physical_device_properties2;

  std::vector<VkExtensionProperties> supported_extensions;
  {
    u32 supported_extension_count = 0;
    const VkResult get_supported_extension_count_result = ifn.vkEnumerateDeviceExtensionProperties(
        physical_device, nullptr, &supported_extension_count, nullptr);
    if (get_supported_extension_count_result != VK_SUCCESS &&
        get_supported_extension_count_result != VK_INCOMPLETE) {
      REXUI_WARN("Failed to get the Vulkan device '{}' extension count",
                 std::string_view{properties.deviceName});
      return nullptr;
    }
    if (supported_extension_count) {
      supported_extensions.resize(supported_extension_count);
      if (ifn.vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                                   &supported_extension_count,
                                                   supported_extensions.data()) != VK_SUCCESS) {
        REXUI_WARN("Failed to get the Vulkan device '{}' extensions",
                   std::string_view{properties.deviceName});
        return nullptr;
      }
      REX_ASSERT(supported_extension_count == supported_extensions.size());
    }
  }

  const DeviceRequest request =
      ResolveDeviceRequest({.api_version = properties.apiVersion,
                            .instance_properties2 = get_physical_device_properties2_supported,
                            .with_gpu_emulation = with_gpu_emulation,
                            .with_swapchain = with_swapchain,
                            .device_fault = settings.device_fault.Get(),
                            .external_memory_host = import_host_memory,
                            .subgroup_size_control = settings.compute_subgroup_size_64.Get()},
                           supported_extensions);
  device->extensions_ = request.extensions;
  const DeviceCreationExtensions& creation = request.creation;

  std::vector<const char*> enabled_extensions;
  enabled_extensions.reserve(request.enabled_extensions.size());
  for (const std::string& enabled_extension : request.enabled_extensions) {
    enabled_extensions.push_back(enabled_extension.c_str());
  }

  if (with_swapchain && !device->extensions_.ext_KHR_swapchain) {
    REXUI_WARN("Vulkan device '{}' doesn't support swapchains",
               std::string_view{properties.deviceName});
    return nullptr;
  }

  auto device_create_info =
      objects::BuildStructure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);

  device_create_info.enabledExtensionCount = static_cast<u32>(enabled_extensions.size());
  device_create_info.ppEnabledExtensionNames = enabled_extensions.data();

  auto properties_2 = objects::BuildStructure<VkPhysicalDeviceProperties2>(
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);

  auto supported_features_2 = objects::BuildStructure<VkPhysicalDeviceFeatures2>(
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);

  VulkanFeatures<VkPhysicalDeviceVulkan12Features,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES>
      features_1_2;
  VulkanFeatures<VkPhysicalDeviceVulkan13Features,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES>
      features_1_3;
  VulkanFeatures<VkPhysicalDevicePortabilitySubsetFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR>
      features_khr_portability_subset;
  auto properties_1_1_subgroup = objects::BuildStructure<VkPhysicalDeviceSubgroupProperties>(
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
  VkPhysicalDeviceDriverPropertiesKHR properties_1_2_khr_driver_properties = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
      .pNext = nullptr,
      .driverID = VkDriverId(0),
      .driverName = {},
      .driverInfo = {},
      .conformanceVersion = {}};
  auto properties_1_2_khr_shader_float_controls =
      objects::BuildStructure<VkPhysicalDeviceFloatControlsProperties>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES);
  VulkanFeatures<VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT>
      features_ext_fragment_shader_interlock;
  VulkanFeatures<VkPhysicalDeviceDynamicRenderingFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR>
      features_1_3_khr_dynamic_rendering;
  VulkanFeatures<VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT>
      features_1_3_ext_shader_demote_to_helper_invocation;
  VulkanFeatures<VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT>
      features_ext_non_seamless_cube_map;
  VulkanFeatures<VkPhysicalDeviceCustomBorderColorFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT>
      features_ext_custom_border_color;
  VulkanFeatures<VkPhysicalDeviceBorderColorSwizzleFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT>
      features_ext_border_color_swizzle;
  auto properties_ext_custom_border_color =
      objects::BuildStructure<VkPhysicalDeviceCustomBorderColorPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT);
  VulkanFeatures<VkPhysicalDeviceRobustness2FeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT>
      features_ext_robustness2;
  VulkanFeatures<VkPhysicalDeviceHostQueryResetFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES_EXT>
      features_1_2_ext_host_query_reset;
  VulkanFeatures<VkPhysicalDeviceConditionalRenderingFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT>
      features_ext_conditional_rendering;
  VulkanFeatures<VkPhysicalDeviceDepthBiasControlFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT>
      features_ext_depth_bias_control;
  auto properties_ext_sample_locations =
      objects::BuildStructure<VkPhysicalDeviceSampleLocationsPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT);
  VulkanFeatures<VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR>
      features_khr_fragment_shader_barycentric;
  VulkanFeatures<VkPhysicalDeviceProvokingVertexFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT>
      features_ext_provoking_vertex;
  auto properties_ext_provoking_vertex =
      objects::BuildStructure<VkPhysicalDeviceProvokingVertexPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_PROPERTIES_EXT);
  VulkanFeatures<VkPhysicalDeviceFaultFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT>
      features_ext_device_fault;
  auto properties_ext_external_memory_host =
      objects::BuildStructure<VkPhysicalDeviceExternalMemoryHostPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT);

  VulkanFeatures<VkPhysicalDeviceSubgroupSizeControlFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT>
      features_1_3_ext_subgroup_size_control;
  auto properties_1_3_ext_subgroup_size_control =
      objects::BuildStructure<VkPhysicalDeviceSubgroupSizeControlPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT);

  const bool subgroup_properties_queried = get_physical_device_properties2_supported &&
                                           properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0);
  if (get_physical_device_properties2_supported) {
    if (subgroup_properties_queried) {
      properties_1_1_subgroup.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_1_subgroup;
    }
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
      features_1_2.Link(supported_features_2, device_create_info);
    }
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
      features_1_3.Link(supported_features_2, device_create_info);
    } else {
      if (request.ChainsDynamicRenderingFeatures()) {
        features_1_3_khr_dynamic_rendering.Link(supported_features_2, device_create_info);
      }
      if (creation.ext_1_3_EXT_shader_demote_to_helper_invocation) {
        features_1_3_ext_shader_demote_to_helper_invocation.Link(supported_features_2,
                                                                 device_create_info);
      }
    }
    if (creation.ext_KHR_portability_subset) {
      features_khr_portability_subset.Link(supported_features_2, device_create_info);
    }
    if (creation.ext_1_2_KHR_driver_properties) {
      properties_1_2_khr_driver_properties.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_2_khr_driver_properties;
    }
    if (creation.ext_1_2_KHR_shader_float_controls) {
      properties_1_2_khr_shader_float_controls.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_2_khr_shader_float_controls;
    }
    if (creation.ext_EXT_fragment_shader_interlock) {
      features_ext_fragment_shader_interlock.Link(supported_features_2, device_create_info);
    }
    if (creation.ext_EXT_non_seamless_cube_map) {
      features_ext_non_seamless_cube_map.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_custom_border_color) {
      features_ext_custom_border_color.Link(supported_features_2, device_create_info);
      properties_ext_custom_border_color.pNext = properties_2.pNext;
      properties_2.pNext = &properties_ext_custom_border_color;
    }
    if (device->extensions_.ext_EXT_border_color_swizzle) {
      features_ext_border_color_swizzle.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_robustness2) {
      features_ext_robustness2.Link(supported_features_2, device_create_info);
    }
    if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 2, 0) &&
        device->extensions_.ext_1_2_EXT_host_query_reset) {
      features_1_2_ext_host_query_reset.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_conditional_rendering) {
      features_ext_conditional_rendering.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_depth_bias_control) {
      features_ext_depth_bias_control.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_sample_locations) {
      properties_ext_sample_locations.pNext = properties_2.pNext;
      properties_2.pNext = &properties_ext_sample_locations;
    }
    if (device->extensions_.ext_KHR_fragment_shader_barycentric) {
      features_khr_fragment_shader_barycentric.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_provoking_vertex) {
      features_ext_provoking_vertex.Link(supported_features_2, device_create_info);
      properties_ext_provoking_vertex.pNext = properties_2.pNext;
      properties_2.pNext = &properties_ext_provoking_vertex;
    }
    if (device->extensions_.ext_EXT_device_fault) {
      features_ext_device_fault.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_external_memory_host) {
      properties_ext_external_memory_host.pNext = properties_2.pNext;
      properties_2.pNext = &properties_ext_external_memory_host;
    }
    if (device->extensions_.ext_1_3_EXT_subgroup_size_control) {
      if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0)) {
        features_1_3_ext_subgroup_size_control.Link(supported_features_2, device_create_info);
      }
      properties_1_3_ext_subgroup_size_control.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_3_ext_subgroup_size_control;
    }
    ifn.vkGetPhysicalDeviceProperties2(physical_device, &properties_2);
    ifn.vkGetPhysicalDeviceFeatures2(physical_device, &supported_features_2);
  }

  u32 queue_family_count = 0;
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_family_count, nullptr);
  std::vector<VkQueueFamilyProperties> queue_families(queue_family_count);
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_family_count,
                                               queue_families.data());

  device->queue_families_.resize(queue_family_count);

  u32 first_queue_family_graphics_compute_sparse_binding = UINT32_MAX;
  u32 first_queue_family_graphics_compute = UINT32_MAX;
  u32 first_queue_family_sparse_binding = UINT32_MAX;
  bool has_presentation_queue_family = false;

  for (u32 queue_family_index = 0; queue_family_index < queue_family_count; ++queue_family_index) {
    QueueFamily& queue_family = device->queue_families_[queue_family_index];
    const VkQueueFamilyProperties& queue_family_properties = queue_families[queue_family_index];

    const VkQueueFlags queue_unsupported_flags = ~queue_family_properties.queueFlags;
    queue_family.timestamp_valid_bits = queue_family_properties.timestampValidBits;

    if (!(queue_unsupported_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
      first_queue_family_graphics_compute =
          std::min(queue_family_index, first_queue_family_graphics_compute);
    }

    if (with_gpu_emulation && supported_features.sparseBinding &&
        !(queue_unsupported_flags & VK_QUEUE_SPARSE_BINDING_BIT)) {
      first_queue_family_sparse_binding =
          std::min(queue_family_index, first_queue_family_sparse_binding);
      if (!(queue_unsupported_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
        first_queue_family_graphics_compute_sparse_binding =
            std::min(queue_family_index, first_queue_family_graphics_compute_sparse_binding);
      }
    }

    if (with_swapchain) {
#if REX_PLATFORM_WIN32
      queue_family.may_support_presentation =
          vulkan_instance->GetExtensions().ext_KHR_win32_surface &&
          ifn.vkGetPhysicalDeviceWin32PresentationSupportKHR(physical_device, queue_family_index);
#else
      queue_family.may_support_presentation = true;
#endif
      if (queue_family.may_support_presentation) {
        queue_family.queues.resize(std::max(static_cast<size_t>(1), queue_family.queues.size()));
        has_presentation_queue_family = true;
      }
    }
  }

  if (first_queue_family_graphics_compute == UINT32_MAX) {
    REXUI_WARN(
        "Vulkan device '{}' doesn't provide a graphics and compute queue "
        "family",
        std::string_view{properties.deviceName});
    return nullptr;
  }

  if (with_swapchain && !has_presentation_queue_family) {
    REXUI_WARN(
        "Vulkan device '{}' doesn't provide a queue family that supports "
        "presentation",
        std::string_view{properties.deviceName});
    return nullptr;
  }

  if (first_queue_family_sparse_binding == UINT32_MAX) {
    supported_features.sparseBinding = VK_FALSE;
  }
  if (!supported_features.sparseBinding) {
    supported_features.sparseResidencyBuffer = VK_FALSE;
    supported_features.sparseResidencyImage2D = VK_FALSE;
    supported_features.sparseResidencyImage3D = VK_FALSE;
    supported_features.sparseResidency2Samples = VK_FALSE;
    supported_features.sparseResidency4Samples = VK_FALSE;
    supported_features.sparseResidency8Samples = VK_FALSE;
    supported_features.sparseResidency16Samples = VK_FALSE;
    supported_features.sparseResidencyAliased = VK_FALSE;
  }

  if (first_queue_family_graphics_compute_sparse_binding != UINT32_MAX) {
    device->queue_family_graphics_compute_ = first_queue_family_graphics_compute_sparse_binding;
    device->queue_family_sparse_binding_ = first_queue_family_graphics_compute_sparse_binding;
  } else {
    device->queue_family_graphics_compute_ = first_queue_family_graphics_compute;
    device->queue_family_sparse_binding_ = first_queue_family_sparse_binding;
  }

  device->queue_families_[device->queue_family_graphics_compute_].queues.resize(
      std::max(static_cast<size_t>(1),
               device->queue_families_[device->queue_family_graphics_compute_].queues.size()));
  if (device->queue_family_sparse_binding_ != UINT32_MAX) {
    device->queue_families_[device->queue_family_sparse_binding_].queues.resize(
        std::max(static_cast<size_t>(1),
                 device->queue_families_[device->queue_family_sparse_binding_].queues.size()));
  }
  if (with_gpu_emulation && settings.readback_transfer_queue.Get()) {
    device->queue_family_readback_transfer_ =
        SelectReadbackTransferQueueFamily(queue_families, device->queue_family_graphics_compute_);
    if (device->queue_family_readback_transfer_ != UINT32_MAX) {
      std::vector<std::unique_ptr<Queue>>& transfer_queues =
          device->queue_families_[device->queue_family_readback_transfer_].queues;
      transfer_queues.resize(std::max(static_cast<size_t>(1), transfer_queues.size()));
      REXUI_INFO("Vulkan device '{}': resolve readback copies use queue family {}",
                 std::string_view{properties.deviceName}, device->queue_family_readback_transfer_);
    } else {
      REXUI_INFO(
          "Vulkan device '{}' has no queue family apart from graphics for resolve readback "
          "copies, which stay on the graphics queue",
          std::string_view{properties.deviceName});
    }
  }

  size_t max_enabled_queues_per_family = 0;
  for (const QueueFamily& queue_family : device->queue_families_) {
    max_enabled_queues_per_family =
        std::max(queue_family.queues.size(), max_enabled_queues_per_family);
  }
  const std::vector<f32> queue_priorities(max_enabled_queues_per_family, 1.0f);
  std::vector<VkDeviceQueueCreateInfo> queue_create_infos;
  for (size_t queue_family_index = 0; queue_family_index < device->queue_families_.size();
       ++queue_family_index) {
    const QueueFamily& queue_family = device->queue_families_[queue_family_index];
    if (queue_family.queues.empty()) {
      continue;
    }
    VkDeviceQueueCreateInfo& queue_create_info = queue_create_infos.emplace_back();
    queue_create_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_create_info.pNext = nullptr;
    queue_create_info.flags = 0;
    queue_create_info.queueFamilyIndex = static_cast<u32>(queue_family_index);
    queue_create_info.queueCount = static_cast<u32>(queue_family.queues.size());
    queue_create_info.pQueuePriorities = queue_priorities.data();
  }
  device_create_info.queueCreateInfoCount = static_cast<u32>(queue_create_infos.size());
  device_create_info.pQueueCreateInfos = queue_create_infos.data();

  // Only used features are enabled, as drivers may take faster paths with others disabled.
  device->properties_.apiVersion = properties.apiVersion;
  device->properties_.driverVersion = properties.driverVersion;
  device->properties_.vendorID = properties.vendorID;
  device->properties_.deviceID = properties.deviceID;
  rex::string::CopyTruncating(device->properties_.deviceName, properties.deviceName,
                              sizeof(device->properties_.deviceName));

  REXUI_INFO(
      "Vulkan device '{}': API {}.{}.{} ({}.{} used), vendor 0x{:04X}, device 0x{:04X}, "
      "driver version 0x{:X}",
      std::string_view{properties.deviceName}, VK_VERSION_MAJOR(unclamped_api_version),
      VK_VERSION_MINOR(unclamped_api_version), VK_VERSION_PATCH(unclamped_api_version),
      VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion),
      properties.vendorID, properties.deviceID, properties.driverVersion);
  for (const std::string& missing_extension : request.missing_extensions) {
    REXUI_INFO("Vulkan device '{}' lacks extension {}", std::string_view{properties.deviceName},
               missing_extension);
  }

  REXUI_DEBUG("Enabled Vulkan device extensions:");
  for (u32 enabled_extension_index = 0;
       enabled_extension_index < device_create_info.enabledExtensionCount;
       ++enabled_extension_index) {
    REXUI_DEBUG("* {}", device_create_info.ppEnabledExtensionNames[enabled_extension_index]);
  }

  REXUI_DEBUG("Vulkan device properties and enabled features:");

  VkPhysicalDeviceFeatures enabled_features = {};
  device_create_info.pEnabledFeatures = &enabled_features;

#define REX_VK_LIMIT(name)                           \
  device->properties_.name = properties.limits.name; \
  REXUI_DEBUG("* " #name ": {}", properties.limits.name);
#define REX_VK_ENUM_LIMIT(name, type)                \
  device->properties_.name = properties.limits.name; \
  REXUI_DEBUG("* " #name ": {}", vk::to_string(static_cast<vk::type>(properties.limits.name)));
#define REX_VK_FEATURE(name)                          \
  enabled_features.name = supported_features.name;    \
  device->properties_.name = supported_features.name; \
  if (supported_features.name) {                      \
    REXUI_DEBUG("* " #name);                          \
  }
#define REX_VK_PROPERTY_2(structure, name)     \
  device->properties_.name = (structure).name; \
  REXUI_DEBUG("* " #name ": {}", (structure).name);
#define REX_VK_ENUM_PROPERTY_2(structure, name, type) \
  device->properties_.name = (structure).name;        \
  REXUI_DEBUG("* " #name ": {}", vk::to_string(static_cast<vk::type>((structure).name)));
#define REX_VK_FEATURE_2(structure, name)                \
  (structure).enabled.name = (structure).supported.name; \
  device->properties_.name = (structure).supported.name; \
  if ((structure).supported.name) {                      \
    REXUI_DEBUG("* " #name);                             \
  }
#define REX_VK_FEATURE_IMPLIED(name) \
  device->properties_.name = true;   \
  REXUI_DEBUG("* " #name);

  if (creation.ext_1_2_KHR_driver_properties) {
    REX_VK_ENUM_PROPERTY_2(properties_1_2_khr_driver_properties, driverID, DriverId);
    rex::string::CopyTruncating(device->properties_.driverName,
                                properties_1_2_khr_driver_properties.driverName,
                                sizeof(device->properties_.driverName));
    rex::string::CopyTruncating(device->properties_.driverInfo,
                                properties_1_2_khr_driver_properties.driverInfo,
                                sizeof(device->properties_.driverInfo));
    REXUI_DEBUG("* driverName: {}", properties_1_2_khr_driver_properties.driverName);
    if (properties_1_2_khr_driver_properties.driverInfo[0]) {
      REXUI_DEBUG("* driverInfo: {}", properties_1_2_khr_driver_properties.driverInfo);
    }
    REXUI_DEBUG("* conformanceVersion: {}.{}.{}.{}",
                properties_1_2_khr_driver_properties.conformanceVersion.major,
                properties_1_2_khr_driver_properties.conformanceVersion.minor,
                properties_1_2_khr_driver_properties.conformanceVersion.subminor,
                properties_1_2_khr_driver_properties.conformanceVersion.patch);
  }

  if (subgroup_properties_queried) {
    device->properties_.subgroupSupportedStages = properties_1_1_subgroup.supportedStages;
    device->properties_.subgroupSupportedOperations = properties_1_1_subgroup.supportedOperations;
    REXUI_DEBUG(
        "* subgroupSupportedStages: {}",
        vk::to_string(static_cast<vk::ShaderStageFlags>(properties_1_1_subgroup.supportedStages)));
    REXUI_DEBUG("* subgroupSupportedOperations: {}",
                vk::to_string(static_cast<vk::SubgroupFeatureFlags>(
                    properties_1_1_subgroup.supportedOperations)));
  }

  REX_VK_LIMIT(maxImageDimension2D)
  REX_VK_LIMIT(maxImageDimension3D)
  REX_VK_LIMIT(maxImageDimensionCube)
  REX_VK_LIMIT(maxImageArrayLayers)
  REX_VK_LIMIT(maxStorageBufferRange)
  REX_VK_LIMIT(maxSamplerAllocationCount)
  REX_VK_LIMIT(maxPerStageDescriptorSamplers)
  REX_VK_LIMIT(maxPerStageDescriptorStorageBuffers)
  REX_VK_LIMIT(maxPerStageDescriptorSampledImages)
  REX_VK_LIMIT(maxPerStageResources)
  REX_VK_LIMIT(maxVertexOutputComponents)
  REX_VK_LIMIT(maxTessellationEvaluationOutputComponents)
  REX_VK_LIMIT(maxGeometryInputComponents)
  REX_VK_LIMIT(maxGeometryOutputComponents)
  REX_VK_LIMIT(maxFragmentInputComponents)
  REX_VK_LIMIT(maxFragmentCombinedOutputResources)
  REX_VK_LIMIT(maxFragmentDualSrcAttachments)
  REX_VK_LIMIT(maxSamplerAnisotropy)
  REX_VK_LIMIT(maxViewportDimensions[0])
  REX_VK_LIMIT(maxViewportDimensions[1])
  REX_VK_LIMIT(minUniformBufferOffsetAlignment)
  REX_VK_LIMIT(minStorageBufferOffsetAlignment)
  REX_VK_LIMIT(maxFramebufferWidth)
  REX_VK_LIMIT(maxFramebufferHeight)
  REX_VK_ENUM_LIMIT(framebufferColorSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(framebufferDepthSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(framebufferStencilSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(framebufferNoAttachmentsSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(sampledImageColorSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(sampledImageIntegerSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(sampledImageDepthSampleCounts, SampleCountFlags)
  REX_VK_ENUM_LIMIT(sampledImageStencilSampleCounts, SampleCountFlags)
  REX_VK_LIMIT(standardSampleLocations)
  REX_VK_LIMIT(optimalBufferCopyOffsetAlignment)
  REX_VK_LIMIT(optimalBufferCopyRowPitchAlignment)
  REX_VK_LIMIT(nonCoherentAtomSize)
  REX_VK_LIMIT(timestampPeriod)

  if (with_gpu_emulation) {
    REX_VK_FEATURE(robustBufferAccess)
    REX_VK_FEATURE(fullDrawIndexUint32)
    REX_VK_FEATURE(independentBlend)
    REX_VK_FEATURE(geometryShader)
    REX_VK_FEATURE(dualSrcBlend)
    REX_VK_FEATURE(tessellationShader)
    REX_VK_FEATURE(sampleRateShading)
    REX_VK_FEATURE(depthClamp)
    REX_VK_FEATURE(fillModeNonSolid)
    REX_VK_FEATURE(samplerAnisotropy)
    REX_VK_FEATURE(occlusionQueryPrecise)
    REX_VK_FEATURE(vertexPipelineStoresAndAtomics)
    REX_VK_FEATURE(fragmentStoresAndAtomics)
    REX_VK_FEATURE(shaderClipDistance)
    REX_VK_FEATURE(shaderCullDistance)
    REX_VK_FEATURE(sparseBinding)
    REX_VK_FEATURE(sparseResidencyBuffer)
    REX_VK_FEATURE(variableMultisampleRate)
  }

  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_1_2, samplerMirrorClampToEdge);
      REX_VK_FEATURE_2(features_1_2, uniformBufferStandardLayout);
      REX_VK_FEATURE_2(features_1_2, scalarBlockLayout);
      REX_VK_FEATURE_2(features_1_2, hostQueryReset);
    }
  } else {
    if (creation.ext_1_2_KHR_sampler_mirror_clamp_to_edge) {
      REX_VK_FEATURE_IMPLIED(samplerMirrorClampToEdge)
    }
    if (device->extensions_.ext_1_2_EXT_host_query_reset) {
      if (with_gpu_emulation) {
        REX_VK_FEATURE_2(features_1_2_ext_host_query_reset, hostQueryReset)
      }
    }
  }

  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_1_3, shaderDemoteToHelperInvocation);
      REX_VK_FEATURE_2(features_1_3, dynamicRendering);
    }
  } else {
    if (request.ChainsDynamicRenderingFeatures()) {
      if (with_gpu_emulation) {
        REX_VK_FEATURE_2(features_1_3_khr_dynamic_rendering, dynamicRendering);
      }
    }
    if (creation.ext_1_3_EXT_shader_demote_to_helper_invocation) {
      if (with_gpu_emulation) {
        REX_VK_FEATURE_2(features_1_3_ext_shader_demote_to_helper_invocation,
                         shaderDemoteToHelperInvocation);
      }
    }
  }

  if (creation.ext_KHR_portability_subset) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_khr_portability_subset, constantAlphaColorBlendFactors)
      REX_VK_FEATURE_2(features_khr_portability_subset, imageViewFormatReinterpretation)
      REX_VK_FEATURE_2(features_khr_portability_subset, imageViewFormatSwizzle)
      REX_VK_FEATURE_2(features_khr_portability_subset, pointPolygons)
      REX_VK_FEATURE_2(features_khr_portability_subset, separateStencilMaskRef)
      REX_VK_FEATURE_2(features_khr_portability_subset, shaderSampleRateInterpolationFunctions)
      REX_VK_FEATURE_2(features_khr_portability_subset, tessellationIsolines)
    }
  } else {
    REX_VK_FEATURE_IMPLIED(constantAlphaColorBlendFactors)
    REX_VK_FEATURE_IMPLIED(imageViewFormatReinterpretation)
    REX_VK_FEATURE_IMPLIED(imageViewFormatSwizzle)
    REX_VK_FEATURE_IMPLIED(pointPolygons)
    REX_VK_FEATURE_IMPLIED(separateStencilMaskRef)
    REX_VK_FEATURE_IMPLIED(shaderSampleRateInterpolationFunctions)
    REX_VK_FEATURE_IMPLIED(tessellationIsolines)
  }

  if (creation.ext_1_2_KHR_shader_float_controls) {
    REX_VK_PROPERTY_2(properties_1_2_khr_shader_float_controls,
                      shaderSignedZeroInfNanPreserveFloat32);
    REX_VK_PROPERTY_2(properties_1_2_khr_shader_float_controls, shaderDenormFlushToZeroFloat32);
    REX_VK_PROPERTY_2(properties_1_2_khr_shader_float_controls, shaderRoundingModeRTEFloat32);
  }

  if (creation.ext_EXT_fragment_shader_interlock) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_fragment_shader_interlock, fragmentShaderSampleInterlock)
      REX_VK_FEATURE_2(features_ext_fragment_shader_interlock, fragmentShaderPixelInterlock)
    }
  }

  if (creation.ext_EXT_non_seamless_cube_map) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_non_seamless_cube_map, nonSeamlessCubeMap)
    }
  }

  if (device->extensions_.ext_EXT_custom_border_color) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_custom_border_color, customBorderColors)
      REX_VK_FEATURE_2(features_ext_custom_border_color, customBorderColorWithoutFormat)
    }
    REX_VK_PROPERTY_2(properties_ext_custom_border_color, maxCustomBorderColorSamplers)
  }

  if (device->extensions_.ext_EXT_border_color_swizzle) {
    // Samplers are shared by views with different swizzles, so only the image view swizzle works.
    if (with_gpu_emulation && features_ext_border_color_swizzle.supported.borderColorSwizzle &&
        features_ext_border_color_swizzle.supported.borderColorSwizzleFromImage) {
      REX_VK_FEATURE_2(features_ext_border_color_swizzle, borderColorSwizzle)
      REX_VK_FEATURE_2(features_ext_border_color_swizzle, borderColorSwizzleFromImage)
    }
  }

  if (device->extensions_.ext_EXT_robustness2) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_robustness2, nullDescriptor)
    }
  }

  if (device->extensions_.ext_EXT_conditional_rendering) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_conditional_rendering, conditionalRendering)
    }
  }

  if (device->extensions_.ext_EXT_depth_bias_control) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_depth_bias_control, depthBiasControl)
      REX_VK_FEATURE_2(features_ext_depth_bias_control,
                       leastRepresentableValueForceUnormRepresentation)
      REX_VK_FEATURE_2(features_ext_depth_bias_control, depthBiasExact)
    }
  }

  if (device->extensions_.ext_EXT_sample_locations) {
    REX_VK_PROPERTY_2(properties_ext_sample_locations, sampleLocationSampleCounts)
    device->properties_.maxSampleLocationGridSize =
        properties_ext_sample_locations.maxSampleLocationGridSize;
    for (u32 i = 0; i < 2; ++i) {
      device->properties_.sampleLocationCoordinateRange[i] =
          properties_ext_sample_locations.sampleLocationCoordinateRange[i];
    }
    REXUI_DEBUG("* sampleLocationCoordinateRange: {}...{}",
                properties_ext_sample_locations.sampleLocationCoordinateRange[0],
                properties_ext_sample_locations.sampleLocationCoordinateRange[1]);
    REX_VK_PROPERTY_2(properties_ext_sample_locations, sampleLocationSubPixelBits)
    REX_VK_PROPERTY_2(properties_ext_sample_locations, variableSampleLocations)
  }

  if (device->extensions_.ext_KHR_fragment_shader_barycentric) {
    if (with_gpu_emulation && IsFragmentShaderBarycentricUsable(device->properties_.driverID)) {
      REX_VK_FEATURE_2(features_khr_fragment_shader_barycentric, fragmentShaderBarycentric)
    }
  }

  if (device->extensions_.ext_EXT_provoking_vertex) {
    if (with_gpu_emulation) {
      REX_VK_FEATURE_2(features_ext_provoking_vertex, provokingVertexLast)
      REX_VK_PROPERTY_2(properties_ext_provoking_vertex, provokingVertexModePerPipeline)
    }
  }

  if (device->extensions_.ext_EXT_device_fault) {
    // The driver records fault information only with deviceFault enabled at creation.
    REX_VK_FEATURE_2(features_ext_device_fault, deviceFault)
  }

  if (device->extensions_.ext_EXT_external_memory_host) {
    REX_VK_PROPERTY_2(properties_ext_external_memory_host, minImportedHostPointerAlignment)
  }

  if (device->extensions_.ext_1_3_EXT_subgroup_size_control) {
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
      REX_VK_FEATURE_2(features_1_3, subgroupSizeControl)
    } else {
      REX_VK_FEATURE_2(features_1_3_ext_subgroup_size_control, subgroupSizeControl)
    }
    REX_VK_PROPERTY_2(properties_1_3_ext_subgroup_size_control, minSubgroupSize)
    REX_VK_PROPERTY_2(properties_1_3_ext_subgroup_size_control, maxSubgroupSize)
    REX_VK_PROPERTY_2(properties_1_3_ext_subgroup_size_control, requiredSubgroupSizeStages)
  }

#undef REX_VK_LIMIT
#undef REX_VK_ENUM_LIMIT
#undef REX_VK_FEATURE
#undef REX_VK_PROPERTY_2
#undef REX_VK_ENUM_PROPERTY_2
#undef REX_VK_FEATURE_2

  const VkResult device_create_result =
      ifn.vkCreateDevice(physical_device, &device_create_info, nullptr, &device->device_);
  if (device_create_result != VK_SUCCESS) {
    REXUI_FAIL(nullptr,
               "Failed to create a Vulkan logical device from the physical device "
               "'{}': {}",
               std::string_view{properties.deviceName},
               vk::to_string(static_cast<vk::Result>(device_create_result)));
  }

  bool functions_loaded = true;

  Functions& dfn = device->functions_;

#define REX_VK_FUNCTION(name)                                   \
  functions_loaded &= (dfn.name = reinterpret_cast<PFN_##name>( \
                           ifn.vkGetDeviceProcAddr(device->device_, #name))) != nullptr;

#include "gpu/xenos/host/vulkan/functions/device_1_0.inc"

  // Promoted functions load by their core names when the device supports that core version.
#define REX_VK_FUNCTION_PROMOTED(extension_name, core_name)               \
  functions_loaded &= (dfn.core_name = reinterpret_cast<PFN_##core_name>( \
                           ifn.vkGetDeviceProcAddr(device->device_, #core_name))) != nullptr;
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_bind_memory2.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc"
  }
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
#include "gpu/xenos/host/vulkan/functions/device_1_2_ext_host_query_reset.inc"
  }
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_dynamic_rendering.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_maintenance4.inc"
  }
#undef REX_VK_FUNCTION_PROMOTED

  // Below that core version they load by their extension names.
#define REX_VK_FUNCTION_PROMOTED(extension_name, core_name)               \
  functions_loaded &= (dfn.core_name = reinterpret_cast<PFN_##core_name>( \
                           ifn.vkGetDeviceProcAddr(device->device_, #extension_name))) != nullptr;
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    if (device->extensions_.ext_1_1_KHR_get_memory_requirements2) {
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc"
    }
    if (device->extensions_.ext_1_1_KHR_bind_memory2) {
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_bind_memory2.inc"
    }
  }
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    if (device->extensions_.ext_1_2_EXT_host_query_reset) {
#include "gpu/xenos/host/vulkan/functions/device_1_2_ext_host_query_reset.inc"
    }
  }
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0)) {
    if (device->extensions_.ext_1_3_KHR_dynamic_rendering) {
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_dynamic_rendering.inc"
    }
    if (device->extensions_.ext_1_3_KHR_maintenance4) {
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_maintenance4.inc"
    }
  }
  if (device->extensions_.ext_KHR_swapchain) {
#include "gpu/xenos/host/vulkan/functions/device_khr_swapchain.inc"
  }
  if (device->extensions_.ext_EXT_conditional_rendering) {
#include "gpu/xenos/host/vulkan/functions/device_ext_conditional_rendering.inc"
  }
  if (device->extensions_.ext_EXT_depth_bias_control) {
#include "gpu/xenos/host/vulkan/functions/device_ext_depth_bias_control.inc"
  }
#undef REX_VK_FUNCTION_PROMOTED

#undef REX_VK_FUNCTION

  if (!functions_loaded) {
    REXUI_FAIL(nullptr, "Failed to get all Vulkan device function pointers for '{}'",
               std::string_view{properties.deviceName});
  }

  // Diagnostics only, so a missing function does not fail device creation.
  if (device->properties_.deviceFault) {
    dfn.vkGetDeviceFaultInfoEXT = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
        ifn.vkGetDeviceProcAddr(device->device_, "vkGetDeviceFaultInfoEXT"));
    if (!dfn.vkGetDeviceFaultInfoEXT) {
      REXUI_WARN("Failed to get vkGetDeviceFaultInfoEXT, device faults will not be reported");
      device->properties_.deviceFault = false;
    }
  }

  // Only the zero copy shared memory needs it, so a missing function disables the import.
  if (device->extensions_.ext_EXT_external_memory_host) {
    dfn.vkGetMemoryHostPointerPropertiesEXT =
        reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
            ifn.vkGetDeviceProcAddr(device->device_, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!dfn.vkGetMemoryHostPointerPropertiesEXT) {
      REXUI_WARN("Failed to get vkGetMemoryHostPointerPropertiesEXT, guest memory import is off");
      device->extensions_.ext_EXT_external_memory_host = false;
    }
  }

  for (size_t queue_family_index = 0; queue_family_index < device->queue_families_.size();
       ++queue_family_index) {
    QueueFamily& queue_family = device->queue_families_[queue_family_index];
    for (size_t queue_index = 0; queue_index < queue_family.queues.size(); ++queue_index) {
      VkQueue queue;
      dfn.vkGetDeviceQueue(device->device_, static_cast<u32>(queue_family_index),
                           static_cast<u32>(queue_index), &queue);
      queue_family.queues[queue_index] = std::make_unique<Queue>(queue);
    }
  }

  VkPhysicalDeviceMemoryProperties memory_properties;
  ifn.vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
  for (u32 memory_type_index = 0; memory_type_index < memory_properties.memoryTypeCount;
       ++memory_type_index) {
    const u32 memory_type_bit = static_cast<u32>(1) << memory_type_index;
    const VkMemoryPropertyFlags memory_type_flags =
        memory_properties.memoryTypes[memory_type_index].propertyFlags;
    if (memory_type_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
      device->memory_types_.device_local |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
      device->memory_types_.host_visible |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
      device->memory_types_.host_coherent |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
      device->memory_types_.host_cached |= memory_type_bit;
    }
  }

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  PublishDeviceRunInfo(device->properties_, unclamped_api_version,
                       creation.ext_1_2_KHR_driver_properties);
#endif
  return device;
}

VulkanDevice::~VulkanDevice() {
  if (device_) {
    vulkan_instance_->GetFunctions().vkDestroyDevice(device_, nullptr);
  }
}

void VulkanDevice::LogFaultInfo() const {
  if (!properties_.deviceFault || !functions_.vkGetDeviceFaultInfoEXT) {
    return;
  }
  // Several device loss observers may call this.
  if (fault_info_logged_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  for (const std::string& line :
       QueryDeviceFaultReport(device_, functions_.vkGetDeviceFaultInfoEXT)) {
    REXUI_ERROR("{}", line);
  }
}

VulkanDevice::VulkanDevice(Key, const VulkanInstance* const vulkan_instance,
                           const VkPhysicalDevice physical_device)
    : vulkan_instance_(vulkan_instance), physical_device_(physical_device) {
  REX_ASSERT(vulkan_instance != nullptr);
  REX_ASSERT(physical_device != nullptr);
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace rex
