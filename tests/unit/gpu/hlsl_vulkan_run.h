/**
 * @file        tests/unit/gpu/hlsl_vulkan_run.h
 * @brief       Draws with compiled shadergen HLSL on a Vulkan device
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

#include <SPIRV/spirv.hpp11>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform/dynlib.h>
#include <rex/types.h>

#include "gpu/xenos/host/library_name.h"
#include "gpu/xenos/texture_border_color.h"
#include "hlsl_device_run.h"
#include "shadergen/shader_binding_layout.h"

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
  X(vkCmdDraw)                              \
  X(vkCmdEndRendering)                      \
  X(vkCmdEndTransformFeedbackEXT)           \
  X(vkCmdPipelineBarrier)                   \
  X(vkCmdPushConstants)                     \
  X(vkCreateBuffer)                         \
  X(vkCreateCommandPool)                    \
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
 * A Vulkan device with the bindings of the reference shader header. It prefers a software device. A
 * machine without a Vulkan device, or with one that lacks a feature the shaders or the captures
 * need, skips the test. An error of the validation layer fails the test when the layer is present.
 */
class HLSLVulkanDevice {
 public:
  /** @param layout The layout of every shader the device draws. It must outlive the device. */
  explicit HLSLVulkanDevice(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {
    CreateInstance();
    SelectPhysicalDevice();
    CreateDevice();
    CheckValidation();
  }

  HLSLVulkanDevice(const HLSLVulkanDevice&) = delete;
  HLSLVulkanDevice& operator=(const HLSLVulkanDevice&) = delete;

  /**
   * @return The name, the versions, the float properties, the filter precision and the validation
   *     state in one line.
   */
  const std::string& GetDescription() const { return description_; }

  /** @return The fraction bits of a texel coordinate that the device reports. */
  rex::u32 GetSubtexelPrecisionBits() const { return subtexel_precision_bits_; }

  /** @return The fraction bits of a LOD that the device reports. */
  rex::u32 GetMipPrecisionBits() const { return mip_precision_bits_; }

  /**
   * Draws with a vertex shader and no rasterizer, and captures what the shader writes through
   * transform feedback. The bits of a captured value are the bits the shader wrote.
   *
   * @param run The shader, the vertex inputs, the textures and the draws.
   * @return For every vertex of every draw, in draw order, the position and then every interpolator
   *     of the layout in layout order. A run that captures the point size adds an entry with it in
   *     component x.
   */
  std::vector<std::vector<Float4>> RunVertices(const HLSLRun& run) {
    using rex::u32;
    const u32 value_count =
        1 + static_cast<u32>(layout_.interpolators.size()) + (run.capture_point_size ? 1 : 0);
    const u32 stride = static_cast<u32>(sizeof(Float4)) * value_count;
    REQUIRE(stride <= feedback_properties_.maxTransformFeedbackBufferDataStride);
    REQUIRE(stride <= feedback_properties_.maxTransformFeedbackBufferDataSize);
    REQUIRE(stride <= feedback_properties_.maxTransformFeedbackStreamDataSize);
    u32 vertex_count = 0;
    for (const HLSLDraw& draw : run.draws) {
      vertex_count += draw.vertex_count;
    }

    Bound bound;
    Begin(run, AddTransformFeedback(run.vertex_shader, value_count, run.capture_point_size), 0, 0,
          bound);
    const VkDeviceSize output_size = VkDeviceSize{stride} * (vertex_count + 1);
    const Buffer output =
        CreateBuffer(output_size, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT, bound);
    const Buffer counter =
        CreateBuffer(sizeof(u32), VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT, bound);
    VkRenderingInfo rendering = {};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = {1, 1};
    rendering.layerCount = 1;
    vk_.vkCmdBeginRendering(bound.list, &rendering);
    constexpr VkDeviceSize kOffset = 0;
    vk_.vkCmdBindTransformFeedbackBuffersEXT(bound.list, 0, 1, &output.buffer, &kOffset,
                                             &output_size);
    vk_.vkCmdBeginTransformFeedbackEXT(bound.list, 0, 0, nullptr, nullptr);
    Draw(run, bound);
    vk_.vkCmdEndTransformFeedbackEXT(bound.list, 0, 1, &counter.buffer, &kOffset);
    vk_.vkCmdEndRendering(bound.list);
    Execute(bound);

    u32 written_size = 0;
    std::memcpy(&written_size, counter.mapped, sizeof(written_size));
    REQUIRE(written_size == stride * vertex_count);
    const bool is_y_inverted = IsYInverted();
    std::vector<std::vector<Float4>> vertices(vertex_count);
    for (size_t i = 0; i < vertices.size(); ++i) {
      vertices[i].resize(value_count);
      std::memcpy(vertices[i].data(), output.mapped + size_t{stride} * i, stride);
      if (is_y_inverted) {
        // The argument negates y at the end of the shader.
        Bits4 position = GetBits(vertices[i][0]);
        position[1] ^= 0x80000000;
        vertices[i][0] = FromBits(position);
      }
    }
    return vertices;
  }

  /**
   * Draws every draw into one R32G32B32A32_SFLOAT target of width by height pixels.
   *
   * @param run The shaders, the vertex inputs, the textures and the draws.
   * @return The first color output of every pixel, by y and then x. A pixel no draw wrote holds
   *     kHLSLClearValue.
   */
  std::vector<Float4> RunPixels(const HLSLRun& run, rex::u32 width, rex::u32 height) {
    REQUIRE(!run.pixel_shader.empty());
    Bound bound;
    Begin(run, ToWords(run.vertex_shader), width, height, bound);
    const VkImage target =
        CreateImage(VK_IMAGE_TYPE_2D, kTargetFormat, {width, height, 1}, 1, 1,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, bound);
    const VkImageView target_view =
        CreateView(target, VK_IMAGE_VIEW_TYPE_2D, kTargetFormat, 1, 1, bound);
    const size_t row_size = sizeof(Float4) * width;
    const Buffer readback =
        CreateBuffer(row_size * height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, bound);

    Transition(bound.list, target, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo attachment = {};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target_view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::ranges::fill(attachment.clearValue.color.float32, kHLSLClearValue);
    VkRenderingInfo rendering = {};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = {width, height};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vk_.vkCmdBeginRendering(bound.list, &rendering);
    Draw(run, bound);
    vk_.vkCmdEndRendering(bound.list);
    Transition(bound.list, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy = {};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vk_.vkCmdCopyImageToBuffer(bound.list, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &copy);
    Execute(bound);

    std::vector<Float4> pixels(size_t{width} * height);
    std::memcpy(pixels.data(), readback.mapped, row_size * height);
    return pixels;
  }

 private:
  static constexpr VkFormat kTargetFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
  static constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";
  static constexpr rex::u32 kStageConstantsSize = 4096;
  static constexpr rex::u32 kSharedConstantsSize = 4096;
  static constexpr rex::u32 kDrawConstantsSize = 2 * kStageConstantsSize + kSharedConstantsSize;
  static constexpr rex::u32 kDescriptorSetCount = 4;
  static constexpr rex::u32 kSamplerSet = 3;
  static constexpr VkShaderStageFlags kStages =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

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
    std::array<VkDescriptorSet, kDescriptorSetCount> sets = {};
    Buffer constants;
    Buffer vertices;
    /** The offset of each vertex input in `vertices`. */
    std::vector<VkDeviceSize> vertex_offsets;
    Cleanup cleanup;
  };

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

  /** @return True when the vertex shaders of the layout negate y at their end. */
  bool IsYInverted() const {
    const std::vector<std::string>& arguments = layout_.spirv.vertex_arguments;
    return std::ranges::find(arguments, "-fvk-invert-y") != arguments.end();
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
    const auto format_version = [](rex::u32 version) {
      return std::format("{}.{}.{}", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
                         VK_API_VERSION_PATCH(version));
    };
    subtexel_precision_bits_ = properties.properties.limits.subTexelPrecisionBits;
    mip_precision_bits_ = properties.properties.limits.mipmapPrecisionBits;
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
    vk_.vkGetPhysicalDeviceFeatures2(physical_device_, &features);
    has_anisotropy_ = features.features.samplerAnisotropy;
    has_mirror_clamp_ = features_12.samplerMirrorClampToEdge;
    has_custom_border_ = border.customBorderColors;
    has_formatless_border_ = border.customBorderColorWithoutFormat;

    // The first six are for the shaders, the others for the captures of the tests.
    const std::pair<const char*, VkBool32> needed[] = {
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
    for (const auto& [name, is_supported] : needed) {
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
    border.pNext = nullptr;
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

  static std::vector<rex::u32> ToWords(std::span<const rex::u8> bytes) {
    REQUIRE(bytes.size() % sizeof(rex::u32) == 0);
    std::vector<rex::u32> words(bytes.size() / sizeof(rex::u32));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    REQUIRE(words.size() > kHeaderWordCount);
    REQUIRE(words[0] == spv::MagicNumber);
    return words;
  }

  /**
   * Adds the transform feedback decorations to the outputs of a vertex shader. An interpolator has
   * the location of its position in the layout. The other instructions stay as they are.
   *
   * @param shader The SPIR-V module.
   * @param value_count The values of a captured vertex.
   * @param has_point_size The last value is the point size.
   * @return The words of the module.
   */
  std::vector<rex::u32> AddTransformFeedback(std::span<const rex::u8> shader, rex::u32 value_count,
                                             bool has_point_size) const {
    using rex::u32;
    const std::vector<u32> words = ToWords(shader);
    std::map<u32, u32> locations;
    std::map<u32, u32> builtins;
    std::set<u32> outputs;
    u32 entry_point = 0;
    size_t capability_end = 0;
    size_t mode_end = 0;
    size_t decoration_end = 0;
    size_t length = 0;
    for (size_t i = kHeaderWordCount; i < words.size(); i += length) {
      length = words[i] >> spv::WordCountShift;
      REQUIRE(length != 0);
      REQUIRE(i + length <= words.size());
      switch (static_cast<spv::Op>(words[i] & spv::OpCodeMask)) {
        case spv::Op::OpCapability:
          capability_end = i + length;
          break;
        case spv::Op::OpEntryPoint:
          entry_point = words[i + 2];
          mode_end = i + length;
          break;
        case spv::Op::OpExecutionMode:
          mode_end = i + length;
          break;
        case spv::Op::OpDecorate: {
          decoration_end = i + length;
          const auto decoration = static_cast<spv::Decoration>(words[i + 2]);
          if (decoration == spv::Decoration::Location) {
            locations[words[i + 1]] = words[i + 3];
          } else if (decoration == spv::Decoration::BuiltIn) {
            builtins[words[i + 1]] = words[i + 3];
          }
          break;
        }
        case spv::Op::OpVariable:
          if (static_cast<spv::StorageClass>(words[i + 3]) == spv::StorageClass::Output) {
            outputs.insert(words[i + 2]);
          }
          break;
        default:
          break;
      }
    }
    REQUIRE(capability_end != 0);
    REQUIRE(mode_end != 0);
    REQUIRE(decoration_end != 0);

    const auto make = [](spv::Op opcode, std::initializer_list<u32> operands) {
      std::vector<u32> instruction = {static_cast<u32>(opcode) |
                                      static_cast<u32>(operands.size() + 1) << spv::WordCountShift};
      instruction.insert(instruction.end(), operands);
      return instruction;
    };
    std::vector<u32> decorations;
    std::set<u32> values;
    const auto capture = [&](u32 variable, u32 value) {
      REQUIRE(value < value_count);
      REQUIRE(values.insert(value).second);
      const std::pair<spv::Decoration, u32> added[] = {
          {spv::Decoration::XfbBuffer, 0},
          {spv::Decoration::XfbStride, static_cast<u32>(sizeof(Float4)) * value_count},
          {spv::Decoration::Offset, static_cast<u32>(sizeof(Float4)) * value},
      };
      for (const auto& [decoration, operand] : added) {
        std::ranges::copy(
            make(spv::Op::OpDecorate, {variable, static_cast<u32>(decoration), operand}),
            std::back_inserter(decorations));
      }
    };
    for (const u32 variable : outputs) {
      if (const auto location = locations.find(variable); location != locations.end()) {
        capture(variable, 1 + location->second);
      } else if (const auto builtin = builtins.find(variable); builtin != builtins.end()) {
        if (static_cast<spv::BuiltIn>(builtin->second) == spv::BuiltIn::Position) {
          capture(variable, 0);
        } else if (has_point_size &&
                   static_cast<spv::BuiltIn>(builtin->second) == spv::BuiltIn::PointSize) {
          capture(variable, value_count - 1);
        }
      }
    }
    REQUIRE(values.size() == value_count);

    const auto at = [&words](size_t index) {
      return words.begin() + static_cast<std::ptrdiff_t>(index);
    };
    const std::vector<u32> capability =
        make(spv::Op::OpCapability, {static_cast<u32>(spv::Capability::TransformFeedback)});
    const std::vector<u32> mode =
        make(spv::Op::OpExecutionMode, {entry_point, static_cast<u32>(spv::ExecutionMode::Xfb)});
    std::vector<u32> result(words.begin(), at(capability_end));
    result.insert(result.end(), capability.begin(), capability.end());
    result.insert(result.end(), at(capability_end), at(mode_end));
    result.insert(result.end(), mode.begin(), mode.end());
    result.insert(result.end(), at(mode_end), at(decoration_end));
    result.insert(result.end(), decorations.begin(), decorations.end());
    result.insert(result.end(), at(decoration_end), words.end());
    return result;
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

  /**
   * Creates the descriptor sets of the shaders. The bindings of each set are, in order
   * - set 0, the float 2D textures and the integer 2D textures
   * - set 1, the float 3D textures, the float stacked textures, the integer 3D textures and the
   *   integer stacked textures
   * - set 2, the float cubes and the integer cubes
   * - set 3, the samplers
   */
  void CreateBindings(const HLSLRun& run, Bound& bound) {
    using rex::u32;
    constexpr std::array<u32, kDescriptorSetCount> kBindingCounts = {2, 4, 2, 1};
    constexpr u32 kSampledImageBindingCount = 8;
    u32 view_count = 1;
    for (const HLSLTexture& texture : run.textures) {
      view_count = std::max(view_count, texture.descriptor_index + 1);
    }
    u32 sampler_count = 1;
    for (const HLSLSampler& sampler : run.samplers) {
      sampler_count = std::max(sampler_count, sampler.descriptor_index + 1);
    }
    std::array<VkDescriptorSetLayout, kDescriptorSetCount> layouts = {};
    for (u32 set = 0; set < kDescriptorSetCount; ++set) {
      std::array<VkDescriptorSetLayoutBinding, 4> bindings = {};
      std::array<VkDescriptorBindingFlags, 4> flags = {};
      for (u32 i = 0; i < kBindingCounts[set]; ++i) {
        const bool is_sampler = set == kSamplerSet;
        bindings[i] = {i,
                       is_sampler ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                       is_sampler ? sampler_count : view_count, kStages, nullptr};
        flags[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
      }
      VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info = {};
      flags_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
      flags_info.bindingCount = kBindingCounts[set];
      flags_info.pBindingFlags = flags.data();
      VkDescriptorSetLayoutCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      info.pNext = &flags_info;
      info.bindingCount = kBindingCounts[set];
      info.pBindings = bindings.data();
      Check(vk_.vkCreateDescriptorSetLayout(device_, &info, nullptr, &layouts[set]),
            "vkCreateDescriptorSetLayout");
      bound.cleanup.Add([this, layout = layouts[set]] {
        vk_.vkDestroyDescriptorSetLayout(device_, layout, nullptr);
      });
    }
    constexpr VkPushConstantRange kAddresses = {kStages, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = kDescriptorSetCount;
    layout_info.pSetLayouts = layouts.data();
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &kAddresses;
    Check(vk_.vkCreatePipelineLayout(device_, &layout_info, nullptr, &bound.pipeline_layout),
          "vkCreatePipelineLayout");
    bound.cleanup.Add([this, layout = bound.pipeline_layout] {
      vk_.vkDestroyPipelineLayout(device_, layout, nullptr);
    });

    const std::array<VkDescriptorPoolSize, 2> sizes = {
        {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSampledImageBindingCount * view_count},
         {VK_DESCRIPTOR_TYPE_SAMPLER, sampler_count}}};
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.maxSets = kDescriptorSetCount;
    pool_info.poolSizeCount = static_cast<u32>(sizes.size());
    pool_info.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Check(vk_.vkCreateDescriptorPool(device_, &pool_info, nullptr, &pool),
          "vkCreateDescriptorPool");
    bound.cleanup.Add([this, pool] { vk_.vkDestroyDescriptorPool(device_, pool, nullptr); });
    VkDescriptorSetAllocateInfo set_info = {};
    set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_info.descriptorPool = pool;
    set_info.descriptorSetCount = kDescriptorSetCount;
    set_info.pSetLayouts = layouts.data();
    Check(vk_.vkAllocateDescriptorSets(device_, &set_info, bound.sets.data()),
          "vkAllocateDescriptorSets");
  }

  /** Writes one descriptor of a set of a run. */
  void WriteDescriptor(VkDescriptorSet set, rex::u32 binding, rex::u32 index, VkDescriptorType type,
                       const VkDescriptorImageInfo& descriptor) const {
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pImageInfo = &descriptor;
    vk_.vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }

  /**
   * Creates a sampler with the create info of the Vulkan texture cache for the parameters, and
   * writes it to the sampler set. A device without a feature the sampler needs fails the test.
   */
  void CreateSampler(const HLSLSampler& sampler, Bound& bound) {
    using rex::u32;
    VkSamplerCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = sampler.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = sampler.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode =
        sampler.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    // By ClampMode. The halfway modes and mirror clamp to border are the border mode in the cache.
    static constexpr VkSamplerAddressMode kAddressModes[] = {
        VK_SAMPLER_ADDRESS_MODE_REPEAT,          VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,   VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,   VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    const auto get_address_mode = [this](rex::xenos::ClampMode mode) {
      if (mode == rex::xenos::ClampMode::kMirrorClampToEdge && !has_mirror_clamp_) {
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
      }
      return kAddressModes[static_cast<u32>(mode)];
    };
    info.addressModeU = get_address_mode(sampler.clamp_x);
    info.addressModeV = get_address_mode(sampler.clamp_y);
    info.addressModeW = get_address_mode(sampler.clamp_z);
    if (sampler.aniso_filter != rex::xenos::AnisoFilter::kDisabled) {
      REQUIRE(has_anisotropy_);
      const u32 ratio = 1u << (static_cast<u32>(sampler.aniso_filter) -
                               static_cast<u32>(rex::xenos::AnisoFilter::kMax11));
      info.anisotropyEnable = VK_TRUE;
      info.maxAnisotropy = std::min(static_cast<rex::f32>(ratio), max_anisotropy_);
    }
    info.minLod = static_cast<rex::f32>(sampler.mip_min_level);
    info.maxLod = sampler.is_base_map ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
    VkSamplerCustomBorderColorCreateInfoEXT custom = {};
    switch (rex::gpu::GetBuiltinTextureBorderColor(sampler.border_color, sampler.force_w_to_max)) {
      case rex::gpu::BuiltinTextureBorderColor::kTransparentBlack:
        info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kOpaqueBlack:
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kOpaqueWhite:
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kNone: {
        REQUIRE(has_custom_border_);
        const std::array<rex::f32, 4> color =
            rex::gpu::GetTextureBorderColor(sampler.border_color, sampler.force_w_to_max);
        info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        custom.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
        std::memcpy(custom.customBorderColor.float32, color.data(), sizeof(color));
        custom.format =
            has_formatless_border_ ? VK_FORMAT_UNDEFINED : VK_FORMAT_R32G32B32A32_SFLOAT;
        info.pNext = &custom;
        break;
      }
    }
    VkSampler handle = VK_NULL_HANDLE;
    Check(vk_.vkCreateSampler(device_, &info, nullptr, &handle), "vkCreateSampler");
    bound.cleanup.Add([this, handle] { vk_.vkDestroySampler(device_, handle, nullptr); });
    VkDescriptorImageInfo descriptor = {};
    descriptor.sampler = handle;
    WriteDescriptor(bound.sets[kSamplerSet], 0, sampler.descriptor_index,
                    VK_DESCRIPTOR_TYPE_SAMPLER, descriptor);
  }

  /** The addresses that `g_PushConstants` of the reference header holds. */
  struct PushConstants {
    VkDeviceAddress vertex_constants = 0;
    VkDeviceAddress pixel_constants = 0;
    VkDeviceAddress shared_constants = 0;
  };

  void CreatePipeline(const HLSLRun& run, std::span<const rex::u32> vertex_shader, rex::u32 width,
                      rex::u32 height, Bound& bound) {
    using rex::u32;
    const bool has_pixels = !run.pixel_shader.empty();
    std::vector<VkPipelineShaderStageCreateInfo> stages(has_pixels ? 2 : 1);
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = CreateShader(vertex_shader, bound);
    if (has_pixels) {
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = CreateShader(ToWords(run.pixel_shader), bound);
    }
    for (VkPipelineShaderStageCreateInfo& stage : stages) {
      stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stage.pName = "main";
    }

    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (const HLSLVertexInput& input : run.vertex_inputs) {
      const rex::xenos::VertexInputBinding* binding =
          layout_.FindVertexInput(0, input.usage, input.usage_index);
      REQUIRE(binding != nullptr);
      const auto format = static_cast<VkFormat>(rex::xenos::GetVertexInputVulkanFormat(*binding));
      VkFormatProperties properties = {};
      vk_.vkGetPhysicalDeviceFormatProperties(physical_device_, format, &properties);
      INFO("vertex format " << static_cast<int>(format));
      REQUIRE((properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0);
      const u32 index = static_cast<u32>(bindings.size());
      bindings.push_back({index, input.stride, VK_VERTEX_INPUT_RATE_VERTEX});
      attributes.push_back({binding->location, index, format, 0});
    }
    VkPipelineVertexInputStateCreateInfo vertex_input = {};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertex_input.vertexBindingDescriptionCount = static_cast<u32>(bindings.size());
    vertex_input.pVertexBindingDescriptions = bindings.data();
    vertex_input.vertexAttributeDescriptionCount = static_cast<u32>(attributes.size());
    vertex_input.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly = {};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = run.topology == HLSLTopology::kPointList
                            ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                            : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const auto target_width = static_cast<rex::f32>(width);
    const auto target_height = static_cast<rex::f32>(height);
    // Clip space y points up as on Direct3D 12, through the shader or else through the viewport.
    const VkViewport viewport =
        IsYInverted() ? VkViewport{0.0f, 0.0f, target_width, target_height, 0.0f, 1.0f}
                      : VkViewport{0.0f, target_height, target_width, -target_height, 0.0f, 1.0f};
    const VkRect2D scissor = {{0, 0}, {width, height}};
    VkPipelineViewportStateCreateInfo viewports = {};
    viewports.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewports.viewportCount = 1;
    viewports.pViewports = &viewport;
    viewports.scissorCount = 1;
    viewports.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo rasterization = {};
    rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterization.rasterizerDiscardEnable = has_pixels ? VK_FALSE : VK_TRUE;
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample;
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.pNext = nullptr;
    multisample.flags = 0;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisample.sampleShadingEnable = VK_FALSE;
    multisample.minSampleShading = 0.0f;
    multisample.pSampleMask = nullptr;
    multisample.alphaToCoverageEnable = VK_FALSE;
    multisample.alphaToOneEnable = VK_FALSE;
    VkPipelineColorBlendAttachmentState attachment = {};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend = {};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    VkPipelineRenderingCreateInfo rendering = {};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = has_pixels ? 1 : 0;
    rendering.pColorAttachmentFormats = &kTargetFormat;
    VkGraphicsPipelineCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = static_cast<u32>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pRasterizationState = &rasterization;
    if (has_pixels) {
      info.pViewportState = &viewports;
      info.pMultisampleState = &multisample;
      info.pColorBlendState = &blend;
    }
    info.layout = bound.pipeline_layout;
    Check(
        vk_.vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &bound.pipeline),
        "vkCreateGraphicsPipelines");
    bound.cleanup.Add(
        [this, pipeline = bound.pipeline] { vk_.vkDestroyPipeline(device_, pipeline, nullptr); });
  }

  void UploadConstants(const HLSLRun& run, Bound& bound) {
    REQUIRE(!run.draws.empty());
    bound.constants = CreateBuffer(VkDeviceSize{kDrawConstantsSize} * run.draws.size(),
                                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, bound);
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      rex::u8* const block = bound.constants.mapped + size_t{kDrawConstantsSize} * i;
      REQUIRE(sizeof(Float4) * draw.vertex_constants.size() <= kStageConstantsSize);
      REQUIRE(sizeof(Float4) * draw.pixel_constants.size() <= kStageConstantsSize);
      REQUIRE(draw.shared_constants.size() <= kSharedConstantsSize);
      std::ranges::copy(std::as_bytes(std::span(draw.vertex_constants)),
                        reinterpret_cast<std::byte*>(block));
      std::ranges::copy(std::as_bytes(std::span(draw.pixel_constants)),
                        reinterpret_cast<std::byte*>(block + kStageConstantsSize));
      std::ranges::copy(draw.shared_constants, block + 2 * size_t{kStageConstantsSize});
    }
    for (const HLSLVertexBuffer& buffer : run.vertex_buffers) {
      REQUIRE(!buffer.words.empty());
      const Buffer words = CreateBuffer(sizeof(rex::u32) * buffer.words.size(),
                                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, bound);
      std::memcpy(words.mapped, buffer.words.data(), sizeof(rex::u32) * buffer.words.size());
      const VkDeviceAddress address = words.address + buffer.offset;
      for (size_t i = 0; i < run.draws.size(); ++i) {
        WriteVertexElementRow(
            layout_, buffer, {static_cast<rex::u32>(address), static_cast<rex::u32>(address >> 32)},
            bound.constants.mapped + size_t{kDrawConstantsSize} * i +
                2 * size_t{kStageConstantsSize});
      }
    }
  }

  void UploadVertices(const HLSLRun& run, Bound& bound) {
    VkDeviceSize size = 0;
    for (const HLSLVertexInput& input : run.vertex_inputs) {
      REQUIRE(input.stride != 0);
      for (const HLSLDraw& draw : run.draws) {
        REQUIRE(rex::u64{input.stride} * (draw.first_vertex + draw.vertex_count) <=
                input.bytes.size());
      }
      bound.vertex_offsets.push_back(size);
      size += (input.bytes.size() + 15) / 16 * 16;
    }
    if (!size) {
      return;
    }
    bound.vertices = CreateBuffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, bound);
    for (size_t i = 0; i < run.vertex_inputs.size(); ++i) {
      std::ranges::copy(run.vertex_inputs[i].bytes,
                        bound.vertices.mapped + bound.vertex_offsets[i]);
    }
  }

  static rex::u32 GetTexelSize(VkFormat format) {
    switch (format) {
      case VK_FORMAT_R8_UINT:
        return 1;
      case VK_FORMAT_R16_UINT:
      case VK_FORMAT_R5G6B5_UNORM_PACK16:
        return 2;
      case VK_FORMAT_R8G8B8A8_UINT:
      case VK_FORMAT_R8G8B8A8_UNORM:
      case VK_FORMAT_R8G8B8A8_SNORM:
      case VK_FORMAT_R32_UINT:
      case VK_FORMAT_R32_SFLOAT:
        return 4;
      case VK_FORMAT_R32G32_UINT:
      case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
      case VK_FORMAT_R32G32B32A32_UINT:
        return 16;
      default:
        FAIL("no texel size for the texture format " << static_cast<int>(format));
        return 0;
    }
  }

  /** Creates a texture, uploads its subresources and writes its view to the bindings it is in. */
  void CreateTexture(const HLSLTexture& texture, Bound& bound) {
    using rex::u32;
    const auto format = static_cast<VkFormat>(texture.format.vulkan);
    const auto view_format = texture.view_format == HLSLHostFormat{}
                                 ? format
                                 : static_cast<VkFormat>(texture.view_format.vulkan);
    REQUIRE(view_format == format);
    if (texture.is_float) {
      VkFormatProperties properties = {};
      vk_.vkGetPhysicalDeviceFormatProperties(physical_device_, format, &properties);
      constexpr VkFormatFeatureFlags kNeeded =
          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      INFO("texture format " << static_cast<int>(format));
      REQUIRE((properties.optimalTilingFeatures & kNeeded) == kNeeded);
    }
    const bool is_cube = texture.view_dimension == HLSLViewDimension::kCube;
    REQUIRE((!is_cube || (texture.is_float && texture.depth_or_array_size == 6)));
    const bool is_3d = texture.view_dimension == HLSLViewDimension::k3D;
    const u32 depth = is_3d ? texture.depth_or_array_size : 1;
    const u32 layer_count = is_3d ? 1 : texture.depth_or_array_size;
    REQUIRE(texture.subresources.size() == size_t{texture.mip_count} * layer_count);
    const VkImage image =
        CreateImage(is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, format,
                    {texture.width, texture.height, depth}, texture.mip_count, layer_count,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, bound,
                    is_cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0);

    std::vector<VkBufferImageCopy> copies;
    VkDeviceSize size = 0;
    for (u32 layer = 0; layer < layer_count; ++layer) {
      for (u32 mip = 0; mip < texture.mip_count; ++mip) {
        VkBufferImageCopy& copy = copies.emplace_back();
        copy.bufferOffset = size;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
        copy.imageExtent = {std::max(texture.width >> mip, u32{1}),
                            std::max(texture.height >> mip, u32{1}),
                            std::max(depth >> mip, u32{1})};
        const size_t bytes = texture.subresources[copies.size() - 1].size();
        REQUIRE(bytes == size_t{GetTexelSize(format)} * copy.imageExtent.width *
                             copy.imageExtent.height * copy.imageExtent.depth);
        size += (bytes + 15) / 16 * 16;
      }
    }
    const Buffer upload = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bound);
    for (size_t i = 0; i < copies.size(); ++i) {
      std::ranges::copy(texture.subresources[i], upload.mapped + copies[i].bufferOffset);
    }
    Transition(bound.list, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_.vkCmdCopyBufferToImage(bound.list, upload.buffer, image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<u32>(copies.size()), copies.data());
    Transition(bound.list, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
    // The set and the binding of each table that reads views of the dimension.
    std::vector<std::pair<u32, u32>> tables;
    switch (texture.view_dimension) {
      case HLSLViewDimension::k2D:
        tables = {{0, texture.is_float ? 0 : 1}};
        break;
      case HLSLViewDimension::k3D:
        view_type = VK_IMAGE_VIEW_TYPE_3D;
        tables = {{1, texture.is_float ? 0 : 2}};
        break;
      case HLSLViewDimension::k2DArray:
        view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        if (texture.is_float) {
          tables = {{1, 1}};
        } else {
          tables = {{1, 3}, {2, 1}};
        }
        break;
      case HLSLViewDimension::kCube:
        view_type = VK_IMAGE_VIEW_TYPE_CUBE;
        tables = {{2, 0}};
        break;
    }
    VkDescriptorImageInfo descriptor = {};
    descriptor.imageView = CreateView(image, view_type, view_format, texture.GetViewMipCount(),
                                      is_3d || view_type == VK_IMAGE_VIEW_TYPE_2D ? 1 : layer_count,
                                      bound, texture.swizzle);
    descriptor.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    for (const auto& [set, binding] : tables) {
      WriteDescriptor(bound.sets[set], binding, texture.descriptor_index,
                      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, descriptor);
    }
  }

  /**
   * Creates the pipeline and the command buffer of a run, uploads its constants, vertices and
   * textures, and binds everything that is the same for every draw.
   */
  void Begin(const HLSLRun& run, std::span<const rex::u32> vertex_shader, rex::u32 width,
             rex::u32 height, Bound& bound) {
    CreateBindings(run, bound);
    CreatePipeline(run, vertex_shader, width, height, bound);
    CheckValidation();
    UploadConstants(run, bound);
    UploadVertices(run, bound);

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
    for (const HLSLTexture& texture : run.textures) {
      CreateTexture(texture, bound);
    }
    for (const HLSLSampler& sampler : run.samplers) {
      CreateSampler(sampler, bound);
    }
    vk_.vkCmdBindPipeline(bound.list, VK_PIPELINE_BIND_POINT_GRAPHICS, bound.pipeline);
    vk_.vkCmdBindDescriptorSets(bound.list, VK_PIPELINE_BIND_POINT_GRAPHICS, bound.pipeline_layout,
                                0, kDescriptorSetCount, bound.sets.data(), 0, nullptr);
  }

  /** Binds the constants and the vertices of every draw and draws it. */
  void Draw(const HLSLRun& run, Bound& bound) const {
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      const VkDeviceAddress block = bound.constants.address + VkDeviceSize{kDrawConstantsSize} * i;
      const PushConstants addresses = {block, block + kStageConstantsSize,
                                       block + 2 * VkDeviceSize{kStageConstantsSize}};
      vk_.vkCmdPushConstants(bound.list, bound.pipeline_layout, kStages, 0, sizeof(addresses),
                             &addresses);
      for (size_t j = 0; j < run.vertex_inputs.size(); ++j) {
        const VkDeviceSize offset =
            bound.vertex_offsets[j] + VkDeviceSize{run.vertex_inputs[j].stride} * draw.first_vertex;
        vk_.vkCmdBindVertexBuffers(bound.list, static_cast<rex::u32>(j), 1, &bound.vertices.buffer,
                                   &offset);
      }
      vk_.vkCmdDraw(bound.list, draw.vertex_count, 1, 0, 0);
    }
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

  static constexpr size_t kHeaderWordCount = 5;

  const rex::xenos::ShaderBindingLayout& layout_;
  rex::platform::DynamicLibrary loader_;
  Functions vk_;
  ValidationErrors errors_;
  bool has_validation_ = false;
  bool has_anisotropy_ = false;
  bool has_mirror_clamp_ = false;
  bool has_custom_border_ = false;
  bool has_formatless_border_ = false;
  rex::f32 max_anisotropy_ = 1.0f;
  rex::u32 subtexel_precision_bits_ = 0;
  rex::u32 mip_precision_bits_ = 0;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  rex::u32 queue_family_ = 0;
  VkPhysicalDeviceMemoryProperties memory_properties_ = {};
  VkPhysicalDeviceTransformFeedbackPropertiesEXT feedback_properties_ = {};
  std::string description_;
  Cleanup cleanup_;
};

}  // namespace rex::test
