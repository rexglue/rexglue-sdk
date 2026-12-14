/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Split out of vulkan/render_target_cache
 */

#pragma once

#include <rex/types.h>
#include <rex/xenos/format.h>

// The same core header configuration as gpu/xenos/host/vulkan/api.h, without the platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan_core.h>

namespace rex::gpu::vulkan {

/** Device and settings choices that pick the host format of a guest color render target. */
struct ColorRenderTargetFormatOptions {
  bool gamma_as_unorm16 = false;
  bool rg16_fallback_to_float = false;
  bool rgba16_fallback_to_float = false;
};

/** Host format of a guest color render target, or VK_FORMAT_UNDEFINED for an unknown format. */
constexpr VkFormat GetColorRenderTargetVulkanFormat(xenos::ColorRenderTargetFormat format,
                                                    const ColorRenderTargetFormatOptions& options) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return options.gamma_as_unorm16 ? VK_FORMAT_R16G16B16A16_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16:
      return options.rg16_fallback_to_float ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_R16G16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      return options.rgba16_fallback_to_float ? VK_FORMAT_R16G16B16A16_SFLOAT
                                              : VK_FORMAT_R16G16B16A16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      return VK_FORMAT_R32_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return VK_FORMAT_R32G32_SFLOAT;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

/**
 * 16-bit unorm view of a 16-bit float color render target, through which a draw writes the float16
 * bits, or VK_FORMAT_UNDEFINED for other formats.
 */
constexpr VkFormat GetColorRenderTargetFloat16BitsVulkanFormat(
    xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_UNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_UNORM;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

/**
 * Whether a draw writes the float16 bits of a color render target through its 16-bit unorm view: a
 * 16-bit float target with a written component and no blending (1 * source + 0 * destination).
 *
 * @param rt_write_mask The target's 4 bits of the normalized color mask.
 * @param blend_control RB_BLENDCONTROL of the target.
 */
constexpr bool IsColorRenderTargetFloat16BitsDrawn(xenos::ColorRenderTargetFormat format,
                                                   u32 rt_write_mask, u32 blend_control) {
  return GetColorRenderTargetFloat16BitsVulkanFormat(format) != VK_FORMAT_UNDEFINED &&
         (rt_write_mask & 0b1111) && (blend_control & 0x1FFF1FFF) == 0x00010001;
}

}  // namespace rex::gpu::vulkan
