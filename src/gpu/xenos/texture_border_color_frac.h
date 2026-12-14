/**
 * @file        gpu/xenos/texture_border_color_frac.h
 * @brief       getBCF, the border share of a texture fetch's filter footprint, on the CPU.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/** The inputs of a getBCF instruction besides its fetch constant. */
struct TextureBorderColorFracFetch {
  /** 1 for 1D, 2 for 2D and 3 for 3D or stacked. Cube maps have no border. */
  u32 axis_count = 2;
  std::array<f32, 3> coordinates = {};
  bool unnormalized_coordinates = false;
  /** In texels of the base level, in 1/2 steps. */
  std::array<f32, 3> offsets = {};
  /** kUseFetchConst takes the filter of the fetch constant. */
  xenos::TextureFilter mag_filter = xenos::TextureFilter::kUseFetchConst;
  xenos::TextureFilter min_filter = xenos::TextureFilter::kUseFetchConst;
  xenos::TextureFilter mip_filter = xenos::TextureFilter::kUseFetchConst;
  xenos::TextureFilter vol_mag_filter = xenos::TextureFilter::kUseFetchConst;
  xenos::TextureFilter vol_min_filter = xenos::TextureFilter::kUseFetchConst;
  /** Added to the LOD bias of the fetch constant, in this order. */
  f32 register_lod = 0.0f;
  f32 lod_bias = 0.0f;
  /** Adds the LOD of the gradients, which are in the units of the coordinates. */
  bool use_computed_lod = false;
  std::array<f32, 3> gradient_h = {};
  std::array<f32, 3> gradient_v = {};
};

namespace texture_border_color_frac_detail {

/** GLSL.std.450 NMax: a NaN operand gives the other one. */
inline f32 NMax(f32 x, f32 y) {
  if (std::isnan(x)) {
    return y;
  }
  if (std::isnan(y)) {
    return x;
  }
  return std::max(x, y);
}

/** GLSL.std.450 NClamp: NMin(NMax(x, min_value), max_value). */
inline f32 NClamp(f32 x, f32 min_value, f32 max_value) {
  f32 result = NMax(x, min_value);
  return std::isnan(result) ? max_value : std::min(result, max_value);
}

}  // namespace texture_border_color_frac_detail

/**
 * Converts an 8-bit lane in 1/256, 0 to 0xFF00, to the float getBCF returns, which is
 * floor(257m + 1/2 + (m >= 128) / 2) / 65536 for a lane value m.
 */
inline f32 TextureBorderColorFracLaneToFloat(u32 lane) {
  u32 rounding = 128 + ((lane >> 15) << 7);
  return static_cast<f32>((lane * 257 + rounding) >> 8) * (1.0f / 65536.0f);
}

/**
 * getBCF: the share of the border in the filter footprint, as the texture unit computes it in
 * integer steps. It filters an unsigned 8_8_8_8 texture of zeros with a 0xFF border, so X has 4
 * fraction bits of the 8-bit result and Y, Z and W have 8. Anisotropic filtering is ignored.
 *
 * @return The XYZW result.
 */
