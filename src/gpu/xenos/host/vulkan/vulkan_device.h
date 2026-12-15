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

#pragma once

#include <atomic>
#include <bit>
#include <memory>
#include <mutex>
#include <vector>

#include "gpu/xenos/host/vulkan/vulkan_instance.h"
#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include <rex/types.h>
#include <rex/utility.h>

namespace rex {
namespace gpu {
namespace vulkan {

class VulkanDevice : public rex::NonCopyable {
  struct Key {};

 public:
  explicit VulkanDevice(Key, const VulkanInstance* vulkan_instance,
                        VkPhysicalDevice physical_device);

  /**
   * Creates the device when the physical device meets the requirements.
   *
   * @param with_gpu_emulation True to require and enable the GPU emulation features.
   * @param with_swapchain True to require swapchain and presentation support.
   * @param settings The gpu.vulkan settings.
   * @param import_host_memory True to enable host memory import for the shared memory buffer.
   * @return The device, or null when unsupported or creation fails.
   */
  static std::unique_ptr<VulkanDevice> CreateIfSupported(const VulkanInstance* vulkan_instance,
                                                         VkPhysicalDevice physical_device,
                                                         bool with_gpu_emulation,
                                                         bool with_swapchain,
                                                         const VulkanSettings& settings,
                                                         bool import_host_memory = false);

  ~VulkanDevice();

  const VulkanInstance* GetVulkanInstance() const { return vulkan_instance_; }

  VkPhysicalDevice GetPhysicalDevice() const { return physical_device_; }

  /** Highest Vulkan version used, for VkApplicationInfo apiVersion. The patch is ignored. */
  static constexpr u32 kHighestUsedAPIVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);

  struct Properties {
    u32 apiVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    u32 driverVersion = 0;
    u32 vendorID = 0;
    u32 deviceID = 0;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = {};

    u32 maxImageDimension2D = 4096;
    u32 maxImageDimension3D = 256;
    u32 maxImageDimensionCube = 4096;
    u32 maxImageArrayLayers = 256;
    u32 maxStorageBufferRange = static_cast<u32>(1) << 27;
    u32 maxSamplerAllocationCount = 4000;
    u32 maxPerStageDescriptorSamplers = 16;
    u32 maxPerStageDescriptorStorageBuffers = 4;
    u32 maxPerStageDescriptorSampledImages = 16;
    u32 maxPerStageResources = 128;
    u32 maxVertexOutputComponents = 64;
    u32 maxTessellationEvaluationOutputComponents = 64;
    u32 maxGeometryInputComponents = 64;
    u32 maxGeometryOutputComponents = 64;
    u32 maxFragmentInputComponents = 64;
    u32 maxFragmentCombinedOutputResources = 4;
    u32 maxFragmentDualSrcAttachments = 0;
    f32 maxSamplerAnisotropy = 1.0f;
    u32 maxViewportDimensions[2] = {4096, 4096};
    VkDeviceSize minUniformBufferOffsetAlignment = 256;
    VkDeviceSize minStorageBufferOffsetAlignment = 256;
    u32 maxFramebufferWidth = 4096;
    u32 maxFramebufferHeight = 4096;
    VkSampleCountFlags framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags framebufferStencilSampleCounts =
        VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags framebufferNoAttachmentsSampleCounts =
        VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags sampledImageColorSampleCounts =
        VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    VkSampleCountFlags sampledImageDepthSampleCounts =
        VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    VkSampleCountFlags sampledImageStencilSampleCounts =
        VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    bool standardSampleLocations = false;
    VkDeviceSize optimalBufferCopyOffsetAlignment = 1;
    VkDeviceSize optimalBufferCopyRowPitchAlignment = 1;
    VkDeviceSize nonCoherentAtomSize = 256;
    f32 timestampPeriod = 0.0f;

    bool robustBufferAccess = false;
    bool fullDrawIndexUint32 = false;
    bool independentBlend = false;
    bool geometryShader = false;
    bool dualSrcBlend = false;
    bool tessellationShader = false;
    bool sampleRateShading = false;
    bool depthClamp = false;
    bool fillModeNonSolid = false;
    bool samplerAnisotropy = false;
    bool occlusionQueryPrecise = false;
    bool vertexPipelineStoresAndAtomics = false;
    bool fragmentStoresAndAtomics = false;
    bool shaderClipDistance = false;
    bool shaderCullDistance = false;
    bool sparseBinding = false;
    bool sparseResidencyBuffer = false;
    bool variableMultisampleRate = false;

