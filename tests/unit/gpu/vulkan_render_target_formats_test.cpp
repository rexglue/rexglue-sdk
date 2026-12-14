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

#include "gpu/xenos/vulkan/render_target_formats.h"

using rex::gpu::vulkan::ColorRenderTargetFormatOptions;
using rex::gpu::vulkan::GetColorRenderTargetVulkanFormat;
using rex::xenos::ColorRenderTargetFormat;

REX_TEST_CASE("Vulkan color render targets keep the guest channel widths", "[gpu][vulkan]") {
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

REX_TEST_CASE("Vulkan color render target formats follow the device fallbacks", "[gpu][vulkan]") {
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

REX_TEST_CASE("An unknown Vulkan color render target format has no host format", "[gpu][vulkan]") {
  CHECK(GetColorRenderTargetVulkanFormat(static_cast<ColorRenderTargetFormat>(9), {}) ==
        VK_FORMAT_UNDEFINED);
}

REX_TEST_CASE("Only 16-bit float Vulkan color render targets have a 16-bit unorm bits view",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::GetColorRenderTargetFloat16BitsVulkanFormat;
  CHECK(GetColorRenderTargetFloat16BitsVulkanFormat(ColorRenderTargetFormat::k_16_16_FLOAT) ==
        VK_FORMAT_R16G16_UNORM);
  CHECK(GetColorRenderTargetFloat16BitsVulkanFormat(ColorRenderTargetFormat::k_16_16_16_16_FLOAT) ==
        VK_FORMAT_R16G16B16A16_UNORM);
  for (ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
        ColorRenderTargetFormat::k_2_10_10_10, ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
        ColorRenderTargetFormat::k_16_16, ColorRenderTargetFormat::k_16_16_16_16,
        ColorRenderTargetFormat::k_32_FLOAT, ColorRenderTargetFormat::k_32_32_FLOAT,
        ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
        ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16}) {
    CAPTURE(format);
    CHECK(GetColorRenderTargetFloat16BitsVulkanFormat(format) == VK_FORMAT_UNDEFINED);
  }
}

REX_TEST_CASE("Vulkan draws write float16 bits only to written unblended 16-bit float targets",
              "[gpu][vulkan]") {
  using rex::gpu::vulkan::IsColorRenderTargetFloat16BitsDrawn;
  // RB_BLENDCONTROL of 1 * source + 0 * destination for the color and the alpha.
  constexpr rex::u32 kNoBlend = 0x00010001;
  for (ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_16_16_FLOAT, ColorRenderTargetFormat::k_16_16_16_16_FLOAT}) {
    CAPTURE(format);
    CHECK(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, kNoBlend));
    CHECK(IsColorRenderTargetFloat16BitsDrawn(format, 0b0001, kNoBlend));
    CHECK(IsColorRenderTargetFloat16BitsDrawn(format, 0b1000, kNoBlend));
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0, kNoBlend));
    // Bits of other render targets in the mask don't count.
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0b11110000, kNoBlend));
    // Bits outside the factors and operations don't count.
    CHECK(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, kNoBlend | 0xE000E000));
    // Source alpha * source + one minus source alpha * destination.
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, 0x00010504));
    // Blending only the alpha, or only the color.
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, 0x01010001));
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, 0x00010101));
    // MIN of 1 * source and 0 * destination.
    CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(format, 0b1111, 0x00010041));
  }
  CHECK_FALSE(IsColorRenderTargetFloat16BitsDrawn(ColorRenderTargetFormat::k_16_16_16_16, 0b1111,
                                                  kNoBlend));
  CHECK_FALSE(
      IsColorRenderTargetFloat16BitsDrawn(ColorRenderTargetFormat::k_32_FLOAT, 0b1111, kNoBlend));
}
