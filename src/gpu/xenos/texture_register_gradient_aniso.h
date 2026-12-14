/**
 * @file        gpu/xenos/texture_register_gradient_aniso.h
 * @brief       Anisotropic taps of a 2D texture fetch with register gradients, on the CPU.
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
#include <bit>
#include <cmath>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/** The steps the anisotropic LOD is rounded down to before the LOD biases, per octave. */
constexpr f32 kRegisterGradientAnisoLODSteps = 64.0f;
/** The shortest footprint axis, in texels. */
constexpr f32 kRegisterGradientAnisoLengthMin = 1.0f / 65536.0f;
/** aniso_bias of fetch constant word 5, unsigned, in octaves per step. */
constexpr u32 kRegisterGradientAnisoBiasShift = 5;
constexpr u32 kRegisterGradientAnisoBiasBits = 4;
constexpr f32 kRegisterGradientAnisoBiasScale = 1.0f / 8.0f;
/** mag_aniso_walk and min_aniso_walk of fetch constant word 4. */
constexpr u32 kRegisterGradientAnisoMagWalkShift = 10;
constexpr u32 kRegisterGradientAnisoMinWalkShift = 11;

/** A positive float rounded up to a power of two, at least kRegisterGradientAnisoLengthMin. */
inline f32 RegisterGradientAnisoPow2Ceil(f32 value) {
  u32 bits = std::bit_cast<u32>(std::max(value, kRegisterGradientAnisoLengthMin));
  u32 exponent_bits = bits & UINT32_C(0x7F800000);
  if (bits & UINT32_C(0x007FFFFF)) {
    exponent_bits += UINT32_C(0x00800000);
  }
  return std::bit_cast<f32>(exponent_bits);
}

/** The inputs of a 2D tfetch with UseRegisterGradients and a computed LOD, besides its constant. */
struct RegisterGradientAnisoFetch {
  /** kUseFetchConst takes the anisotropy of the fetch constant. */
  xenos::AnisoFilter aniso_filter = xenos::AnisoFilter::kUseFetchConst;
  /** As setGradientH and setGradientV set them, in the units of normalized coordinates. */
  std::array<f32, 2> gradient_h = {};
  std::array<f32, 2> gradient_v = {};
  /** Added to the LOD bias of the fetch constant, in this order. */
  f32 register_lod = 0.0f;
  f32 lod_bias = 0.0f;
};

/** The taps of the fetch, averaged with equal weights. */
struct RegisterGradientAnisoTaps {
  u32 tap_count = 1;
  /** The explicit LOD of every tap. */
  f32 lod = 0.0f;
  /** The longer register gradient. */
  std::array<f32, 2> major_axis = {};
  /** The part of the major axis the taps cover. */
  f32 walk_fraction = 0.0f;

  /** The offset of a tap from the coordinates, centered on its share of the covered part. */
  std::array<f32, 2> TapOffset(u32 index) const {
    f32 tap_count_rcp = 1.0f / static_cast<f32>(tap_count);
    f32 center = (static_cast<f32>(index) + 0.5f) * tap_count_rcp;
    f32 offset = (center - 0.5f) * walk_fraction;
    return {major_axis[0] * offset, major_axis[1] * offset};
  }
};

/**
 * The taps of a 2D fetch with register gradients. The major axis is the longer gradient in texels
 * and the minor axis the height of their parallelogram over it. The LOD is log2(major) -
 * log2(anisotropy), at least log2(minor) plus the aniso_bias unless that is above log2(major),
 * rounded down to 1/64, plus the LOD biases. The gradient exponent biases are not applied. With
 * the aniso walk bit of the LOD set, mag at an LOD of at most 0 and min above, the tap count is the
 * axis ratio rounded up to a power of two, at most the anisotropy and the major axis rounded up to
 * a power of two, and the taps cover min(major, 2 * (major - minor) rounded up to a power of two)
 * of the major axis. Otherwise one tap is taken at the coordinates.
 */