inline std::array<f32, 4> GetTextureBorderColorFrac(const xenos::TextureFetch& fetch,
                                                    const TextureBorderColorFracFetch& instr) {
  using texture_border_color_frac_detail::NClamp;
  using texture_border_color_frac_detail::NMax;
  using xenos::TextureFilter;

  const u32 axis_count = instr.axis_count;
  const bool data_is_1d = fetch.dimension == xenos::DataDimension::k1D;
  const bool data_is_3d = fetch.dimension == xenos::DataDimension::k3D;
  std::array<u32, 3> size;
  size[0] = (data_is_3d   ? fetch.size_3d.width
             : data_is_1d ? fetch.size_1d.width
                          : fetch.size_2d.width) +
            1;
  size[1] = (data_is_3d ? fetch.size_3d.height : data_is_1d ? 0 : fetch.size_2d.height) + 1;
  size[2] = (data_is_3d ? fetch.size_3d.depth : fetch.size_2d.stack_depth) + 1;

  auto is_linear = [](TextureFilter filter, TextureFilter fetch_filter) {
    return (filter != TextureFilter::kUseFetchConst ? filter : fetch_filter) ==
           TextureFilter::kLinear;
  };
  const bool mag_linear = is_linear(instr.mag_filter, fetch.mag_filter);
  const bool min_linear = is_linear(instr.min_filter, fetch.min_filter);
  const bool vol_mag_linear =
      is_linear(instr.vol_mag_filter, static_cast<TextureFilter>(fetch.vol_mag_filter));
  const bool vol_min_linear =
      is_linear(instr.vol_min_filter, static_cast<TextureFilter>(fetch.vol_min_filter));
  bool filter_lod_dependent =
      instr.mag_filter != instr.min_filter || instr.mag_filter == TextureFilter::kUseFetchConst;
  if (axis_count > 2) {
    filter_lod_dependent = filter_lod_dependent || instr.vol_mag_filter != instr.vol_min_filter ||
                           instr.vol_mag_filter == TextureFilter::kUseFetchConst;
  }

  // The explicit LOD, or the bias of the LOD of the gradients at the base level.
  f32 lod = static_cast<f32>(fetch.lod_bias) * (1.0f / 32.0f);
  lod = instr.register_lod + lod;
  lod = lod + instr.lod_bias;
  if (instr.use_computed_lod) {
    f32 direction_lods[2];
    for (u32 i = 0; i < 2; ++i) {
      const std::array<f32, 3>& gradient = i ? instr.gradient_v : instr.gradient_h;
      f32 length_squared = 0.0f;
      for (u32 j = 0; j < axis_count; ++j) {
        f32 axis_gradient = gradient[j];
        if (!instr.unnormalized_coordinates) {
          axis_gradient = axis_gradient * static_cast<f32>(size[j]);
        }
        axis_gradient = axis_gradient * axis_gradient;
        // Stacked texture layers have no mips.
        if (j == 2 && !data_is_3d) {
          axis_gradient = 0.0f;
        }
        length_squared = length_squared + axis_gradient;
      }
      f32 direction_lod = std::log2(length_squared) * 0.5f;
      direction_lods[i] =
          direction_lod + static_cast<f32>(i ? fetch.grad_exp_adjust_v : fetch.grad_exp_adjust_h);
    }
    lod = NMax(direction_lods[0], direction_lods[1]) + lod;
  }
  bool xy_linear = mag_linear;
  bool z_linear = vol_mag_linear;
  if (filter_lod_dependent) {
    const bool is_minifying = lod > 0.0f;
    xy_linear = is_minifying ? min_linear : mag_linear;
    z_linear = is_minifying ? vol_min_linear : vol_mag_linear;
  }

  // The levels between the minimum and the maximum mip level.
  const u32 mip_min_level = fetch.mip_min_level;
  const u32 mip_max_level = std::max(static_cast<u32>(fetch.mip_max_level), mip_min_level);
  u32 level_0 = mip_min_level;
  bool has_level_1 = false;
  u32 level_1 = 0;
  f32 level_1_weight = 0.0f;
  if (instr.mip_filter != TextureFilter::kBaseMap) {
    const f32 lod_clamped =
        NClamp(lod, static_cast<f32>(mip_min_level), static_cast<f32>(mip_max_level));
    const u32 level_nearest = static_cast<u32>(std::floor(lod_clamped + 0.5f));
    if (instr.mip_filter == TextureFilter::kPoint) {
      level_0 = level_nearest;
    } else {
      const f32 lod_floor = std::floor(lod_clamped);
      const u32 level_floor = static_cast<u32>(lod_floor);
      level_1_weight = lod_clamped - lod_floor;
      if (instr.mip_filter == TextureFilter::kLinear) {
        level_0 = level_floor;
      } else {
        const TextureFilter fetch_mip_filter = fetch.mip_filter;
        level_0 = fetch_mip_filter == TextureFilter::kBaseMap  ? mip_min_level
                  : fetch_mip_filter == TextureFilter::kLinear ? level_floor
                                                               : level_nearest;
        if (fetch_mip_filter != TextureFilter::kLinear) {
          level_1_weight = 0.0f;
        }
      }
      level_1 = std::min(level_0 + 1, mip_max_level);
      has_level_1 = true;
    }
  }

  // The border share of a level in 1/256 of the 0xFF of the lanes.
  const xenos::ClampMode clamp_modes[3] = {fetch.clamp_x, fetch.clamp_y, fetch.clamp_z};
  auto level_border = [&](u32 level, u32& lane_0, u32& lanes_1_3) {
    bool taps_inside[3][2] = {};
    u32 tap_1_weights[3] = {};
    u32 axis_inside[3] = {};
    for (u32 i = 0; i < axis_count; ++i) {
      u32 axis_size = std::max(size[i] >> level, u32{1});
      if (i == 2 && !data_is_3d) {
        axis_size = size[i];
      }
      const u32 clamp_mode = static_cast<u32>(clamp_modes[i]);
      // Modes 5 and 7.
      const bool clamp_mirror_once = (clamp_mode & 0b101) == 0b101;
      const bool linear = i == 2 ? z_linear : xy_linear;

      // The texel coordinate in 1/64 truncated toward zero, a normalized one first truncated to 24
      // fraction bits and multiplied by the size exactly.
      const i32 coordinate_24 =
          static_cast<i32>(NClamp(instr.coordinates[i], -1.5f, 1.5f) * static_cast<f32>(1 << 24));
      const u64 texel_product = u64{static_cast<u32>(std::abs(coordinate_24))} * axis_size;
      i32 texel_64 = static_cast<i32>(static_cast<u32>(texel_product >> 18));
      if (coordinate_24 < 0) {
        texel_64 = -texel_64;
      }
      // The mirror once modes take an unnormalized coordinate as normalized.
      if (instr.unnormalized_coordinates && !clamp_mirror_once) {
        texel_64 = static_cast<i32>(NClamp(instr.coordinates[i], -1.5f * static_cast<f32>(1 << 24),
                                           1.5f * static_cast<f32>(1 << 24)) *
                                    64.0f);
      }
      if (instr.offsets[i] != 0.0f) {
        texel_64 += static_cast<i32>(instr.offsets[i] * 64.0f);
      }

      // The halfway modes clamp the coordinate to [0, size], mode 5 its magnitude.
      const i32 size_64 = static_cast<i32>(axis_size << 6);
      if (clamp_mode == 4) {
        texel_64 = std::clamp(texel_64, 0, size_64);
      } else if (clamp_mode == 5) {
        texel_64 = std::min(std::abs(texel_64), size_64);
      }
      const i32 tap_0_64 = linear ? texel_64 - 32 : texel_64;
      tap_1_weights[i] = linear ? static_cast<u32>(tap_0_64) & 63 : 0;
      const i32 tap_0 = tap_0_64 >> 6;
      // Point sampling in the halfway modes clamps to the edge.
      const bool clamp_uses_border = clamp_mode >= 6 || (linear && clamp_mode >= 4);
      for (u32 j = 0; j < 2; ++j) {
        i32 tap = tap_0 + static_cast<i32>(j);
        // Mirroring takes -t - 1 for t < 0.
        if (clamp_mirror_once) {
          tap ^= tap >> 31;
        }
        taps_inside[i][j] = !(clamp_uses_border && static_cast<u32>(tap) >= axis_size);
      }
      // The weight of the taps inside, in 1/64.
      axis_inside[i] = (taps_inside[i][0] ? 64 - tap_1_weights[i] : 0) +
                       (taps_inside[i][1] ? tap_1_weights[i] : 0);
    }

    // 255 times the XY border share in 1/4096, floored to 4 fraction bits in lane 0 and to 8 in
    // lanes 1 to 3.
    const u32 inside_xy = axis_inside[0] * (axis_count > 1 ? axis_inside[1] : 64);
    const u32 border_xy_255 = (4096 - inside_xy) * 255;
    lane_0 = (border_xy_255 >> 8) << 4;
    lanes_1_3 = border_xy_255 >> 4;
    if (axis_count > 2) {
      // Z blends the XY shares of the layers and the border, floored to 8 fraction bits.
      auto blend_z = [&](u32 lane) {
        const u32 tap_0_value = taps_inside[2][0] ? lane : u32{255} << 8;
        const u32 tap_1_value = taps_inside[2][1] ? lane : u32{255} << 8;
        return (tap_0_value * (64 - tap_1_weights[2]) + tap_1_value * tap_1_weights[2]) >> 6;
      };
      lane_0 = blend_z(lane_0);
      lanes_1_3 = blend_z(lanes_1_3);
    }
  };
  u32 lane_0 = 0, lanes_1_3 = 0;
  level_border(level_0, lane_0, lanes_1_3);
  if (has_level_1) {
    u32 level_1_lane_0 = 0, level_1_lanes_1_3 = 0;
    level_border(level_1, level_1_lane_0, level_1_lanes_1_3);
    // GLSL.std.450 FMix: x * (1 - a) + y * a.
    auto blend_levels = [&](u32 lane, u32 level_1_lane) {
      const f32 first = static_cast<f32>(lane) * (1.0f - level_1_weight);
      const f32 second = static_cast<f32>(level_1_lane) * level_1_weight;
      return static_cast<u32>(first + second);
    };
    lane_0 = blend_levels(lane_0, level_1_lane_0);
    lanes_1_3 = blend_levels(lanes_1_3, level_1_lanes_1_3);
  }

  const f32 lanes_1_3_float = TextureBorderColorFracLaneToFloat(lanes_1_3);
  return {TextureBorderColorFracLaneToFloat(lane_0), lanes_1_3_float, lanes_1_3_float,
          lanes_1_3_float};
}

}  // namespace rex::gpu
