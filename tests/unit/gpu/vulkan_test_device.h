/**
 * @file        tests/unit/gpu/vulkan_test_device.h
 * @brief       The Vulkan device, skip rules and resources that the shader tests share.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <functional>
#include <iterator>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform/dynlib.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/host/library_name.h"

namespace rex::test {

/**
 * Lists the Vulkan functions of the instance that the test device calls.
 *
 * @param X A macro that takes the name of a function.
 *
 * @code
 * REX_TEST_VULKAN_INSTANCE_FUNCTIONS(LOAD)
 * @endcode
 */
#define REX_TEST_VULKAN_INSTANCE_FUNCTIONS(X) \
  X(vkCreateDebugUtilsMessengerEXT)           \
  X(vkDestroyDebugUtilsMessengerEXT)          \
  X(vkDestroyInstance)                        \
  X(vkEnumeratePhysicalDevices)               \
  X(vkEnumerateDeviceExtensionProperties)     \
  X(vkGetPhysicalDeviceFeatures2)             \
  X(vkGetPhysicalDeviceFormatProperties)      \
  X(vkGetPhysicalDeviceMemoryProperties)      \
  X(vkGetPhysicalDeviceProperties2)           \
  X(vkGetPhysicalDeviceQueueFamilyProperties) \
  X(vkCreateDevice)                           \
  X(vkGetDeviceProcAddr)

/**
 * Lists the Vulkan functions of the device that the test device calls.
 *
 * @param X A macro that takes the name of a function.
 *
 * @code
 * REX_TEST_VULKAN_DEVICE_FUNCTIONS(LOAD)
 * @endcode
 */
#define REX_TEST_VULKAN_DEVICE_FUNCTIONS(X) \
  X(vkAllocateCommandBuffers)               \
  X(vkAllocateDescriptorSets)               \
  X(vkAllocateMemory)                       \
  X(vkBeginCommandBuffer)                   \
  X(vkBindBufferMemory)                     \
  X(vkBindImageMemory)                      \
  X(vkCmdBeginRendering)                    \
  X(vkCmdBeginTransformFeedbackEXT)         \
  X(vkCmdBindDescriptorSets)                \
  X(vkCmdBindPipeline)                      \
  X(vkCmdBindTransformFeedbackBuffersEXT)   \
  X(vkCmdBindVertexBuffers)                 \
  X(vkCmdCopyBufferToImage)                 \
  X(vkCmdCopyImageToBuffer)                 \
  X(vkCmdDispatch)                          \
  X(vkCmdDraw)                              \
  X(vkCmdEndRendering)                      \
  X(vkCmdEndTransformFeedbackEXT)           \
  X(vkCmdPipelineBarrier)                   \
  X(vkCmdPushConstants)                     \
  X(vkCmdSetScissor)                        \
  X(vkCreateBuffer)                         \
  X(vkCreateCommandPool)                    \
  X(vkCreateComputePipelines)               \
  X(vkCreateDescriptorPool)                 \
  X(vkCreateDescriptorSetLayout)            \
  X(vkCreateFence)                          \
  X(vkCreateGraphicsPipelines)              \
  X(vkCreateImage)                          \
  X(vkCreateImageView)                      \
  X(vkCreatePipelineLayout)                 \
  X(vkCreateSampler)                        \
  X(vkCreateShaderModule)                   \
  X(vkDestroyBuffer)                        \
  X(vkDestroyCommandPool)                   \
  X(vkDestroyDescriptorPool)                \
  X(vkDestroyDescriptorSetLayout)           \
  X(vkDestroyDevice)                        \
  X(vkDestroyFence)                         \
  X(vkDestroyImage)                         \
  X(vkDestroyImageView)                     \
  X(vkDestroyPipeline)                      \
  X(vkDestroyPipelineLayout)                \
  X(vkDestroySampler)                       \
  X(vkDestroyShaderModule)                  \
  X(vkEndCommandBuffer)                     \
  X(vkFreeMemory)                           \
  X(vkGetBufferDeviceAddress)               \
  X(vkGetBufferMemoryRequirements)          \
  X(vkGetDeviceQueue)                       \
  X(vkGetImageMemoryRequirements)           \
  X(vkMapMemory)                            \
  X(vkQueueSubmit)                          \
  X(vkUpdateDescriptorSets)                 \
  X(vkWaitForFences)