inline RegisterGradientAnisoTaps GetRegisterGradientAnisoTaps(
    const xenos::TextureFetch& fetch, const RegisterGradientAnisoFetch& instr) {
  xenos::AnisoFilter aniso_filter = instr.aniso_filter == xenos::AnisoFilter::kUseFetchConst
                                        ? fetch.aniso_filter
                                        : instr.aniso_filter;
  // Disabled and 1:1 take one tap, up to 16:1.
  u32 aniso =
      std::clamp(static_cast<u32>(aniso_filter), static_cast<u32>(xenos::AnisoFilter::kMax11),
                 static_cast<u32>(xenos::AnisoFilter::kMax161));
  f32 max_tap_count_log2 = static_cast<f32>(aniso - 1);
  f32 max_tap_count = static_cast<f32>(UINT32_C(1) << (aniso - 1));

  f32 size[2] = {static_cast<f32>(fetch.size_2d.width + 1),
                 static_cast<f32>(fetch.size_2d.height + 1)};
  f32 texel_gradients[2][2];
  f32 gradient_lengths[2];
  for (u32 i = 0; i < 2; ++i) {
    const std::array<f32, 2>& gradient = i ? instr.gradient_v : instr.gradient_h;
    for (u32 j = 0; j < 2; ++j) {
      texel_gradients[i][j] = gradient[j] * size[j];
    }
    f32 square_x = texel_gradients[i][0] * texel_gradients[i][0];
    f32 square_y = texel_gradients[i][1] * texel_gradients[i][1];
    gradient_lengths[i] = std::sqrt(square_x + square_y);
  }

  RegisterGradientAnisoTaps taps;
  taps.major_axis =
      gradient_lengths[0] >= gradient_lengths[1] ? instr.gradient_h : instr.gradient_v;
  f32 major_length =
      std::max(std::max(gradient_lengths[0], kRegisterGradientAnisoLengthMin), gradient_lengths[1]);
  f32 cross_hv = texel_gradients[0][0] * texel_gradients[1][1];
  f32 cross_vh = texel_gradients[0][1] * texel_gradients[1][0];
  f32 minor_length =
      std::max(std::abs(cross_hv - cross_vh) / major_length, kRegisterGradientAnisoLengthMin);

  f32 aniso_bias = static_cast<f32>((fetch.dword_5 >> kRegisterGradientAnisoBiasShift) &
                                    ((UINT32_C(1) << kRegisterGradientAnisoBiasBits) - 1)) *
                   kRegisterGradientAnisoBiasScale;
  f32 major_log2 = std::log2(major_length);
  f32 aniso_lod = std::max(major_log2 - max_tap_count_log2,
                           std::min(major_log2, std::log2(minor_length) + aniso_bias));
  f32 lod_bias = static_cast<f32>(fetch.lod_bias) * (1.0f / 32.0f);
  lod_bias = instr.register_lod + lod_bias;
  lod_bias = lod_bias + instr.lod_bias;
  taps.lod =
      std::floor(aniso_lod * kRegisterGradientAnisoLODSteps) / kRegisterGradientAnisoLODSteps +
      lod_bias;

  f32 walk_tap_count =
      std::min(std::max(std::min(RegisterGradientAnisoPow2Ceil(major_length / minor_length),
                                 RegisterGradientAnisoPow2Ceil(major_length)),
                        1.0f),
               max_tap_count);
  u32 walk_shift =
      taps.lod > 0.0f ? kRegisterGradientAnisoMinWalkShift : kRegisterGradientAnisoMagWalkShift;
  if ((fetch.dword_4 >> walk_shift) & 1) {
    taps.tap_count = static_cast<u32>(walk_tap_count);
  }
  taps.walk_fraction = std::min(
      2.0f * RegisterGradientAnisoPow2Ceil(major_length - minor_length) / major_length, 1.0f);
  return taps;
}

}  // namespace rex::gpu