    /** Whether RT0 can blend with the SRC1 factors of a second fragment shader output. */
    bool SupportsDualSourceBlend() const {
      return dualSrcBlend && maxFragmentDualSrcAttachments >= 1;
    }

    // Vulkan 1.1 subgroup properties

    VkShaderStageFlags subgroupSupportedStages = 0;
    VkSubgroupFeatureFlags subgroupSupportedOperations = 0;

    // VK_KHR_sampler_mirror_clamp_to_edge (#15, promoted to 1.2)

    bool samplerMirrorClampToEdge = false;

    // VK_KHR_uniform_buffer_standard_layout (#253, promoted to 1.2)

    bool uniformBufferStandardLayout = false;

    // VK_EXT_scalar_block_layout (#222, promoted to 1.2)

    bool scalarBlockLayout = false;

    // VK_EXT_host_query_reset (#262, promoted to 1.2)

    bool hostQueryReset = false;

    // VK_KHR_portability_subset (#164)

    bool constantAlphaColorBlendFactors = false;
    bool imageViewFormatReinterpretation = false;
    bool imageViewFormatSwizzle = false;
    bool pointPolygons = false;
    bool separateStencilMaskRef = false;
    bool shaderSampleRateInterpolationFunctions = false;
    bool tessellationIsolines = false;

    // VK_KHR_driver_properties (#197, promoted to 1.2)

    VkDriverId driverID = static_cast<VkDriverId>(0);
    char driverName[VK_MAX_DRIVER_NAME_SIZE] = {};
    char driverInfo[VK_MAX_DRIVER_INFO_SIZE] = {};

    // VK_KHR_shader_float_controls (#198, promoted to 1.2)

    bool shaderSignedZeroInfNanPreserveFloat32 = false;
    bool shaderDenormFlushToZeroFloat32 = false;
    bool shaderRoundingModeRTEFloat32 = false;

    // VK_EXT_fragment_shader_interlock (#252)

    bool fragmentShaderSampleInterlock = false;
    bool fragmentShaderPixelInterlock = false;

    // VK_EXT_shader_demote_to_helper_invocation (#277, promoted to 1.3)

    bool shaderDemoteToHelperInvocation = false;

    // VK_KHR_dynamic_rendering (#55, promoted to 1.3)

    bool dynamicRendering = false;

    // VK_EXT_non_seamless_cube_map (#423)

    bool nonSeamlessCubeMap = false;

    // VK_EXT_custom_border_color

    bool customBorderColors = false;
    bool customBorderColorWithoutFormat = false;
    u32 maxCustomBorderColorSamplers = 0;

    // VK_EXT_border_color_swizzle, only enabled when the swizzle is taken from the image view

    bool borderColorSwizzle = false;
    bool borderColorSwizzleFromImage = false;

    // VK_EXT_robustness2

    bool nullDescriptor = false;

    // VK_EXT_conditional_rendering (#82)

    bool conditionalRendering = false;
    // VK_EXT_depth_bias_control (#284)

    bool depthBiasControl = false;
    bool leastRepresentableValueForceUnormRepresentation = false;
    bool depthBiasExact = false;

    /** Whether vkCmdSetDepthBias2EXT can apply an exact bias in constant UNORM-like units. */
    bool SupportsExactForceUnormDepthBias() const {
      return depthBiasControl && leastRepresentableValueForceUnormRepresentation && depthBiasExact;
    }

    // VK_EXT_sample_locations (#144)

    VkSampleCountFlags sampleLocationSampleCounts = 0;
    VkExtent2D maxSampleLocationGridSize = {};
    f32 sampleLocationCoordinateRange[2] = {};
    u32 sampleLocationSubPixelBits = 0;
    bool variableSampleLocations = false;

    // VK_KHR_fragment_shader_barycentric (#323)

    bool fragmentShaderBarycentric = false;

    // VK_EXT_provoking_vertex (#255)

    bool provokingVertexLast = false;
    bool provokingVertexModePerPipeline = false;

    /** Whether pipelines in one render pass may mix the first and the last provoking vertex. */
    bool SupportsProvokingVertexLastPerPipeline() const {
      return provokingVertexLast && provokingVertexModePerPipeline;
    }

