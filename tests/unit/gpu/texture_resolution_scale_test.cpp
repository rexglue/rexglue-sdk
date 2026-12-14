/**
 * @file        tests/unit/gpu/texture_resolution_scale_test.cpp
 * @brief       Texture fetch offsets and getWeights of draw resolution scaled textures.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cmath>

#include <rex/types.h>

#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_resolution_scale.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;

constexpr f32 kEpsilon = rex::gpu::kTextureCoordinateRoundingOffset;
constexpr u32 kScale = 2;
constexpr f32 kGuestSize = 4.0f;
/** A row of a 4 texel texture resolved at 2x. */
constexpr std::array<f32, 8> kHostTexels = {0.0f, 8.0f, 16.0f, 64.0f, 32.0f, 24.0f, 40.0f, 48.0f};

f32 HostTexel(i32 index) {
  return kHostTexels[static_cast<size_t>(std::clamp(index, 0, 7))];
}

/**
 * The XDK's manual bilinear filter of shadow maps on one axis: point fetches at offsets -0.5 and
 * 0.5 blended by getWeights, with the translators' rounding offset in both.
 */
f32 ManualBilinear(f32 coordinate, u32 offset_scale, u32 weight_scale) {
  const f32 left = HostTexel(rex::gpu::GetTexturePointSampledHostTexel(
      coordinate, kGuestSize, -0.5f + kEpsilon, kScale, offset_scale));
  const f32 right = HostTexel(rex::gpu::GetTexturePointSampledHostTexel(
      coordinate, kGuestSize, 0.5f + kEpsilon, kScale, offset_scale));
  const f32 weight =
      rex::gpu::GetTextureWeight(coordinate, kGuestSize, -0.5f + kEpsilon, weight_scale);
  return left + (right - left) * weight;
}

/** The host's bilinear filter of the resolved texture at the same rounding offset. */
f32 HostBilinear(f32 coordinate) {
  const f32 position = coordinate * (kGuestSize * kScale) + (-0.5f + kEpsilon);
  const f32 index = std::floor(position);
  const f32 fraction = position - index;
  const f32 left = HostTexel(static_cast<i32>(index));
  const f32 right = HostTexel(static_cast<i32>(index) + 1);
  return left + (right - left) * fraction;
}

}  // namespace

REX_TEST_CASE("Texture offsets follow the resolution scale only with the setting",
              "[gpu][texture][resolution_scale]") {
  using rex::gpu::GetTextureResolutionScaleAxes;
  CHECK(GetTextureResolutionScaleAxes(true, 1, 1) == 0b00);
  CHECK(GetTextureResolutionScaleAxes(true, 2, 1) == 0b01);
  CHECK(GetTextureResolutionScaleAxes(true, 1, 3) == 0b10);
  CHECK(GetTextureResolutionScaleAxes(true, 3, 2) == 0b11);
  CHECK(GetTextureResolutionScaleAxes(false, 3, 2) == 0b00);
}

REX_TEST_CASE("Host texel offsets need getWeights between host texels at 2x",
              "[gpu][texture][resolution_scale]") {
  // Coordinates at a quarter and three quarters of each host texel.
  for (u32 i = 0; i < 16; ++i) {
    const f32 coordinate = (static_cast<f32>(i) * 0.5f + 0.25f) / (kGuestSize * kScale);
    CAPTURE(i);
    // Offsets and weights in host texels filter the resolved texture as the host does.
    CHECK(ManualBilinear(coordinate, kScale, kScale) == HostBilinear(coordinate));
  }
  // Weights between guest texels with offsets in host texels blend the wrong pair: past the first
  // host texel of a guest texel, the fetches move on while the weight keeps rising.
  const f32 coordinate = 3.75f / (kGuestSize * kScale);
  CHECK(HostBilinear(coordinate) == 64.0f + (32.0f - 64.0f) * (0.25f + kEpsilon));
  CHECK(ManualBilinear(coordinate, kScale, 1) == 64.0f + (32.0f - 64.0f) * (0.375f + kEpsilon));
  // Offsets in guest texels fetch the host texels around the one sampled, 2 and 4.
  CHECK(ManualBilinear(coordinate, 1, 1) == 16.0f + (32.0f - 16.0f) * (0.375f + kEpsilon));
}
