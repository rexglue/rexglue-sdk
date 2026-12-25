/**
 * @file        gpu/xenos/texture_lacking_components.h
 * @brief       The components that 2- and 3-component texture formats lack, read as on the console.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>

namespace rex::gpu {

/** How many components a format stores when the console fills the rest from its own. */
constexpr u32 GetLackingComponentFormatComponentCount(xenos::TextureFormat format) {
  switch (format) {
    case xenos::TextureFormat::k_8_8:
    case xenos::TextureFormat::k_16_16:
    case xenos::TextureFormat::k_16_16_EXPAND:
    case xenos::TextureFormat::k_16_16_FLOAT:
    case xenos::TextureFormat::k_32_32:
    case xenos::TextureFormat::k_32_32_FLOAT:
    case xenos::TextureFormat::k_32_AS_8_8:
    case xenos::TextureFormat::k_32_AS_8_8_INTERLACED:
    case xenos::TextureFormat::k_16_16_MPEG:
    case xenos::TextureFormat::k_16_16_MPEG_INTERLACED:
    case xenos::TextureFormat::k_DXN:
    case xenos::TextureFormat::k_CTX1:
      return 2;
    case xenos::TextureFormat::k_5_6_5:
    case xenos::TextureFormat::k_6_5_5:
    case xenos::TextureFormat::k_10_11_11:
    case xenos::TextureFormat::k_11_11_10:
    case xenos::TextureFormat::k_10_11_11_AS_16_16_16_16:
    case xenos::TextureFormat::k_11_11_10_AS_16_16_16_16:
    case xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP:
    case xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP:
      return 3;
    default:
      return 0;
  }
}

/** Returns which component that the format stores is read as a component before the swizzle. */
constexpr u32 GetStoredTextureComponent(xenos::TextureFormat format, u32 component) {
  switch (format) {
    case xenos::TextureFormat::k_8:
    case xenos::TextureFormat::k_8_INTERLACED:
    case xenos::TextureFormat::k_16:
    case xenos::TextureFormat::k_16_INTERLACED:
    case xenos::TextureFormat::k_16_MPEG:
    case xenos::TextureFormat::k_16_MPEG_INTERLACED:
    case xenos::TextureFormat::k_24_8:
    case xenos::TextureFormat::k_32:
    case xenos::TextureFormat::k_32_FLOAT:
    case xenos::TextureFormat::k_16_FLOAT:
    case xenos::TextureFormat::k_DXT3A:
    case xenos::TextureFormat::k_DXT5A:
      return 0;
    default:
      break;
  }
  switch (GetLackingComponentFormatComponentCount(format)) {
    case 2:
      return component & 1;
    case 3:
      return component % 3;
    default:
      return component;
  }
}

/**
 * Returns the host swizzle of a format with the components it lacks filled from its own, as the
 * console reads them: a 2-component format as its first, second, first and second, and a
 * 3-component one with its first in the fourth. Formats not listed keep the host swizzle.
 *
 * @param host_swizzle The swizzle of the host format table, REXGPU_SWIZZLE components.
 */
constexpr u32 FillLackingComponents(xenos::TextureFormat format, u32 host_swizzle) {
  const u32 x = host_swizzle & 0b111;
  const u32 y = (host_swizzle >> 3) & 0b111;
  switch (GetLackingComponentFormatComponentCount(format)) {
    case 2:
      return (host_swizzle & 0b111111) | (x << 6) | (y << 9);
    case 3:
      return (host_swizzle & 0b111111111) | (x << 9);
    default:
      return host_swizzle;
  }
}

}  // namespace rex::gpu