    // VK_EXT_device_fault (#342)

    bool deviceFault = false;

    // VK_EXT_external_memory_host (#179)

    /** Alignment of an imported host pointer and size, 0 without the extension. */
    VkDeviceSize minImportedHostPointerAlignment = 0;

    // VK_EXT_subgroup_size_control (#226, promoted to 1.3)

    bool subgroupSizeControl = false;
    u32 minSubgroupSize = 0;
    u32 maxSubgroupSize = 0;
    VkShaderStageFlags requiredSubgroupSizeStages = 0;
  };

  /**
   * Returns the properties of the core API, enabled extensions and enabled features.
   *
   * Some functionality is enabled by the with_swapchain and with_gpu_emulation options.
   */
  const Properties& GetProperties() const { return properties_; }

  /**
   * Enabled extensions not covered by the device properties and optional feature flags in
   * Properties, mostly those adding API functionality rather than GPU features.
   *
   * Members with the ext_major_minor_ prefix are true when the extension or the Vulkan version that
   * promoted it is supported.
   */
  struct Extensions {
    bool ext_KHR_swapchain = false;
    bool ext_1_1_KHR_dedicated_allocation = false;
    bool ext_EXT_shader_stencil_export = false;
    bool ext_1_1_KHR_get_memory_requirements2 = false;
    bool ext_1_2_KHR_image_format_list = false;
    // Optional features need their own flags.
    bool ext_1_1_KHR_sampler_ycbcr_conversion = false;
    bool ext_1_1_KHR_bind_memory2 = false;
    bool ext_1_2_KHR_spirv_1_4 = false;
    bool ext_EXT_memory_budget = false;
    bool ext_EXT_custom_border_color = false;
    bool ext_EXT_border_color_swizzle = false;
    bool ext_EXT_robustness2 = false;
    bool ext_1_3_KHR_maintenance4 = false;
    bool ext_1_3_KHR_dynamic_rendering = false;
    bool ext_1_2_EXT_host_query_reset = false;
    bool ext_EXT_conditional_rendering = false;
    // Optional features need their own flags.
    bool ext_EXT_depth_bias_control = false;
    // Usable sample counts are in Properties::sampleLocationSampleCounts.
    bool ext_EXT_sample_locations = false;
    // Optional features need their own flags.
    bool ext_KHR_fragment_shader_barycentric = false;
    // Optional features need their own flags.
    bool ext_EXT_provoking_vertex = false;
    // Requested only with gpu.vulkan.device_fault, usable when Properties::deviceFault is set.
    bool ext_EXT_device_fault = false;
    // Usable when Functions::vkGetMemoryHostPointerPropertiesEXT is loaded.
    bool ext_EXT_external_memory_host = false;
    // Requested only with gpu.vulkan.compute_subgroup_size_64, usable when
    // Properties::subgroupSizeControl is set.
    bool ext_1_3_EXT_subgroup_size_control = false;
  };

  const Extensions& GetExtensions() const { return extensions_; }

  VkDevice GetDevice() const { return device_; }

  struct Functions {
#define REX_VK_FUNCTION(name) PFN_##name name = nullptr;
/**
 * Declares a member function pointer named after the core function of a promoted extension.
 *
 * @param extension_name Name of the extension function that the core function was promoted from.
 * @param core_name Name of the core function, used as the member name.
 *
 * @code
 * REX_VK_FUNCTION_PROMOTED(vkBindBufferMemory2KHR, vkBindBufferMemory2)
 * @endcode
 */
#define REX_VK_FUNCTION_PROMOTED(extension_name, core_name) PFN_##core_name core_name = nullptr;
#include "gpu/xenos/host/vulkan/functions/device_1_0.inc"
#include "gpu/xenos/host/vulkan/functions/device_khr_swapchain.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_bind_memory2.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_maintenance4.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_dynamic_rendering.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_2_ext_host_query_reset.inc"
#include "gpu/xenos/host/vulkan/functions/device_ext_conditional_rendering.inc"
#include "gpu/xenos/host/vulkan/functions/device_ext_depth_bias_control.inc"
#include "gpu/xenos/host/vulkan/functions/device_ext_device_fault.inc"
#include "gpu/xenos/host/vulkan/functions/device_ext_external_memory_host.inc"
#undef REX_VK_FUNCTION_PROMOTED
#undef REX_VK_FUNCTION
  };

