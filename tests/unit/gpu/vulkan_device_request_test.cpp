/**
 * @file        tests/unit/gpu/vulkan_device_request_test.cpp
 * @brief       Vulkan device extension requests and the used API version.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "gpu/xenos/host/vulkan/vulkan_device_request.h"

using rex::u32;
using rex::gpu::vulkan::DeviceRequest;
using rex::gpu::vulkan::DeviceRequestInput;
using rex::gpu::vulkan::ResolveDeviceApiVersion;
using rex::gpu::vulkan::ResolveDeviceRequest;

namespace {

constexpr u32 kApi10 = VK_MAKE_API_VERSION(0, 1, 0, 0);
constexpr u32 kApi11 = VK_MAKE_API_VERSION(0, 1, 1, 0);
constexpr u32 kApi12 = VK_MAKE_API_VERSION(0, 1, 2, 0);
constexpr u32 kApi13 = VK_MAKE_API_VERSION(0, 1, 3, 0);
constexpr u32 kApi14 = VK_MAKE_API_VERSION(0, 1, 4, 0);

constexpr const char* kDynamicRendering = "VK_KHR_dynamic_rendering";

/** Every extension the table can request, except dynamic rendering. */
constexpr const char* kOtherRequested[] = {
    "VK_KHR_portability_subset",
    "VK_KHR_driver_properties",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_get_memory_requirements2",
    "VK_KHR_bind_memory2",
    "VK_EXT_memory_budget",
    "VK_KHR_maintenance4",
    "VK_KHR_swapchain",
    "VK_KHR_sampler_mirror_clamp_to_edge",
    "VK_KHR_maintenance1",
    "VK_EXT_shader_stencil_export",
    "VK_KHR_image_format_list",
    "VK_KHR_sampler_ycbcr_conversion",
    "VK_KHR_shader_float_controls",
    "VK_EXT_fragment_shader_interlock",
    "VK_EXT_shader_demote_to_helper_invocation",
    "VK_EXT_custom_border_color",
    "VK_EXT_border_color_swizzle",
    "VK_EXT_robustness2",
    "VK_EXT_host_query_reset",
    "VK_EXT_conditional_rendering",
    "VK_EXT_depth_bias_control",
    "VK_EXT_sample_locations",
    "VK_KHR_fragment_shader_barycentric",
    "VK_EXT_provoking_vertex",
    "VK_KHR_spirv_1_4",
};

std::vector<VkExtensionProperties> MakeExtensions(const std::vector<std::string>& names) {
  std::vector<VkExtensionProperties> extensions;
  for (const std::string& name : names) {
    VkExtensionProperties& extension = extensions.emplace_back();
    std::memset(&extension, 0, sizeof(extension));
    std::memcpy(extension.extensionName, name.c_str(), name.size() + 1);
    extension.specVersion = 1;
  }
  return extensions;
}

DeviceRequestInput MakeInput(const u32 api_version) {
  DeviceRequestInput input;
  input.api_version = api_version;
  input.instance_properties2 = true;
  input.with_gpu_emulation = true;
  input.with_swapchain = false;
  return input;
}

DeviceRequest Resolve(const DeviceRequestInput& input, const std::vector<std::string>& available) {
  const std::vector<VkExtensionProperties> extensions = MakeExtensions(available);
  return ResolveDeviceRequest(input, extensions);
}

std::vector<std::string> AllAvailable() {
  std::vector<std::string> names(std::begin(kOtherRequested), std::end(kOtherRequested));
  names.emplace_back(kDynamicRendering);
  return names;
}

size_t CountEnabled(const DeviceRequest& request, const char* name) {
  return static_cast<size_t>(
      std::count(request.enabled_extensions.begin(), request.enabled_extensions.end(), name));
}

void CheckNoDynamicRendering(const DeviceRequest& request) {
  CHECK(CountEnabled(request, kDynamicRendering) == 0);
  CHECK_FALSE(request.extensions.ext_1_3_KHR_dynamic_rendering);
  CHECK_FALSE(request.ChainsDynamicRenderingFeatures());
}

std::set<std::string> EnabledSet(const DeviceRequest& request) {
  std::set<std::string> enabled;
  for (const std::string& name : request.enabled_extensions) {
    if (name != kDynamicRendering) {
      enabled.insert(name);
    }
  }
  return enabled;
}

