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
#include <bit>
#include <cmath>

#include <rex/types.h>

#include "cpu_code_emitter.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_resolution_scale.h"
#include "xenos/shader/texture_coordinate_code.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;

constexpr f32 kEpsilon = rex::gpu::kTextureCoordinateRoundingOffset;
constexpr u32 kScale = 2;
constexpr f32 kGuestSize = 4.0f;
constexpr u32 kClampToEdge = 2;
/** A row of a 4 texel texture resolved at 2x. */
constexpr std::array<f32, 8> kHostTexels = {0.0f, 8.0f, 16.0f, 64.0f, 32.0f, 24.0f, 40.0f, 48.0f};

/**
 * The host texel a point sampled fetch at a normalized coordinate picks on an axis of a texture
 * scaled by the axis scale, with the offset in guest texels divided by the scale when in host
 * texels, as the translators add it.
 *
 * @param offset_scale The axis scale when offsets are in host texels, 1 otherwise.
 */
i32 GetTexturePointSampledHostTexel(f32 coordinate, f32 guest_size, f32 offset, u32 axis_scale,
                                    u32 offset_scale) {
  const f32 offset_guest = offset * (1.0f / static_cast<f32>(offset_scale));
  const f32 coordinate_offset = coordinate + offset_guest / guest_size;
  const f32 host_texel = coordinate_offset * (guest_size * static_cast<f32>(axis_scale));
  return static_cast<i32>(std::floor(host_texel));
}

/**
 * getWeights at a normalized coordinate on an axis of a texture scaled by the axis scale, with the
 * size in host texels when weights are between them.
 *
 * @param weight_scale The axis scale when weights are between host texels, 1 otherwise.
 */
f32 GetTextureWeight(f32 coordinate, f32 guest_size, u32 weight_scale) {
  rex::test::CPUCodeEmitter emitter;
  rex::gpu::fetch::TexelCoordinateCodeEmitter coordinates(emitter);
  const u32 size = static_cast<u32>(guest_size) * weight_scale;
  const auto texel_coordinate =
      coordinates.Coordinate(std::bit_cast<u32>(coordinate), size, kClampToEdge, false);
  const u32 weight = coordinates.LinearWeight(texel_coordinate, size, kClampToEdge);
  return static_cast<f32>(weight) / 64.0f;
}

f32 HostTexel(i32 index) {
  return kHostTexels[static_cast<size_t>(std::clamp(index, 0, 7))];
}

/**
 * The XDK's manual bilinear filter of shadow maps on one axis: point fetches at offsets -0.5 and
 * 0.5 with the rounding offset of the translators, blended by getWeights.
 */
f32 ManualBilinear(f32 coordinate, u32 offset_scale, u32 weight_scale) {
  const f32 left = HostTexel(GetTexturePointSampledHostTexel(
      coordinate, kGuestSize, -0.5f + kEpsilon, kScale, offset_scale));
  const f32 right = HostTexel(GetTexturePointSampledHostTexel(
      coordinate, kGuestSize, 0.5f + kEpsilon, kScale, offset_scale));
  const f32 weight = GetTextureWeight(coordinate, kGuestSize, weight_scale);
  return left + (right - left) * weight;
}

/**
 * The host's bilinear filter of the resolved texture at the same rounding offset, with the weights
 * cut to 8 bits.
 */
f32 HostBilinear(f32 coordinate) {
  const f32 position = coordinate * (kGuestSize * kScale) + (-0.5f + kEpsilon);
  const f32 index = std::floor(position);
  const f32 fraction = std::floor((position - index) * 256.0f) / 256.0f;
  const f32 left = HostTexel(static_cast<i32>(index));
  const f32 right = HostTexel(static_cast<i32>(index) + 1);
  return left + (right - left) * fraction;
}

}  // namespace

REX_TEST_CASE("Texture offsets follow the resolution scale only with the setting", "[gpu]") {
  using rex::gpu::GetTextureResolutionScaleAxes;
  CHECK(GetTextureResolutionScaleAxes(true, 1, 1) == 0b00);
  CHECK(GetTextureResolutionScaleAxes(true, 2, 1) == 0b01);
  CHECK(GetTextureResolutionScaleAxes(true, 1, 3) == 0b10);
  CHECK(GetTextureResolutionScaleAxes(true, 3, 2) == 0b11);
  CHECK(GetTextureResolutionScaleAxes(false, 3, 2) == 0b00);
}

REX_TEST_CASE("Host texel offsets need getWeights between host texels at 2x", "[gpu]") {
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
  CHECK(HostBilinear(coordinate) == 64.0f + (32.0f - 64.0f) * 0.25f);
  CHECK(ManualBilinear(coordinate, kScale, 1) == 64.0f + (32.0f - 64.0f) * 0.375f);
  // Offsets in guest texels fetch the host texels around the one sampled, 2 and 4.
  CHECK(ManualBilinear(coordinate, 1, 1) == 16.0f + (32.0f - 16.0f) * 0.375f);
}