  const Functions& GetFunctions() const { return functions_; }

  template <typename Object>
  void SetObjectName(const VkObjectType object_type, const Object object_handle,
                     const char* const object_name) const {
    if (!GetVulkanInstance()->GetExtensions().ext_EXT_debug_utils) {
      return;
    }
    VkDebugUtilsObjectNameInfoEXT object_name_info;
    object_name_info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    object_name_info.pNext = nullptr;
    object_name_info.objectType = object_type;
    object_name_info.objectHandle = std::bit_cast<u64>(object_handle);
    object_name_info.pObjectName = object_name;
    GetVulkanInstance()->GetFunctions().vkSetDebugUtilsObjectNameEXT(GetDevice(),
                                                                     &object_name_info);
  }

  struct Queue {
    // Host access to queues must be externally synchronized in Vulkan.
    std::recursive_mutex mutex;
    VkQueue queue = nullptr;

    explicit Queue(const VkQueue queue) : queue(queue) {}

    class Acquisition {
     public:
      explicit Acquisition(Queue& queue) : lock_(queue.mutex), queue_(queue.queue) {}

      VkQueue GetQueue() const { return queue_; }

     private:
      std::unique_lock<std::recursive_mutex> lock_;
      VkQueue queue_;
    };

    Acquisition Acquire() { return Acquisition(*this); }
  };

  struct QueueFamily {
    VkQueueFlags queue_flags = 0;
    bool may_support_presentation = false;
    /** Bits of timestamps written on the queues, 0 when they have no timestamps. */
    u32 timestamp_valid_bits = 0;
    std::vector<std::unique_ptr<Queue>> queues;
  };

  const std::vector<QueueFamily>& GetQueueFamilies() const { return queue_families_; }
  u32 GetQueueFamilyGraphicsCompute() const { return queue_family_graphics_compute_; }
  /**
   * Returns the sparse binding queue family, UINT32_MAX if not supported or not enabled.
   *
   * May equal GetQueueFamilyGraphicsCompute().
   */
  u32 GetQueueFamilySparseBinding() const { return queue_family_sparse_binding_; }
  /**
   * Returns the queue family for resolve readback copies with gpu.vulkan.readback_transfer_queue,
   * UINT32_MAX when off or no family other than GetQueueFamilyGraphicsCompute() can transfer.
   */
  u32 GetQueueFamilyReadbackTransfer() const { return queue_family_readback_transfer_; }

  Queue::Acquisition AcquireQueue(const u32 queue_family_index, const u32 queue_index) const {
    return GetQueueFamilies()[queue_family_index].queues[queue_index]->Acquire();
  }

  struct MemoryTypes {
    u32 device_local = 0b0;
    u32 host_visible = 0b0;
    u32 host_coherent = 0b0;
    u32 host_cached = 0b0;
  };

  const MemoryTypes& GetMemoryTypes() const { return memory_types_; }

  /**
   * Logs the driver's fault report with VK_EXT_device_fault once the device is lost, only the first
   * time and only with Properties::deviceFault. Call after a function returns VK_ERROR_DEVICE_LOST.
   */
  void LogFaultInfo() const;

  /** Reports whether vulkan.require_geometry_shader was set at creation. */
  bool IsGeometryShaderRequired() const { return requires_geometry_shader_; }
  /** Reports whether vulkan.require_fill_mode_non_solid was set at creation. */
  bool IsFillModeNonSolidRequired() const { return requires_fill_mode_non_solid_; }

 private:
  bool requires_geometry_shader_ = false;
  bool requires_fill_mode_non_solid_ = false;

  const VulkanInstance* vulkan_instance_ = nullptr;
  VkPhysicalDevice physical_device_ = nullptr;

  Properties properties_;
  Extensions extensions_;

  VkDevice device_ = nullptr;

  Functions functions_;

  std::vector<QueueFamily> queue_families_;
  u32 queue_family_graphics_compute_ = UINT32_MAX;
  u32 queue_family_sparse_binding_ = UINT32_MAX;
  u32 queue_family_readback_transfer_ = UINT32_MAX;

  MemoryTypes memory_types_;

  mutable std::atomic<bool> fault_info_logged_{false};
};

}  // namespace vulkan
}  // namespace gpu
}  // namespace rex