/**
 * A Vulkan device for shader tests. It prefers a software device. A machine without a Vulkan
 * device, or with one that lacks a feature the shaders or the captures need, skips the test. An
 * error of the validation layer fails the test when the layer is present.
 */
class VulkanTestDevice {
 public:
  VulkanTestDevice(const VulkanTestDevice&) = delete;
  VulkanTestDevice& operator=(const VulkanTestDevice&) = delete;

  /**
   * @return The name, the versions, the float properties, the filter precision and the validation
   *     state in one line.
   */
  const std::string& GetDescription() const { return description_; }

  /** @return The fraction bits of a texel coordinate that the device reports. */
  rex::u32 GetSubtexelPrecisionBits() const { return subtexel_precision_bits_; }

  /** @return The fraction bits of a LOD that the device reports. */
  rex::u32 GetMipPrecisionBits() const { return mip_precision_bits_; }

  /** @return The most components that a geometry shader of the device reads. */
  rex::u32 GetMaxGeometryInputComponents() const { return max_geometry_input_components_; }

 protected:
  static constexpr VkFormat kTargetFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
  static constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

  struct Functions {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define REX_TEST_VULKAN_FUNCTION(name) PFN_##name name = nullptr;
    REX_TEST_VULKAN_INSTANCE_FUNCTIONS(REX_TEST_VULKAN_FUNCTION)
    REX_TEST_VULKAN_DEVICE_FUNCTIONS(REX_TEST_VULKAN_FUNCTION)
#undef REX_TEST_VULKAN_FUNCTION
  };

  /** The errors of the validation layer, which can come from any thread. */
  struct ValidationErrors {
    std::mutex mutex;
    std::vector<std::string> messages;
  };

  /** Destroys what it holds in reverse order of the additions. */
  class Cleanup {
   public:
    Cleanup() = default;
    ~Cleanup() {
      while (!steps_.empty()) {
        steps_.back()();
        steps_.pop_back();
      }
    }

    Cleanup(const Cleanup&) = delete;
    Cleanup& operator=(const Cleanup&) = delete;

    void Add(std::function<void()> step) { steps_.push_back(std::move(step)); }

   private:
    std::vector<std::function<void()>> steps_;
  };

