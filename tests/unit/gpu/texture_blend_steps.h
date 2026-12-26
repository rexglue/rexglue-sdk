/**
 * @file        tests/unit/gpu/texture_blend_steps.h
 * @brief       A fetch of one mip level by the shader code steps on the CPU.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <span>

#include <rex/types.h>

#include "cpu_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_format_row.h"

namespace rex::test {

using TapBlender = gpu::fetch::TapBlendCodeEmitter<CPUCodeEmitter>;

/** The two taps of a linear fetch along one axis. */
struct LinearAxisTaps {
  gpu::fetch::TapIndexCodeEmitter<CPUCodeEmitter>::TapTexel first;
  gpu::fetch::TapIndexCodeEmitter<CPUCodeEmitter>::TapTexel second;
  /** The weights of the taps in 64ths. */
  u32 first_weight = 0;
  u32 second_weight = 0;
};

/** The two taps of a linear fetch at the float32 bits of a coordinate. */
inline LinearAxisTaps GetLinearAxisTaps(CPUCodeEmitter& e, u32 bits, u32 size, u32 clamp_mode,
                                        bool is_unnormalized) {
  gpu::fetch::TexelCoordinateCodeEmitter coordinates(e);
  gpu::fetch::TapIndexCodeEmitter indices(e);
  const auto coordinate = coordinates.Coordinate(bits, size, clamp_mode, is_unnormalized);
  const auto taps = coordinates.LinearTaps(coordinate, size, clamp_mode);
  return {indices.Index(taps.first, size, clamp_mode, true),
          indices.Index(taps.second, size, clamp_mode, true), taps.first_weight,
          taps.second_weight};
}

/**
 * The four components of a fetch of one mip level, before the exponent bias and the swizzle.
 *
 * @param layers The taps of one layer, or of the two layers of a blend.
 * @param layer_weights The weight of each layer in 64ths.
 * @param positions The result of TexelDecodeCodeEmitter::PositionOffset for each tap, or the texel
 *     of the tap in its block.
 */
inline std::array<u32, 4> BlendLayers(CPUCodeEmitter& e, const gpu::fetch::TextureFormatRow& row,
                                      std::span<const TapBlender::Taps> layers,
                                      std::span<const u32> layer_weights,
                                      std::span<const u32, 4> positions,
                                      std::span<const u32, 4> signs, u32 number_mode,
                                      u32 border_color, u32 force_alpha) {
  TapBlender blender(e);
  TapBlender::Decoder decoder(e);
  gpu::fetch::LevelBlendCodeEmitter levels(e);
  std::array<TapBlender::ChannelField, 4> fields;
  for (size_t i = 0; i < fields.size(); ++i) {
    const gpu::fetch::TextureFormatChannel& channel = row.components[i];
    fields[i] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  const gpu::fetch::TextureDecodeClass level_class = TapBlender::GetLevelClass(row.decode_class);
  const gpu::fetch::LevelBlendRule rule = TapBlender::GetLevelRule(row.decode_class);
  const u32 gamma_curve = static_cast<u32>(row.gamma_curve);
  const auto lanes = blender.GetLanes(level_class, fields, signs, border_color, force_alpha);
  std::array<u32, 4> result;
  for (u32 component = 0; component < 4; ++component) {
    std::array<u32, 4> offsets;
    for (size_t tap = 0; tap < offsets.size(); ++tap) {
      offsets[tap] = decoder.GetComponentOffset(row.decode_class, component, positions[tap]);
    }
    const auto source = blender.GetSource(component, row.sign_components[component], fields, signs);
    const u32 is_blended = layers.size() > 1 ? 1 : 0;
    std::array<u32, 4> sums = {};
    for (size_t layer = 0; layer < layers.size(); ++layer) {
      const TapBlender::Taps& taps = layers[layer];
      std::array<u32, 4> channels = {};
      if (rule == gpu::fetch::LevelBlendRule::kLane) {
        channels = blender.GetChannels(row.decode_class, taps, offsets, fields[component]);
      }
      const auto operands =
          blender.LevelComponent(level_class, taps, channels, offsets, fields[component],
                                 gamma_curve, component, source, lanes, number_mode);
      const std::array<u32, 4> bytes =
          levels.Bytes(operands.words, taps.weights, operands.is_signed);
      sums = levels.AddLevel(sums, bytes, operands.bits, {64, 0, 0},
                             {layer_weights[layer], is_blended});
    }
    result[component] =
        blender.LevelResult(rule, static_cast<u32>(row.decode_class), sums, fields[component],
                            gamma_curve, source, lanes, is_blended, number_mode);
  }
  return result;
}

/** The four components of a fetch of one layer of one mip level. */
inline std::array<u32, 4> BlendTaps(CPUCodeEmitter& e, const gpu::fetch::TextureFormatRow& row,
                                    const TapBlender::Taps& taps, std::span<const u32, 4> positions,
                                    std::span<const u32, 4> signs, u32 number_mode,
                                    u32 border_color = 0, u32 force_alpha = 0) {
  constexpr u32 kFullWeight = 64;
  return BlendLayers(e, row, {&taps, 1}, {&kFullWeight, 1}, positions, signs, number_mode,
                     border_color, force_alpha);
}

/** The four components of a point fetch, before the exponent bias and the swizzle. */
inline std::array<u32, 4> DecodeTexel(CPUCodeEmitter& e, const gpu::fetch::TextureFormatRow& row,
                                      const std::array<u32, 4>& words, u32 position,
                                      std::span<const u32, 4> signs, u32 number_mode,
                                      u32 is_border = 0, u32 border_color = 0,
                                      u32 force_alpha = 0) {
  const TapBlender::Taps taps = {
      {words, words, words, words}, {is_border, is_border, is_border, is_border}, {4096, 0, 0, 0}};
  const std::array<u32, 4> positions = {position, position, position, position};
  return BlendTaps(e, row, taps, positions, signs, number_mode, border_color, force_alpha);
}

}  // namespace rex::test