/** The flags every request sets, true when enabled or core. */
void CheckOtherFlags(const DeviceRequest& request, const u32 api, const bool all) {
  const auto& e = request.extensions;
  const auto& c = request.creation;
  CHECK(c.ext_KHR_portability_subset == all);
  CHECK(c.ext_1_2_KHR_driver_properties == (all || api >= kApi12));
  CHECK(e.ext_1_1_KHR_dedicated_allocation == (all || api >= kApi11));
  CHECK(e.ext_1_1_KHR_get_memory_requirements2 == (all || api >= kApi11));
  CHECK(e.ext_1_1_KHR_bind_memory2 == (all || api >= kApi11));
  CHECK(e.ext_EXT_memory_budget == all);
  CHECK(e.ext_1_3_KHR_maintenance4 == (all || api >= kApi13));
  CHECK(e.ext_KHR_swapchain == all);
  CHECK(c.ext_1_2_KHR_sampler_mirror_clamp_to_edge == (all || api >= kApi12));
  CHECK(c.ext_1_1_KHR_maintenance1 == (all || api >= kApi11));
  CHECK(e.ext_EXT_shader_stencil_export == all);
  CHECK(e.ext_1_2_KHR_image_format_list == (all || api >= kApi12));
  CHECK(e.ext_1_1_KHR_sampler_ycbcr_conversion == (all || api >= kApi11));
  CHECK(c.ext_1_2_KHR_shader_float_controls == (all || api >= kApi12));
  CHECK(c.ext_EXT_fragment_shader_interlock == all);
  CHECK(c.ext_1_3_EXT_shader_demote_to_helper_invocation == (all || api >= kApi13));
  CHECK(e.ext_EXT_custom_border_color == all);
  CHECK(e.ext_EXT_border_color_swizzle == all);
  CHECK(e.ext_EXT_robustness2 == all);
  CHECK(e.ext_EXT_depth_bias_control == all);
  CHECK(e.ext_EXT_sample_locations == all);
  CHECK(e.ext_KHR_fragment_shader_barycentric == all);
  CHECK(e.ext_EXT_provoking_vertex == all);
  CHECK(e.ext_1_2_KHR_spirv_1_4 == (all || api >= kApi12));
  CHECK(e.ext_1_2_EXT_host_query_reset == (all || api >= kApi12));
  CHECK(e.ext_EXT_conditional_rendering == all);
}

}  // namespace

REX_TEST_CASE("Vulkan dynamic rendering is not requested below API 1.2", "[gpu][vulkan]") {
  SECTION("API 1.1") {
    CheckNoDynamicRendering(Resolve(MakeInput(kApi11), AllAvailable()));
  }
  SECTION("Vulkan 1.0 loader") {
    const u32 api = ResolveDeviceApiVersion(kApi10, VK_MAKE_API_VERSION(0, 1, 3, 250));
    REQUIRE(api == VK_MAKE_API_VERSION(0, 1, 0, 250));
    CheckNoDynamicRendering(Resolve(MakeInput(api), AllAvailable()));
  }
  SECTION("API 1.2 without GPU emulation") {
    DeviceRequestInput input = MakeInput(kApi12);
    input.with_gpu_emulation = false;
    CheckNoDynamicRendering(Resolve(input, AllAvailable()));
  }
}

REX_TEST_CASE("Vulkan 1.2 requests dynamic rendering once and chains its features",
              "[gpu][vulkan]") {
  const DeviceRequest request = Resolve(MakeInput(kApi12), AllAvailable());
  CHECK(CountEnabled(request, kDynamicRendering) == 1);
  CHECK(request.extensions.ext_1_3_KHR_dynamic_rendering);
  CHECK(request.ChainsDynamicRenderingFeatures());
}

REX_TEST_CASE("Vulkan 1.3 uses core dynamic rendering only", "[gpu][vulkan]") {
  for (const u32 api : {kApi13, VK_MAKE_API_VERSION(0, 1, 3, 329), kApi14}) {
    CAPTURE(VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api));
    const DeviceRequest request = Resolve(MakeInput(api), AllAvailable());
    CHECK(CountEnabled(request, kDynamicRendering) == 0);
    CHECK(request.extensions.ext_1_3_KHR_dynamic_rendering);
    CHECK_FALSE(request.ChainsDynamicRenderingFeatures());
  }
}