  /** A buffer in memory that the host writes and reads. */
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    rex::u8* mapped = nullptr;
    VkDeviceAddress address = 0;
  };

  /** What one run keeps alive until its command buffer has run. */
  struct Bound {
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandBuffer list = VK_NULL_HANDLE;
    Cleanup cleanup;
  };

  VulkanTestDevice() {
    CreateInstance();
    SelectPhysicalDevice();
    CreateDevice();
    CheckValidation();
  }

  static VKAPI_ATTR VkBool32 VKAPI_CALL
  OnValidationMessage(VkDebugUtilsMessageSeverityFlagBitsEXT /*severity*/,
                      VkDebugUtilsMessageTypeFlagsEXT /*types*/,
                      const VkDebugUtilsMessengerCallbackDataEXT* data, void* user_data) {
    ValidationErrors& errors = *static_cast<ValidationErrors*>(user_data);
    const std::scoped_lock lock(errors.mutex);
    errors.messages.emplace_back(data->pMessage);
    return VK_FALSE;
  }

  void Check(VkResult result, std::string_view what) {
    if (result != VK_SUCCESS) {
      CheckValidation();
      FAIL(what << " returned " << static_cast<int>(result));
    }
  }

  /** Fails the test with the errors the validation layer reported. */
  void CheckValidation() {
    std::string text;
    {
      const std::scoped_lock lock(errors_.mutex);
      for (const std::string& message : errors_.messages) {
        text += message + "\n";
      }
      errors_.messages.clear();
    }
    if (!text.empty()) {
      FAIL("the Vulkan validation layer reported errors\n" << text);
    }
  }

  void CreateInstance() {
    if (!loader_.Load(rex::gpu::kVulkanLoader)) {
      SKIP("no Vulkan loader, " << loader_.GetLastError());
    }
    vk_.vkGetInstanceProcAddr =
        loader_.GetSymbol<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
    REQUIRE(vk_.vkGetInstanceProcAddr);
    const auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(
        vk_.vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    const auto enumerate_layers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        vk_.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceLayerProperties"));
    const auto enumerate_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vk_.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    REQUIRE(create_instance);
    REQUIRE(enumerate_layers);
    rex::u32 version = VK_API_VERSION_1_0;
    if (enumerate_version) {
      enumerate_version(&version);
    }
    if (version < VK_API_VERSION_1_3) {
      SKIP("the Vulkan loader is older than version 1.3");
    }
    rex::u32 layer_count = 0;
    enumerate_layers(&layer_count, nullptr);
    std::vector<VkLayerProperties> layers(layer_count);
    enumerate_layers(&layer_count, layers.data());
    has_validation_ = std::ranges::any_of(layers, [](const VkLayerProperties& layer) {
      return std::string_view(layer.layerName) == kValidationLayer;
    });

    VkDebugUtilsMessengerCreateInfoEXT messenger = {};
    messenger.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    messenger.pfnUserCallback = OnValidationMessage;
    messenger.pUserData = &errors_;
    VkApplicationInfo application = {};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.apiVersion = std::min(version, rex::u32{VK_API_VERSION_1_4});
    VkInstanceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &application;
    constexpr const char* kDebugExtension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    if (has_validation_) {
      info.pNext = &messenger;
      info.enabledLayerCount = 1;
      info.ppEnabledLayerNames = &kValidationLayer;
      info.enabledExtensionCount = 1;
      info.ppEnabledExtensionNames = &kDebugExtension;
    }
    const VkResult created = create_instance(&info, nullptr, &instance_);
    if (created != VK_SUCCESS) {
      SKIP("no Vulkan driver, vkCreateInstance returned " << static_cast<int>(created));
    }
#define REX_TEST_VULKAN_LOAD(name) \
  vk_.name = reinterpret_cast<PFN_##name>(vk_.vkGetInstanceProcAddr(instance_, #name));
    REX_TEST_VULKAN_INSTANCE_FUNCTIONS(REX_TEST_VULKAN_LOAD)
#undef REX_TEST_VULKAN_LOAD
    cleanup_.Add([this] { vk_.vkDestroyInstance(instance_, nullptr); });
    if (has_validation_) {
      VkDebugUtilsMessengerEXT handle = VK_NULL_HANDLE;
      Check(vk_.vkCreateDebugUtilsMessengerEXT(instance_, &messenger, nullptr, &handle),
            "vkCreateDebugUtilsMessengerEXT");
      cleanup_.Add(
          [this, handle] { vk_.vkDestroyDebugUtilsMessengerEXT(instance_, handle, nullptr); });
    }
  }

  void SelectPhysicalDevice() {
    rex::u32 count = 0;
    vk_.vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vk_.vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    if (devices.empty()) {
      SKIP("no Vulkan device");
    }
    physical_device_ = devices[0];
    for (const VkPhysicalDevice device : devices) {
      VkPhysicalDeviceProperties2 properties = {};
      properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
      vk_.vkGetPhysicalDeviceProperties2(device, &properties);
      if (properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
        physical_device_ = device;
        break;
      }
    }
    vk_.vkGetPhysicalDeviceMemoryProperties(physical_device_, &memory_properties_);
  }

  void CreateDevice() {
    rex::u32 count = 0;
    vk_.vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vk_.vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count, available.data());
    const auto has_extension = [&available](std::string_view name) {
      return std::ranges::any_of(available, [name](const VkExtensionProperties& extension) {
        return std::string_view(extension.extensionName) == name;
      });
    };

    VkPhysicalDeviceDriverProperties driver;
    driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceFloatControlsProperties floats = {};
    floats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES;
    VkPhysicalDeviceProperties2 properties = {};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &driver;
    driver.pNext = &floats;
    const bool has_feedback = has_extension(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
    feedback_properties_.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
    if (has_feedback) {
      floats.pNext = &feedback_properties_;
    }
    vk_.vkGetPhysicalDeviceProperties2(physical_device_, &properties);
    float_controls_ = floats;
    float_controls_.pNext = nullptr;
    const auto format_version = [](rex::u32 version) {
      return std::format("{}.{}.{}", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
                         VK_API_VERSION_PATCH(version));
    };
    subtexel_precision_bits_ = properties.properties.limits.subTexelPrecisionBits;
    mip_precision_bits_ = properties.properties.limits.mipmapPrecisionBits;
    max_geometry_input_components_ = properties.properties.limits.maxGeometryInputComponents;
    max_anisotropy_ = properties.properties.limits.maxSamplerAnisotropy;
    description_ = std::format(
        "{} with Vulkan {}, driver {} {}, validation layer {}, float32 denormals preserved {} and "
        "flushed {}, signed zero, infinity and NaN preserved {}, subtexel precision bits {} and "
        "mip precision bits {}",
        properties.properties.deviceName, format_version(properties.properties.apiVersion),
        driver.driverName, driver.driverInfo, has_validation_ ? "present" : "missing",
        floats.shaderDenormPreserveFloat32 != 0, floats.shaderDenormFlushToZeroFloat32 != 0,
        floats.shaderSignedZeroInfNanPreserveFloat32 != 0, subtexel_precision_bits_,
        mip_precision_bits_);
    if (properties.properties.apiVersion < VK_API_VERSION_1_3) {
      SKIP(description_ << " is older than version 1.3");
    }

    VkPhysicalDeviceVulkan12Features features_12 = {};
    features_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan13Features features_13 = {};
    features_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceMaintenance5FeaturesKHR maintenance_5 = {};
    maintenance_5.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR;
    VkPhysicalDeviceTransformFeedbackFeaturesEXT feedback = {};
    feedback.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 features = {};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &features_12;
    features_12.pNext = &features_13;
    std::vector<const char*> extensions;
    void** next = &features_13.pNext;
    if (has_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
      extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
      *next = &maintenance_5;
      next = &maintenance_5.pNext;
    }
    if (has_feedback) {
      extensions.push_back(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
      *next = &feedback;
      next = &feedback.pNext;
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border = {};
    border.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
    const bool has_border_extension = has_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (has_border_extension) {
      extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
      *next = &border;
    }
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT border_swizzle = {};
    border_swizzle.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT;
    const bool has_border_swizzle_extension =
        has_border_extension && has_extension(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME);
    if (has_border_swizzle_extension) {
      extensions.push_back(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME);
      border.pNext = &border_swizzle;
    }
    vk_.vkGetPhysicalDeviceFeatures2(physical_device_, &features);
    has_anisotropy_ = features.features.samplerAnisotropy;
    has_mirror_clamp_ = features_12.samplerMirrorClampToEdge;
    has_custom_border_ = border.customBorderColors;
    has_formatless_border_ = border.customBorderColorWithoutFormat;
    has_border_swizzle_ = border_swizzle.borderColorSwizzle;

    // The first six are for the shaders, the others for the captures of the tests.
    const std::pair<const char*, VkBool32> required[] = {
        {"shaderInt64", features.features.shaderInt64},
        {"shaderSampledImageArrayDynamicIndexing",
         features.features.shaderSampledImageArrayDynamicIndexing},
        {"shaderSampledImageArrayNonUniformIndexing",
         features_12.shaderSampledImageArrayNonUniformIndexing},
        {"runtimeDescriptorArray", features_12.runtimeDescriptorArray},
        {"descriptorBindingPartiallyBound", features_12.descriptorBindingPartiallyBound},
        {"bufferDeviceAddress", features_12.bufferDeviceAddress},
        {"dynamicRendering", features_13.dynamicRendering},
        {"maintenance5", maintenance_5.maintenance5},
        {"transformFeedback", feedback.transformFeedback},
    };
    std::string missing;
    for (const auto& [name, is_supported] : required) {
      if (!is_supported) {
        missing += std::format(" {}", name);
      }
    }
    if (!missing.empty()) {
      SKIP(description_ << " lacks" << missing);
    }

    rex::u32 family_count = 0;
    vk_.vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vk_.vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &family_count, families.data());
    const auto family = std::ranges::find_if(families, [](const VkQueueFamilyProperties& entry) {
      return (entry.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    });
    REQUIRE(family != families.end());
    queue_family_ = static_cast<rex::u32>(family - families.begin());

    VkPhysicalDeviceVulkan12Features enabled_12 = {};
    enabled_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    enabled_12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    enabled_12.runtimeDescriptorArray = VK_TRUE;
    enabled_12.descriptorBindingPartiallyBound = VK_TRUE;
    enabled_12.bufferDeviceAddress = VK_TRUE;
    enabled_12.samplerMirrorClampToEdge = features_12.samplerMirrorClampToEdge;
    VkPhysicalDeviceVulkan13Features enabled_13 = {};
    enabled_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    enabled_13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 enabled = {};
    enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    enabled.features.shaderInt64 = VK_TRUE;
    enabled.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
    enabled.features.samplerAnisotropy = features.features.samplerAnisotropy;
    enabled.features.textureCompressionBC = features.features.textureCompressionBC;
    border.pNext = has_border_swizzle_extension ? &border_swizzle : nullptr;
    maintenance_5.pNext = has_border_extension ? &border : nullptr;
    feedback.pNext = &maintenance_5;
    feedback.geometryStreams = VK_FALSE;
    enabled_13.pNext = &feedback;
    enabled_12.pNext = &enabled_13;
    enabled.pNext = &enabled_12;
    constexpr rex::f32 kPriority = 1.0f;
    VkDeviceQueueCreateInfo queue = {};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = queue_family_;
    queue.queueCount = 1;
    queue.pQueuePriorities = &kPriority;
    VkDeviceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &enabled;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = static_cast<rex::u32>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    Check(vk_.vkCreateDevice(physical_device_, &info, nullptr, &device_), "vkCreateDevice");
#define REX_TEST_VULKAN_LOAD(name)                                                  \
  vk_.name = reinterpret_cast<PFN_##name>(vk_.vkGetDeviceProcAddr(device_, #name)); \
  REQUIRE(vk_.name);
    REX_TEST_VULKAN_DEVICE_FUNCTIONS(REX_TEST_VULKAN_LOAD)
#undef REX_TEST_VULKAN_LOAD
    cleanup_.Add([this] { vk_.vkDestroyDevice(device_, nullptr); });
    vk_.vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
  }

  VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags,
                          bool has_address, Bound& bound) {
    VkMemoryAllocateFlagsInfo address_info = {};
    address_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    address_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    info.pNext = has_address ? &address_info : nullptr;
    info.allocationSize = requirements.size;
    info.memoryTypeIndex = memory_properties_.memoryTypeCount;
    for (rex::u32 i = 0; i < memory_properties_.memoryTypeCount; ++i) {
      if ((requirements.memoryTypeBits & (rex::u32{1} << i)) &&
          (memory_properties_.memoryTypes[i].propertyFlags & flags) == flags) {
        info.memoryTypeIndex = i;
        break;
      }
    }
    REQUIRE(info.memoryTypeIndex < memory_properties_.memoryTypeCount);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    Check(vk_.vkAllocateMemory(device_, &info, nullptr, &memory), "vkAllocateMemory");
    bound.cleanup.Add([this, memory] { vk_.vkFreeMemory(device_, memory, nullptr); });
    return memory;
  }

  /** Creates a buffer filled with zeros. */
  Buffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Bound& bound) {
    VkBufferCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = usage;
    Buffer result;
    Check(vk_.vkCreateBuffer(device_, &info, nullptr, &result.buffer), "vkCreateBuffer");
    bound.cleanup.Add(
        [this, buffer = result.buffer] { vk_.vkDestroyBuffer(device_, buffer, nullptr); });
    VkMemoryRequirements requirements = {};
    vk_.vkGetBufferMemoryRequirements(device_, result.buffer, &requirements);
    const bool has_address = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0;
    const VkDeviceMemory memory = Allocate(
        requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        has_address, bound);
    Check(vk_.vkBindBufferMemory(device_, result.buffer, memory, 0), "vkBindBufferMemory");
    void* mapped = nullptr;
    Check(vk_.vkMapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
    result.mapped = static_cast<rex::u8*>(mapped);
    std::memset(mapped, 0, size);
    if (has_address) {
      VkBufferDeviceAddressInfo address = {};
      address.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
      address.buffer = result.buffer;
      result.address = vk_.vkGetBufferDeviceAddress(device_, &address);
      REQUIRE(result.address % 16 == 0);
    }
    return result;
  }

  VkImage CreateImage(VkImageType type, VkFormat format, VkExtent3D extent, rex::u32 mip_count,
                      rex::u32 layer_count, VkImageUsageFlags usage, Bound& bound,
                      VkImageCreateFlags flags = 0) {
    VkImageCreateInfo info;
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.pNext = nullptr;
    info.flags = flags;
    info.imageType = type;
    info.format = format;
    info.extent = extent;
    info.mipLevels = mip_count;
    info.arrayLayers = layer_count;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.queueFamilyIndexCount = 0;
    info.pQueueFamilyIndices = nullptr;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    Check(vk_.vkCreateImage(device_, &info, nullptr, &image), "vkCreateImage");
    bound.cleanup.Add([this, image] { vk_.vkDestroyImage(device_, image, nullptr); });
    VkMemoryRequirements requirements = {};
    vk_.vkGetImageMemoryRequirements(device_, image, &requirements);
    Check(vk_.vkBindImageMemory(device_, image, Allocate(requirements, 0, false, bound), 0),
          "vkBindImageMemory");
    return image;
  }

  VkImageView CreateView(VkImage image, VkImageViewType type, VkFormat format, rex::u32 mip_count,
                         rex::u32 layer_count, Bound& bound,
                         rex::u32 swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA) {
    VkImageViewCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = image;
    info.viewType = type;
    info.format = format;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mip_count, 0, layer_count};
    // By the 3 bits of a component of a host swizzle.
    static constexpr VkComponentSwizzle kSwizzles[] = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,
        VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
    VkComponentSwizzle* const components[] = {&info.components.r, &info.components.g,
                                              &info.components.b, &info.components.a};
    for (rex::u32 i = 0; i < 4; ++i) {
      const rex::u32 component = swizzle >> (3 * i) & 0b111;
      REQUIRE(component < std::size(kSwizzles));
      *components[i] = kSwizzles[component];
    }
    VkImageView view = VK_NULL_HANDLE;
    Check(vk_.vkCreateImageView(device_, &info, nullptr, &view), "vkCreateImageView");
    bound.cleanup.Add([this, view] { vk_.vkDestroyImageView(device_, view, nullptr); });
    return view;
  }

  /** Changes the layout of every subresource between two uses, with a full barrier. */
  void Transition(VkCommandBuffer list, VkImage image, VkImageLayout from, VkImageLayout to) const {
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0,
                                VK_REMAINING_ARRAY_LAYERS};
    vk_.vkCmdPipelineBarrier(list, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
  }

  VkShaderModule CreateShader(std::span<const rex::u32> words, Bound& bound) {
    VkShaderModuleCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = words.size_bytes();
    info.pCode = words.data();
    VkShaderModule shader = VK_NULL_HANDLE;
    Check(vk_.vkCreateShaderModule(device_, &info, nullptr, &shader), "vkCreateShaderModule");
    bound.cleanup.Add([this, shader] { vk_.vkDestroyShaderModule(device_, shader, nullptr); });
    return shader;
  }

  void BeginCommands(Bound& bound) {
    VkCommandPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.queueFamilyIndex = queue_family_;
    VkCommandPool pool = VK_NULL_HANDLE;
    Check(vk_.vkCreateCommandPool(device_, &pool_info, nullptr, &pool), "vkCreateCommandPool");
    bound.cleanup.Add([this, pool] { vk_.vkDestroyCommandPool(device_, pool, nullptr); });
    VkCommandBufferAllocateInfo list_info = {};
    list_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    list_info.commandPool = pool;
    list_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    list_info.commandBufferCount = 1;
    Check(vk_.vkAllocateCommandBuffers(device_, &list_info, &bound.list),
          "vkAllocateCommandBuffers");
    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vk_.vkBeginCommandBuffer(bound.list, &begin_info), "vkBeginCommandBuffer");
  }

  /** Submits the command buffer, waits for it and fails the test for a validation error. */
  void Execute(Bound& bound) {
    VkMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk_.vkCmdPipelineBarrier(bound.list, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    Check(vk_.vkEndCommandBuffer(bound.list), "vkEndCommandBuffer");
    CheckValidation();
    VkFenceCreateInfo fence_info = {};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    Check(vk_.vkCreateFence(device_, &fence_info, nullptr, &fence), "vkCreateFence");
    bound.cleanup.Add([this, fence] { vk_.vkDestroyFence(device_, fence, nullptr); });
    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &bound.list;
    Check(vk_.vkQueueSubmit(queue_, 1, &submit, fence), "vkQueueSubmit");
    Check(vk_.vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    CheckValidation();
  }

  rex::platform::DynamicLibrary loader_;
  Functions vk_;
  ValidationErrors errors_;
  bool has_validation_ = false;
  bool has_anisotropy_ = false;
  bool has_mirror_clamp_ = false;
  bool has_custom_border_ = false;
  bool has_formatless_border_ = false;
  bool has_border_swizzle_ = false;
  rex::f32 max_anisotropy_ = 1.0f;
  rex::u32 subtexel_precision_bits_ = 0;
  rex::u32 max_geometry_input_components_ = 0;
  rex::u32 mip_precision_bits_ = 0;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  rex::u32 queue_family_ = 0;
  VkPhysicalDeviceMemoryProperties memory_properties_ = {};
  VkPhysicalDeviceTransformFeedbackPropertiesEXT feedback_properties_ = {};
  VkPhysicalDeviceFloatControlsProperties float_controls_ = {};
  std::string description_;
  Cleanup cleanup_;
};

}  // namespace rex::test
