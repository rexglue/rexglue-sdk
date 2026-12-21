/**
 * @file        gpu/xenos/texture_border_color.h
 * @brief       Host border color of a texture fetch constant.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/**
 * Host RGBA of a border color. force_w_to_max is the fetch constant's ForceBCWToMax bit
 * (D3DSAMP_WHITEBORDERCOLORW), which overrides W with white.
 */
constexpr std::array<f32, 4> GetTextureBorderColor(xenos::BorderColor border_color,
                                                   bool force_w_to_max) {
  std::array<f32, 4> color = {};
  switch (border_color) {
    case xenos::BorderColor::k_ABGR_White:
      color = {1.0f, 1.0f, 1.0f, 1.0f};
      break;
    case xenos::BorderColor::k_ACBYCR_Black:
      color = {128.0f / 255.0f, 16.0f / 255.0f, 128.0f / 255.0f, 0.0f};
      break;
    case xenos::BorderColor::k_ACBCRY_Black:
      color = {16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, 0.0f};
      break;
    default:
      color = {0.0f, 0.0f, 0.0f, 0.0f};
      break;
  }
  if (force_w_to_max) {
    color[3] = 1.0f;
  }
  return color;
}

/** Host border colors that need no custom border color support. */
enum class BuiltinTextureBorderColor : u8 {
  kTransparentBlack,
  kOpaqueBlack,
  kOpaqueWhite,
  kNone,
};

/** The built-in border color equal to the color, or kNone if a custom one is needed. */
constexpr BuiltinTextureBorderColor GetBuiltinTextureBorderColor(xenos::BorderColor border_color,
                                                                 bool force_w_to_max) {
  std::array<f32, 4> color = GetTextureBorderColor(border_color, force_w_to_max);
  if (color[0] != color[1] || color[1] != color[2]) {
    return BuiltinTextureBorderColor::kNone;
  }
  if (color[0] == 0.0f) {
    return color[3] == 0.0f ? BuiltinTextureBorderColor::kTransparentBlack
                            : BuiltinTextureBorderColor::kOpaqueBlack;
  }
  return color[3] == 1.0f ? BuiltinTextureBorderColor::kOpaqueWhite
                          : BuiltinTextureBorderColor::kNone;
}

/** Built-in color used when a custom border color is needed but unavailable, keeping W. */
constexpr BuiltinTextureBorderColor GetFallbackTextureBorderColor(bool force_w_to_max) {
  return force_w_to_max ? BuiltinTextureBorderColor::kOpaqueBlack
                        : BuiltinTextureBorderColor::kTransparentBlack;
}

}  // namespace rex::gpu