REX_TEST_CASE("The other Vulkan device extension requests are unchanged", "[gpu][vulkan]") {
  const std::set<std::string> enabled_13 = {
      "VK_KHR_portability_subset",
      "VK_EXT_memory_budget",
      "VK_KHR_swapchain",
      "VK_EXT_shader_stencil_export",
      "VK_EXT_fragment_shader_interlock",
      "VK_EXT_custom_border_color",
      "VK_EXT_border_color_swizzle",
      "VK_EXT_robustness2",
      "VK_EXT_conditional_rendering",
      "VK_EXT_depth_bias_control",
      "VK_EXT_sample_locations",
      "VK_KHR_fragment_shader_barycentric",
      "VK_EXT_provoking_vertex",
  };
  std::set<std::string> enabled_12 = enabled_13;
  enabled_12.insert({"VK_KHR_maintenance4", "VK_EXT_shader_demote_to_helper_invocation"});
  std::set<std::string> enabled_11 = enabled_12;
  enabled_11.insert({"VK_KHR_driver_properties", "VK_KHR_sampler_mirror_clamp_to_edge",
                     "VK_KHR_image_format_list", "VK_KHR_shader_float_controls", "VK_KHR_spirv_1_4",
                     "VK_EXT_host_query_reset"});

  const struct {
    u32 api;
    const std::set<std::string>* enabled;
  } cases[] = {{kApi11, &enabled_11}, {kApi12, &enabled_12}, {kApi13, &enabled_13}};
  for (const auto& test : cases) {
    CAPTURE(VK_API_VERSION_MINOR(test.api));
    DeviceRequestInput input = MakeInput(test.api);
    input.with_swapchain = true;

    const DeviceRequest all = Resolve(input, AllAvailable());
    CHECK(EnabledSet(all) == *test.enabled);
    CHECK(
        all.enabled_extensions.size() ==
        std::set<std::string>(all.enabled_extensions.begin(), all.enabled_extensions.end()).size());
    CheckOtherFlags(all, test.api, true);

    const DeviceRequest none = Resolve(input, {});
    CHECK(none.enabled_extensions.empty());
    CheckOtherFlags(none, test.api, false);
  }
}

REX_TEST_CASE("Vulkan host query reset is core from 1.2 and an extension below", "[gpu][vulkan]") {
  constexpr const char* kHostQueryReset = "VK_EXT_host_query_reset";
  const DeviceRequest with_11 = Resolve(MakeInput(kApi11), {kHostQueryReset});
  CHECK(CountEnabled(with_11, kHostQueryReset) == 1);
  CHECK(with_11.extensions.ext_1_2_EXT_host_query_reset);

  const DeviceRequest without_11 = Resolve(MakeInput(kApi11), {});
  CHECK_FALSE(without_11.extensions.ext_1_2_EXT_host_query_reset);
  CHECK(std::count(without_11.missing_extensions.begin(), without_11.missing_extensions.end(),
                   kHostQueryReset) == 1);

  // Its feature struct needs vkGetPhysicalDeviceFeatures2.
  DeviceRequestInput no_properties2 = MakeInput(kApi11);
  no_properties2.instance_properties2 = false;
  const DeviceRequest old_instance = Resolve(no_properties2, {kHostQueryReset});
  CHECK(CountEnabled(old_instance, kHostQueryReset) == 0);
  CHECK_FALSE(old_instance.extensions.ext_1_2_EXT_host_query_reset);

  const DeviceRequest core_12 = Resolve(MakeInput(kApi12), {kHostQueryReset});
  CHECK(CountEnabled(core_12, kHostQueryReset) == 0);
  CHECK(core_12.extensions.ext_1_2_EXT_host_query_reset);
}

