/**
 * @file        tests/unit/gpu/vulkan_render_target_formats_test.cpp
 * @brief       Host formats of Vulkan color render targets.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/xenos/format.h>

#include "gpu/xenos/pipeline/render_target/float16_bits.h"
#include "gpu/xenos/vulkan/render_target_formats.h"

using rex::gpu::vulkan::ColorRenderTargetFormatOptions;
using rex::gpu::vulkan::GetColorRenderTargetVulkanFormat;
using rex::xenos::ColorRenderTargetFormat;

REX_TEST_CASE("Vulkan color render targets keep the guest channel widths", "[gpu]") {
  const ColorRenderTargetFormatOptions options;
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_8_8_8_8, options) ==
        VK_FORMAT_R8G8B8A8_UNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_8_8_8_8_GAMMA, options) ==
        VK_FORMAT_R8G8B8A8_UNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_2_10_10_10, options) ==
        VK_FORMAT_A2B10G10R10_UNORM_PACK32);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
                                         options) == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_2_10_10_10_FLOAT, options) ==
        VK_FORMAT_R16G16B16A16_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16,
                                         options) == VK_FORMAT_R16G16B16A16_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16, options) ==
        VK_FORMAT_R16G16_SNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16_16_16, options) ==
        VK_FORMAT_R16G16B16A16_SNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16_FLOAT, options) ==
        VK_FORMAT_R16G16_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16_16_16_FLOAT, options) ==
        VK_FORMAT_R16G16B16A16_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_32_FLOAT, options) ==
        VK_FORMAT_R32_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_32_32_FLOAT, options) ==
        VK_FORMAT_R32G32_SFLOAT);
}

REX_TEST_CASE("Vulkan color render target formats follow the device fallbacks", "[gpu]") {
  ColorRenderTargetFormatOptions options;
  options.gamma_as_unorm16 = true;
  options.rg16_fallback_to_float = true;
  options.rgba16_fallback_to_float = true;
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_8_8_8_8_GAMMA, options) ==
        VK_FORMAT_R16G16B16A16_UNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_8_8_8_8, options) ==
        VK_FORMAT_R8G8B8A8_UNORM);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16, options) ==
        VK_FORMAT_R16G16_SFLOAT);
  CHECK(GetColorRenderTargetVulkanFormat(ColorRenderTargetFormat::k_16_16_16_16, options) ==
        VK_FORMAT_R16G16B16A16_SFLOAT);
}

REX_TEST_CASE("An unknown Vulkan color render target format has no host format", "[gpu]") {
  CHECK(GetColorRenderTargetVulkanFormat(static_cast<ColorRenderTargetFormat>(9), {}) ==
        VK_FORMAT_UNDEFINED);
}