REX_TEST_CASE("Vulkan conditional rendering is requested only for GPU emulation with features2",
              "[gpu][vulkan]") {
  constexpr const char* kConditionalRendering = "VK_EXT_conditional_rendering";
  for (const u32 api : {kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    const DeviceRequest with = Resolve(MakeInput(api), {kConditionalRendering});
    CHECK(CountEnabled(with, kConditionalRendering) == 1);
    CHECK(with.extensions.ext_EXT_conditional_rendering);

    // Never core, so a device without it lists it as missing.
    const DeviceRequest without = Resolve(MakeInput(api), {});
    CHECK_FALSE(without.extensions.ext_EXT_conditional_rendering);
    CHECK(std::count(without.missing_extensions.begin(), without.missing_extensions.end(),
                     kConditionalRendering) == 1);
  }

  // Its feature struct needs vkGetPhysicalDeviceFeatures2.
  DeviceRequestInput no_properties2 = MakeInput(kApi11);
  no_properties2.instance_properties2 = false;
  const DeviceRequest old_instance = Resolve(no_properties2, {kConditionalRendering});
  CHECK(CountEnabled(old_instance, kConditionalRendering) == 0);
  CHECK_FALSE(old_instance.extensions.ext_EXT_conditional_rendering);

  DeviceRequestInput presenter_only = MakeInput(kApi13);
  presenter_only.with_gpu_emulation = false;
  const DeviceRequest presenter = Resolve(presenter_only, {kConditionalRendering});
  CHECK(CountEnabled(presenter, kConditionalRendering) == 0);
  CHECK_FALSE(presenter.extensions.ext_EXT_conditional_rendering);
}

REX_TEST_CASE("The Vulkan device API version is clamped to the highest used version",
              "[gpu][vulkan]") {
  CHECK(ResolveDeviceApiVersion(kApi14, VK_MAKE_API_VERSION(0, 1, 4, 329)) ==
        VK_MAKE_API_VERSION(0, 1, 3, 329));
  CHECK(ResolveDeviceApiVersion(kApi13, VK_MAKE_API_VERSION(0, 1, 5, 0)) == kApi13);
  CHECK(ResolveDeviceApiVersion(kApi14, VK_MAKE_API_VERSION(0, 1, 2, 198)) ==
        VK_MAKE_API_VERSION(0, 1, 2, 198));
  CHECK(ResolveDeviceApiVersion(kApi10, VK_MAKE_API_VERSION(0, 1, 3, 250)) ==
        VK_MAKE_API_VERSION(0, 1, 0, 250));
  // VMA accepts minor versions up to 4.
  CHECK(VK_API_VERSION_MINOR(ResolveDeviceApiVersion(kApi14, VK_MAKE_API_VERSION(0, 1, 9, 0))) <=
        4);
}

REX_TEST_CASE("Missing optional Vulkan device extensions are listed", "[gpu][vulkan]") {
  const auto listed = [](const DeviceRequest& request, const char* name) {
    return std::count(request.missing_extensions.begin(), request.missing_extensions.end(), name);
  };

  const DeviceRequest none_12 = Resolve(MakeInput(kApi12), {});
  CHECK(listed(none_12, "VK_EXT_fragment_shader_interlock") == 1);
  CHECK(listed(none_12, kDynamicRendering) == 1);
  CHECK(listed(none_12, "VK_KHR_portability_subset") == 0);
  CHECK(std::is_sorted(none_12.missing_extensions.begin(), none_12.missing_extensions.end()));
  CHECK(std::adjacent_find(none_12.missing_extensions.begin(), none_12.missing_extensions.end()) ==
        none_12.missing_extensions.end());

  const DeviceRequest none_13 = Resolve(MakeInput(kApi13), {});
  CHECK(listed(none_13, "VK_EXT_fragment_shader_interlock") == 1);
  CHECK(listed(none_13, "VK_KHR_maintenance4") == 0);
  CHECK(listed(none_13, kDynamicRendering) == 0);

  CHECK(Resolve(MakeInput(kApi12), AllAvailable()).missing_extensions.empty());
}

REX_TEST_CASE("Vulkan depth bias control is requested only for GPU emulation with properties2",
              "[gpu][vulkan]") {
  constexpr const char* kDepthBiasControl = "VK_EXT_depth_bias_control";
  for (const u32 api : {kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    const DeviceRequest request = Resolve(MakeInput(api), AllAvailable());
    CHECK(CountEnabled(request, kDepthBiasControl) == 1);
    CHECK(request.extensions.ext_EXT_depth_bias_control);

    DeviceRequestInput no_emulation = MakeInput(api);
    no_emulation.with_gpu_emulation = false;
    const DeviceRequest presentation_only = Resolve(no_emulation, AllAvailable());
    CHECK(CountEnabled(presentation_only, kDepthBiasControl) == 0);
    CHECK_FALSE(presentation_only.extensions.ext_EXT_depth_bias_control);

    DeviceRequestInput no_properties2 = MakeInput(api);
    no_properties2.instance_properties2 = false;
    const DeviceRequest no_features_query = Resolve(no_properties2, AllAvailable());
    CHECK(CountEnabled(no_features_query, kDepthBiasControl) == 0);
    CHECK_FALSE(no_features_query.extensions.ext_EXT_depth_bias_control);

    const DeviceRequest absent = Resolve(MakeInput(api), {});
    CHECK_FALSE(absent.extensions.ext_EXT_depth_bias_control);
    CHECK(std::count(absent.missing_extensions.begin(), absent.missing_extensions.end(),
                     kDepthBiasControl) == 1);
  }
}

REX_TEST_CASE("Exact force UNORM Vulkan depth bias needs all three features", "[gpu][vulkan]") {
  using Properties = rex::gpu::vulkan::VulkanDevice::Properties;
  for (u32 bits = 0; bits < 8; ++bits) {
    CAPTURE(bits);
    Properties properties;
    properties.depthBiasControl = (bits & 1) != 0;
    properties.leastRepresentableValueForceUnormRepresentation = (bits & 2) != 0;
    properties.depthBiasExact = (bits & 4) != 0;
    CHECK(properties.SupportsExactForceUnormDepthBias() == (bits == 7));
  }
  CHECK_FALSE(Properties().SupportsExactForceUnormDepthBias());
}

REX_TEST_CASE("Vulkan sample locations are requested only for GPU emulation with properties2",
              "[gpu][vulkan]") {
  constexpr const char* kSampleLocations = "VK_EXT_sample_locations";
  for (const u32 api : {kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    const DeviceRequest request = Resolve(MakeInput(api), AllAvailable());
    CHECK(CountEnabled(request, kSampleLocations) == 1);
    CHECK(request.extensions.ext_EXT_sample_locations);

    DeviceRequestInput no_emulation = MakeInput(api);
    no_emulation.with_gpu_emulation = false;
    const DeviceRequest presentation_only = Resolve(no_emulation, AllAvailable());
    CHECK(CountEnabled(presentation_only, kSampleLocations) == 0);
    CHECK_FALSE(presentation_only.extensions.ext_EXT_sample_locations);

    // Its properties are only queried through properties2.
    DeviceRequestInput no_properties2 = MakeInput(api);
    no_properties2.instance_properties2 = false;
    const DeviceRequest no_properties_query = Resolve(no_properties2, AllAvailable());
    CHECK(CountEnabled(no_properties_query, kSampleLocations) == 0);
    CHECK_FALSE(no_properties_query.extensions.ext_EXT_sample_locations);

    const DeviceRequest absent = Resolve(MakeInput(api), {});
    CHECK_FALSE(absent.extensions.ext_EXT_sample_locations);
    CHECK(std::count(absent.missing_extensions.begin(), absent.missing_extensions.end(),
                     kSampleLocations) == 1);
  }
}

REX_TEST_CASE("Vulkan sample location properties default to unsupported", "[gpu][vulkan]") {
  const rex::gpu::vulkan::VulkanDevice::Properties properties;
  CHECK(properties.sampleLocationSampleCounts == 0);
  CHECK_FALSE(properties.variableSampleLocations);
  CHECK(properties.sampleLocationSubPixelBits == 0);
  CHECK(rex::gpu::vulkan::VulkanDevice::Extensions().ext_EXT_sample_locations == false);
}

REX_TEST_CASE("Vulkan dual-source blending needs the feature and one attachment", "[gpu][vulkan]") {
  using Properties = rex::gpu::vulkan::VulkanDevice::Properties;
  CHECK_FALSE(Properties().SupportsDualSourceBlend());
  for (const bool feature : {false, true}) {
    for (const u32 attachments : {0u, 1u, 8u}) {
      CAPTURE(feature, attachments);
      Properties properties;
      properties.dualSrcBlend = feature;
      properties.maxFragmentDualSrcAttachments = attachments;
      CHECK(properties.SupportsDualSourceBlend() == (feature && attachments != 0));
    }
  }
}

REX_TEST_CASE(
    "Vulkan fragment shader barycentric is requested only for GPU emulation with "
    "properties2",
    "[gpu][vulkan]") {
  constexpr const char* kBarycentric = "VK_KHR_fragment_shader_barycentric";
  for (const u32 api : {kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    const DeviceRequest request = Resolve(MakeInput(api), AllAvailable());
    CHECK(CountEnabled(request, kBarycentric) == 1);
    CHECK(request.extensions.ext_KHR_fragment_shader_barycentric);

    DeviceRequestInput no_emulation = MakeInput(api);
    no_emulation.with_gpu_emulation = false;
    const DeviceRequest presentation_only = Resolve(no_emulation, AllAvailable());
    CHECK(CountEnabled(presentation_only, kBarycentric) == 0);
    CHECK_FALSE(presentation_only.extensions.ext_KHR_fragment_shader_barycentric);

    // Its feature is only queried through properties2.
    DeviceRequestInput no_properties2 = MakeInput(api);
    no_properties2.instance_properties2 = false;
    const DeviceRequest no_features_query = Resolve(no_properties2, AllAvailable());
    CHECK(CountEnabled(no_features_query, kBarycentric) == 0);
    CHECK_FALSE(no_features_query.extensions.ext_KHR_fragment_shader_barycentric);

    const DeviceRequest absent = Resolve(MakeInput(api), {});
    CHECK_FALSE(absent.extensions.ext_KHR_fragment_shader_barycentric);
    CHECK(std::count(absent.missing_extensions.begin(), absent.missing_extensions.end(),
                     kBarycentric) == 1);
  }
}

REX_TEST_CASE("Vulkan fragment shader barycentric stays off on MoltenVK", "[gpu][vulkan]") {
  using rex::gpu::vulkan::IsFragmentShaderBarycentricUsable;
  CHECK_FALSE(IsFragmentShaderBarycentricUsable(VK_DRIVER_ID_MOLTENVK));
  for (const VkDriverId driver :
       {VkDriverId(0), VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV,
        VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        VK_DRIVER_ID_MESA_HONEYKRISP}) {
    CAPTURE(static_cast<u32>(driver));
    CHECK(IsFragmentShaderBarycentricUsable(driver));
  }
  CHECK_FALSE(rex::gpu::vulkan::VulkanDevice::Properties().fragmentShaderBarycentric);
}

REX_TEST_CASE("Vulkan attachmentless dynamic rendering is single sampled only on MoltenVK",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::IsAttachmentlessDynamicRenderingMultisampled;
  CHECK_FALSE(IsAttachmentlessDynamicRenderingMultisampled(VK_DRIVER_ID_MOLTENVK));
  for (const VkDriverId driver :
       {VkDriverId(0), VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV,
        VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        VK_DRIVER_ID_MESA_HONEYKRISP}) {
    CAPTURE(static_cast<u32>(driver));
    CHECK(IsAttachmentlessDynamicRenderingMultisampled(driver));
  }
}

REX_TEST_CASE("Vulkan fine derivatives are taken as per pixel except on MoltenVK",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::AreFineDerivativesPerPixel;
  CHECK_FALSE(AreFineDerivativesPerPixel(VK_DRIVER_ID_MOLTENVK));
  for (const VkDriverId driver :
       {VkDriverId(0), VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV,
        VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        VK_DRIVER_ID_MESA_HONEYKRISP}) {
    CAPTURE(static_cast<u32>(driver));
    CHECK(AreFineDerivativesPerPixel(driver));
  }
}

REX_TEST_CASE("Only MoltenVK contracts only direct products", "[gpu][vulkan]") {
  using rex::gpu::vulkan::ContractsOnlyDirectProducts;
  CHECK(ContractsOnlyDirectProducts(VK_DRIVER_ID_MOLTENVK));
  for (const VkDriverId driver :
       {VkDriverId(0), VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV,
        VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        VK_DRIVER_ID_MESA_KOSMICKRISP}) {
    CAPTURE(static_cast<u32>(driver));
    CHECK_FALSE(ContractsOnlyDirectProducts(driver));
  }
}

REX_TEST_CASE("Vulkan views of 4:2:2 formats may be swizzled except on MoltenVK", "[gpu][vulkan]") {
  using rex::gpu::vulkan::AreSwizzled422ImageViewsSupported;
  CHECK_FALSE(AreSwizzled422ImageViewsSupported(VK_DRIVER_ID_MOLTENVK));
  for (const VkDriverId driver :
       {VkDriverId(0), VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV,
        VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        VK_DRIVER_ID_MESA_KOSMICKRISP}) {
    CAPTURE(static_cast<u32>(driver));
    CHECK(AreSwizzled422ImageViewsSupported(driver));
  }
}

REX_TEST_CASE("Vulkan fragment quad swaps need quad operations in fragment shaders",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::AreFragmentQuadSwapsSupported;
  CHECK(
      AreFragmentQuadSwapsSupported(VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
                                    VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT));
  CHECK_FALSE(AreFragmentQuadSwapsSupported(
      VK_SHADER_STAGE_COMPUTE_BIT, VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT));
  CHECK_FALSE(AreFragmentQuadSwapsSupported(
      VK_SHADER_STAGE_FRAGMENT_BIT, VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT));
  CHECK_FALSE(AreFragmentQuadSwapsSupported(0, 0));
  CHECK(rex::gpu::vulkan::VulkanDevice::Properties().subgroupSupportedOperations == 0);
}

REX_TEST_CASE("Vulkan device fault is requested only with its setting and properties2",
              "[gpu][vulkan]") {
  constexpr const char* kDeviceFault = "VK_EXT_device_fault";
  std::vector<std::string> available = AllAvailable();
  available.emplace_back(kDeviceFault);
  for (const u32 api : {kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    // Off by default, so the request is unchanged.
    const DeviceRequest off = Resolve(MakeInput(api), available);
    CHECK(CountEnabled(off, kDeviceFault) == 0);
    CHECK_FALSE(off.extensions.ext_EXT_device_fault);
    CHECK(std::count(off.missing_extensions.begin(), off.missing_extensions.end(), kDeviceFault) ==
          0);
    CHECK(off.enabled_extensions == Resolve(MakeInput(api), AllAvailable()).enabled_extensions);

    for (const bool with_gpu_emulation : {true, false}) {
      CAPTURE(with_gpu_emulation);
      DeviceRequestInput input = MakeInput(api);
      input.device_fault = true;
      input.with_gpu_emulation = with_gpu_emulation;
      const DeviceRequest on = Resolve(input, available);
      CHECK(CountEnabled(on, kDeviceFault) == 1);
      CHECK(on.extensions.ext_EXT_device_fault);

      // Its feature is only queried through properties2.
      DeviceRequestInput no_properties2 = input;
      no_properties2.instance_properties2 = false;
      const DeviceRequest no_features_query = Resolve(no_properties2, available);
      CHECK(CountEnabled(no_features_query, kDeviceFault) == 0);
      CHECK_FALSE(no_features_query.extensions.ext_EXT_device_fault);

      const DeviceRequest absent = Resolve(input, AllAvailable());
      CHECK_FALSE(absent.extensions.ext_EXT_device_fault);
      CHECK(std::count(absent.missing_extensions.begin(), absent.missing_extensions.end(),
                       kDeviceFault) == 1);
    }
  }
  CHECK_FALSE(rex::gpu::vulkan::VulkanDevice::Properties().deviceFault);
}

REX_TEST_CASE("Vulkan external memory host is requested only for zero copy from API 1.1",
              "[gpu][vulkan]") {
  constexpr const char* kExternalMemoryHost = "VK_EXT_external_memory_host";
  std::vector<std::string> available = AllAvailable();
  available.emplace_back(kExternalMemoryHost);
  for (const u32 api : {kApi10, kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    // Off by default, so the request is unchanged.
    const DeviceRequest off = Resolve(MakeInput(api), available);
    CHECK(CountEnabled(off, kExternalMemoryHost) == 0);
    CHECK_FALSE(off.extensions.ext_EXT_external_memory_host);
    CHECK(std::count(off.missing_extensions.begin(), off.missing_extensions.end(),
                     kExternalMemoryHost) == 0);
    CHECK(off.enabled_extensions == Resolve(MakeInput(api), AllAvailable()).enabled_extensions);

    DeviceRequestInput input = MakeInput(api);
    input.external_memory_host = true;
    // VK_KHR_external_memory, which it needs, is core from 1.1.
    const bool requested = api >= kApi11;
    const DeviceRequest on = Resolve(input, available);
    CHECK(CountEnabled(on, kExternalMemoryHost) == (requested ? 1u : 0u));
    CHECK(on.extensions.ext_EXT_external_memory_host == requested);

    // The import alignment is only queried through properties2.
    DeviceRequestInput no_properties2 = input;
    no_properties2.instance_properties2 = false;
    CHECK_FALSE(Resolve(no_properties2, available).extensions.ext_EXT_external_memory_host);

    // Only the emulation imports guest memory.
    DeviceRequestInput presentation_only = input;
    presentation_only.with_gpu_emulation = false;
    CHECK_FALSE(Resolve(presentation_only, available).extensions.ext_EXT_external_memory_host);

    const DeviceRequest absent = Resolve(input, AllAvailable());
    CHECK_FALSE(absent.extensions.ext_EXT_external_memory_host);
    CHECK(std::count(absent.missing_extensions.begin(), absent.missing_extensions.end(),
                     kExternalMemoryHost) == (requested ? 1 : 0));
  }
  CHECK(rex::gpu::vulkan::VulkanDevice::Properties().minImportedHostPointerAlignment == 0);
}

REX_TEST_CASE("Vulkan subgroup size control is requested only when asked for, from API 1.1",
              "[gpu][vulkan]") {
  constexpr const char* kSubgroupSizeControl = "VK_EXT_subgroup_size_control";
  std::vector<std::string> available = AllAvailable();
  available.emplace_back(kSubgroupSizeControl);
  for (const u32 api : {kApi10, kApi11, kApi12, kApi13}) {
    CAPTURE(VK_API_VERSION_MINOR(api));
    const DeviceRequest off = Resolve(MakeInput(api), available);
    CHECK(CountEnabled(off, kSubgroupSizeControl) == 0);
    CHECK_FALSE(off.extensions.ext_1_3_EXT_subgroup_size_control);

    DeviceRequestInput input = MakeInput(api);
    input.subgroup_size_control = true;
    const DeviceRequest on = Resolve(input, available);
    // Core from 1.3, without the extension.
    CHECK(CountEnabled(on, kSubgroupSizeControl) == (api >= kApi11 && api < kApi13 ? 1u : 0u));
    CHECK(on.extensions.ext_1_3_EXT_subgroup_size_control == (api >= kApi11));
    CHECK(Resolve(input, AllAvailable()).extensions.ext_1_3_EXT_subgroup_size_control ==
          (api >= kApi13));
    DeviceRequestInput presentation_only = input;
    presentation_only.with_gpu_emulation = false;
    CHECK_FALSE(Resolve(presentation_only, available).extensions.ext_1_3_EXT_subgroup_size_control);
  }
  CHECK_FALSE(rex::gpu::vulkan::VulkanDevice::Properties().subgroupSizeControl);
}

namespace {

std::vector<VkQueueFamilyProperties> QueueFamilies(std::initializer_list<VkQueueFlags> flags) {
  std::vector<VkQueueFamilyProperties> families;
  for (VkQueueFlags family_flags : flags) {
    VkQueueFamilyProperties& family = families.emplace_back();
    family.queueFlags = family_flags;
    family.queueCount = 1;
  }
  return families;
}

constexpr VkQueueFlags kGraphicsComputeTransfer =
    VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;

}  // namespace

REX_TEST_CASE("Vulkan readback copies prefer a transfer only queue family", "[gpu][vulkan]") {
  using rex::gpu::vulkan::SelectReadbackTransferQueueFamily;
  constexpr VkQueueFlags kSparse = VK_QUEUE_SPARSE_BINDING_BIT;
  constexpr VkQueueFlags kComputeTransfer = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
  constexpr VkQueueFlags kVideoDecode = VK_QUEUE_VIDEO_DECODE_BIT_KHR;

  // Graphics, compute, transfer: the transfer only family wins wherever it is.
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({kGraphicsComputeTransfer | kSparse, kComputeTransfer | kSparse,
                           VK_QUEUE_TRANSFER_BIT | kSparse}),
            0) == 2);
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({kGraphicsComputeTransfer | kSparse, VK_QUEUE_TRANSFER_BIT | kSparse,
                           kComputeTransfer, kVideoDecode}),
            0) == 1);
  // Without one, a compute family, which can transfer without reporting it.
  CHECK(
      SelectReadbackTransferQueueFamily(
          QueueFamilies({kGraphicsComputeTransfer, kGraphicsComputeTransfer, VK_QUEUE_COMPUTE_BIT}),
          0) == 2);
  // MoltenVK: four families of every kind, so the first other than graphics.
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({kGraphicsComputeTransfer, kGraphicsComputeTransfer,
                           kGraphicsComputeTransfer, kGraphicsComputeTransfer}),
            0) == 1);
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({kGraphicsComputeTransfer, kGraphicsComputeTransfer}), 1) == 0);
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({VK_QUEUE_TRANSFER_BIT, kGraphicsComputeTransfer}), 1) == 0);
}

REX_TEST_CASE("Vulkan readback copies have no queue family without another that can transfer",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::SelectReadbackTransferQueueFamily;
  CHECK(SelectReadbackTransferQueueFamily(QueueFamilies({kGraphicsComputeTransfer}), 0) ==
        UINT32_MAX);
  CHECK(SelectReadbackTransferQueueFamily(QueueFamilies({}), 0) == UINT32_MAX);
  // Sparse binding and video families need not support transfer.
  CHECK(SelectReadbackTransferQueueFamily(
            QueueFamilies({kGraphicsComputeTransfer, VK_QUEUE_SPARSE_BINDING_BIT,
                           VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_QUEUE_VIDEO_ENCODE_BIT_KHR}),
            0) == UINT32_MAX);
  // A family without queues is skipped.
  std::vector<VkQueueFamilyProperties> families =
      QueueFamilies({kGraphicsComputeTransfer, VK_QUEUE_TRANSFER_BIT, kGraphicsComputeTransfer});
  families[1].queueCount = 0;
  CHECK(SelectReadbackTransferQueueFamily(families, 0) == 2);
}
