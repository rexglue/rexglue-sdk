/**
 * @file        tests/unit/gpu/texture_rule_cases.h
 * @brief       Cases of the console texture fetch rules that each host translator draws.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/ucode.h>

#include "console_records.h"
#include "cube_records.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/texture_border_color.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "lod_records.h"
#include "ucode_corpus.h"
#include "xenos/shader/texture_border_code.h"

namespace rex::test::texture_rules {

using Float4 = std::array<rex::f32, 4>;

/** mov dest, c<constant>. */
inline ucode_corpus_detail::Instruction LoadConstant(rex::u32 dest, rex::u32 constant) {
  return ucode_corpus_detail::Alu(rex::xenos::ucode::AluVectorOpcode::kMax, dest, false, 0b1111,
                                  {constant, false}, {constant, false}, {0, true});
}

struct FetchOptions {
  rex::xenos::ucode::FetchOpcode opcode = rex::xenos::ucode::FetchOpcode::kTextureFetch;
  rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D;
  rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter min_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter mip_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter vol_mag_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter vol_min_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::AnisoFilter aniso_filter = rex::xenos::AnisoFilter::kUseFetchConst;
  bool unnormalized = false;
  bool use_computed_lod = true;
  bool use_register_gradients = false;
  bool use_register_lod = false;
  /** In 1/2 texel steps, for every axis. */
  rex::i32 offset = 0;
  /** Added to offset, one for each axis. */
  std::array<rex::i32, 3> axis_offsets = {};
};

/** A fetch of r1 from r0 with tf0. */
inline ucode_corpus_detail::Instruction Fetch(const FetchOptions& options) {
  using rex::u32;
  const auto filter_bits = [](rex::xenos::TextureFilter filter) {
    return static_cast<u32>(std::to_underlying(filter));
  };
  ucode_corpus_detail::Instruction fetch = ucode_corpus_detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) | std::to_underlying(options.opcode) |
                   (u32{options.unnormalized} << 25);
  fetch.words[1] =
      (fetch.words[1] & ~((u32{0b1111} << 24) | (u32{0b11} << 28) | (0b111'111'111 << 12))) |
      (filter_bits(options.mag_filter) << 12) | (filter_bits(options.min_filter) << 14) |
      (filter_bits(options.mip_filter) << 16) |
      (static_cast<u32>(std::to_underlying(options.aniso_filter)) << 18) |
      (filter_bits(options.vol_mag_filter) << 24) | (filter_bits(options.vol_min_filter) << 26) |
      (u32{options.use_computed_lod} << 28) | (u32{options.use_register_lod} << 29);
  const auto get_offset = [&](u32 axis) {
    return static_cast<u32>(options.offset + options.axis_offsets[axis]) & 0b11111;
  };
  fetch.words[2] = u32{options.use_register_gradients} |
                   (std::to_underlying(rex::xenos::SampleLocation::kCenter) << 1) |
                   (std::to_underlying(options.dimension) << 14) | (get_offset(0) << 16) |
                   (get_offset(1) << 21) | (get_offset(2) << 26);
  return fetch;
}

/** setGradientH or setGradientV from a register. */
inline ucode_corpus_detail::Instruction SetGradients(rex::xenos::ucode::FetchOpcode opcode,
                                                     rex::u32 source) {
  ucode_corpus_detail::Instruction instruction = ucode_corpus_detail::TextureFetch2D(0, source, 0);
  instruction.words[0] = (instruction.words[0] & ~rex::u32{0b11111}) | std::to_underlying(opcode);
  instruction.words[1] = (instruction.words[1] & ~rex::u32{0xFFF}) | 0b111'111'111'111;
  return instruction;
}

/** setTexLOD from a register. */
inline ucode_corpus_detail::Instruction SetTextureLOD(rex::u32 source) {
  return SetGradients(rex::xenos::ucode::FetchOpcode::kSetTextureLOD, source);
}

inline rex::xenos::TextureFetch MakeFetch(rex::u32 width, rex::u32 height) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.swizzle = 0b011'010'001'000;
  fetch.clamp_x = rex::xenos::ClampMode::kClampToEdge;
  fetch.clamp_y = rex::xenos::ClampMode::kClampToEdge;
  return fetch;
}

inline std::vector<rex::u32> AssembleFetch(const FetchOptions& options) {
  return ucode_corpus_detail::AssembleExecs(
      {LoadConstant(0, 0), Fetch(options),
       ucode_corpus_detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0),
                                   1)});
}

struct TextureRuleTexture {
  rex::u32 width = 1;
  rex::u32 height = 1;
  rex::u32 layer_count = 1;
  rex::u32 mip_count = 1;
  bool linear = false;
  bool linear_mips = false;
  /** The minification filter, when it differs from linear. */
  std::optional<bool> linear_min;
  rex::f32 min_lod = 0.0f;
  std::optional<rex::f32> max_lod;
  bool point_sampled = false;
  bool swaps_components = false;
  /** The depth of a 3D texture, whose texels take the slice in layer. */
  std::optional<rex::u32> depth;
  rex::xenos::ClampMode clamp_x = rex::xenos::ClampMode::kClampToEdge;
  rex::xenos::ClampMode clamp_y = rex::xenos::ClampMode::kClampToEdge;
  Float4 border_color = {};
  std::function<Float4(rex::u32 mip, rex::u32 x, rex::u32 y, rex::u32 layer)> texel;
};

template <typename Draw>
struct TextureRuleGroup {
  std::vector<rex::u32> ucode;
  std::vector<Draw> draws;
  std::vector<Float4> expected;
  std::vector<std::string> labels;
  std::optional<TextureRuleTexture> texture;
  std::optional<rex::f32> tolerance;
};

template <typename Draw>
void CheckTextureRuleResults(const TextureRuleGroup<Draw>& group,
                             const std::vector<Float4>& results) {
  REQUIRE(results.size() == group.draws.size());
  for (size_t i = 0; i < results.size(); ++i) {
    CAPTURE(group.labels[i], group.expected[i], results[i]);
    for (size_t j = 0; j < 4; ++j) {
      CAPTURE(j);
      if (!group.tolerance) {
        CHECK(std::bit_cast<rex::u32>(results[i][j]) ==
              std::bit_cast<rex::u32>(group.expected[i][j]));
      } else if (*group.tolerance == 0.0f) {
        CHECK(results[i][j] == group.expected[i][j]);
      } else {
        CHECK(std::abs(results[i][j] - group.expected[i][j]) < *group.tolerance);
      }
    }
  }
}

inline Float4 GetRecordValue(std::span<const rex::u32> record, size_t first) {
  return {std::bit_cast<rex::f32>(record[first]), std::bit_cast<rex::f32>(record[first + 1]),
          std::bit_cast<rex::f32>(record[first + 2]), std::bit_cast<rex::f32>(record[first + 3])};
}

inline Float4 UnpackTexel(rex::u32 word) {
  Float4 texel;
  for (rex::u32 i = 0; i < 4; ++i) {
    texel[i] = static_cast<rex::f32>((word >> (8 * i)) & 0xFF) / 255.0f;
  }
  return texel;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeCubeOffsetZGroups() {
  using rex::f32;
  using rex::i32;
  using rex::u32;
  const std::vector<CubeZOffsetRecord> records = ReadCubeZOffsetRecords();
  constexpr u32 kSize = kCubeZOffsetSize;
  TextureRuleTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.layer_count = kCubeFaceCount;
  texture.texel = [](u32, u32 x, u32 y, u32 face) {
    return UnpackTexel(GetCubeEdgeTexel(face, x, y, kSize, kCubeZOffsetValue));
  };
  // The records that one shader fetches, by the offset.
  std::map<i32, std::vector<size_t>> offsets;
  for (size_t i = 0; i < records.size(); ++i) {
    offsets[static_cast<i32>(records[i].offset_z)].push_back(i);
  }
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const auto& [offset_z, indices] : offsets) {
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    FetchOptions fetch;
    fetch.dimension = rex::xenos::FetchOpDimension::kCube;
    fetch.use_computed_lod = false;
    fetch.axis_offsets = {0, 0, offset_z};
    group.ucode = AssembleFetch(fetch);
    group.texture = texture;
    // A point fetch reads one texel code. The console holds it in fewer bits than a float.
    group.tolerance = 1.0f / 4096.0f;
    for (const size_t index : indices) {
      const CubeZOffsetRecord& record = records[index];
      Draw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = rex::xenos::DataDimension::kCube;
      for (u32 i = 0; i < 3; ++i) {
        draw.constants[0][i] = std::bit_cast<f32>(record.coordinate[i]);
      }
      group.draws.push_back(draw);
      group.expected.push_back(GetRecordValue(record.result, 0));
      group.labels.push_back(std::format("offset_z {}, record {}", offset_z, index));
    }
  }
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeCubeRegisterGradientGroups() {
  using rex::f32;
  using rex::u32;
  namespace corpus = ucode_corpus_detail;
  namespace ucode = rex::xenos::ucode;
  const std::vector<CubeGradientRecord> records = ReadCubeGradientRecords();
  constexpr u32 kSize = kCubeGradientSize;
  TextureRuleTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.layer_count = kCubeFaceCount;
  texture.mip_count = kCubeGradientLevelCount;
  texture.texel = [levels = ReadCubeGradientLevels()](u32 mip, u32 x, u32 y, u32 face) {
    const u32 size = kSize >> mip;
    return UnpackTexel(levels[mip][(size_t{face} * size + y) * size + x]);
  };
  // The console computes the level of these records as 3.547 and 5.516, where the exact values are
  // 3.490 and 5.438, and a point filter between levels rounds each pair to two different levels.
  constexpr std::array<size_t, 8> kOtherLevelRecords = {13, 25, 44, 56, 131, 143, 162, 174};
  // The records that one shader and sampler fetch, by the filters and the clamp mode. The records
  // of op 1 are getCompTexLOD, which the translators refuse with register gradients.
  std::map<std::array<u32, 3>, std::vector<size_t>> samplers;
  for (size_t i = 0; i < records.size(); ++i) {
    const CubeGradientRecord& record = records[i];
    if (!record.is_computed_level &&
        std::ranges::find(kOtherLevelRecords, i) == kOtherLevelRecords.end()) {
      samplers[{record.is_linear, record.is_mip_linear, record.clamp_mode}].push_back(i);
    }
  }
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const auto& [key, indices] : samplers) {
    const auto [linear, mip_linear, mode] = key;
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    texture.linear = linear != 0;
    texture.linear_mips = mip_linear != 0;
    texture.clamp_x = static_cast<rex::xenos::ClampMode>(mode);
    texture.clamp_y = static_cast<rex::xenos::ClampMode>(mode);
    group.texture = texture;
    // A point fetch of one level reads one texel. The console holds a position in 64ths of a texel.
    // Its level is up to 0.09 above the exact one, which changes the blend of two levels.
    group.tolerance = mip_linear ? 3.0f / 32.0f : linear ? 1.0f / 64.0f : 1.0f / 4096.0f;
    FetchOptions fetch;
    fetch.dimension = rex::xenos::FetchOpDimension::kCube;
    fetch.use_register_gradients = true;
    group.ucode = corpus::AssembleExecs(
        {LoadConstant(0, 0), LoadConstant(3, 1), LoadConstant(4, 2),
         SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
         SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4), Fetch(fetch),
         corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), 1)});
    for (const size_t index : indices) {
      const CubeGradientRecord& record = records[index];
      Draw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = rex::xenos::DataDimension::kCube;
      draw.fetch.mip_max_level = kCubeGradientLevelCount - 1;
      draw.fetch.clamp_x = static_cast<rex::xenos::ClampMode>(mode);
      draw.fetch.clamp_y = static_cast<rex::xenos::ClampMode>(mode);
      for (u32 i = 0; i < 3; ++i) {
        draw.constants[0][i] = std::bit_cast<f32>(record.coordinate[i]);
        draw.constants[1][i] = std::bit_cast<f32>(record.horizontal[i]);
        draw.constants[2][i] = std::bit_cast<f32>(record.vertical[i]);
      }
      group.draws.push_back(draw);
      group.expected.push_back(GetRecordValue(record.result, 0));
      group.labels.push_back(std::format("linear {}, mip_linear {}, mode {}, record {}", linear,
                                         mip_linear, mode, index));
    }
  }
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeCubeOffsetGroups() {
  using rex::f32;
  using rex::i32;
  using rex::u32;
  const ConsoleRecords texels = ReadConsoleRecords("T-CUBEOFFSET.texels.txt");
  REQUIRE(texels.columns == "word");
  const ConsoleRecords records = ReadConsoleRecords("T-CUBEOFFSET.txt");
  REQUIRE(records.columns == "linear,mode_x,mode_y,offset_x,offset_y,lod,s,t,face,x,y,z,w");
  constexpr u32 kSize = 4;
  TextureRuleTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.layer_count = 6;
  texture.texel = [words = texels.words](u32, u32 x, u32 y, u32 face) {
    return UnpackTexel(words[(size_t{face} * kSize + y) * kSize + x]);
  };
  // The point records of level 0, by the offsets and the clamp modes. The translators take an
  // offset in texels of level 0, the console in texels of the level that is read.
  std::map<std::array<u32, 4>, std::vector<size_t>> samplers;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[0] == 0 && record[5] == 0) {
      samplers[{record[3], record[4], record[1], record[2]}].push_back(i);
    }
  }
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const auto& [key, indices] : samplers) {
    const auto [offset_x, offset_y, mode_x, mode_y] = key;
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    texture.clamp_x = static_cast<rex::xenos::ClampMode>(mode_x);
    texture.clamp_y = static_cast<rex::xenos::ClampMode>(mode_y);
    group.texture = texture;
    // A point fetch reads one texel code. The console holds it in fewer bits than a float.
    group.tolerance = 1.0f / 4096.0f;
    FetchOptions fetch;
    fetch.dimension = rex::xenos::FetchOpDimension::kCube;
    fetch.use_computed_lod = false;
    fetch.axis_offsets = {static_cast<i32>(offset_x), static_cast<i32>(offset_y), 0};
    group.ucode = AssembleFetch(fetch);
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      Draw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = rex::xenos::DataDimension::kCube;
      draw.fetch.clamp_x = static_cast<rex::xenos::ClampMode>(mode_x);
      draw.fetch.clamp_y = static_cast<rex::xenos::ClampMode>(mode_y);
      draw.constants[0] = {std::bit_cast<f32>(record[6]), std::bit_cast<f32>(record[7]),
                           std::bit_cast<f32>(record[8]), 0.0f};
      group.draws.push_back(draw);
      group.expected.push_back(GetRecordValue(record, 9));
      group.labels.push_back(std::format("offset {} {}, mode {} {}, record {}",
                                         static_cast<i32>(offset_x), static_cast<i32>(offset_y),
                                         mode_x, mode_y, index));
    }
  }
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeBorderSignGroups() {
  using rex::f32;
  using rex::u32;
  using Sign = rex::xenos::TextureSign;
  const std::vector<u32> words = AssembleFetch(FetchOptions{});
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const Sign sign : {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
    for (u32 color = 0; color < 4; ++color) {
      for (const bool integer : {false, true}) {
        Draw draw;
        draw.fetch = MakeFetch(1, 1);
        draw.fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
        draw.fetch.clamp_x = draw.fetch.clamp_y = rex::xenos::ClampMode::kClampToBorder;
        draw.fetch.sign_x = draw.fetch.sign_y = draw.fetch.sign_z = draw.fetch.sign_w = sign;
        draw.fetch.border_color = static_cast<rex::xenos::BorderColor>(color);
        draw.fetch.num_format = integer;
        draw.constants[0] = {2.0f, 2.0f, 0.0f, 0.0f};
        // An integer point fetch reads signed components through the unsigned texture.
        const u32 twos_complement = integer && sign == Sign::kSigned ? 0b1111 : 0;
        const rex::u8 signs = rex::xenos::SwizzleSigns(draw.fetch);
        draw.texture_swizzled_signs = twos_complement ? rex::u8{0} : signs;
        draw.texture_conversion_bits =
            rex::gpu::GetTextureConversionBits(draw.fetch, signs, twos_complement);
        const Float4 border_color = rex::gpu::GetTextureBorderColor(
            draw.fetch.border_color, false,
            rex::gpu::GetTextureBorderValues(draw.fetch, signs, twos_complement));
        // The view swaps x with y and z with w, which have other bytes in colors 2 and 3.
        for (const bool is_swapped : {false, true}) {
          TextureRuleGroup<Draw>& group = groups.emplace_back();
          TextureRuleTexture texture;
          texture.point_sampled = true;
          texture.clamp_x = texture.clamp_y = rex::xenos::ClampMode::kClampToBorder;
          texture.border_color = border_color;
          texture.swaps_components = is_swapped;
          texture.texel = [](u32, u32, u32, u32) { return Float4{9.0f, 9.0f, 9.0f, 9.0f}; };
          group.ucode = words;
          group.texture = texture;
          group.tolerance = 0.0f;
          group.draws.push_back(draw);
          Float4 expected;
          for (u32 component = 0; component < 4; ++component) {
            const u32 source = is_swapped ? component ^ 1 : component;
            const u32 byte = rex::gpu::fetch::kBorderColors8[color][source];
            f32 value = std::bit_cast<f32>(rex::gpu::fetch::kBorderColorBits[color][source]);
            if (sign == Sign::kSigned || sign == Sign::kUnsignedBiased) {
              value = byte != 255 ? 0.0f : integer ? 127.0f : 1.0f;
            } else if (integer) {
              value = static_cast<f32>(byte);
            }
            expected[component] = value;
          }
          group.expected.push_back(expected);
          group.labels.push_back(std::format("sign {}, color {}, integer {}, swapped {}",
                                             static_cast<u32>(std::to_underlying(sign)), color,
                                             integer, is_swapped));
        }
      }
    }
  }
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeStackedLayerBorderGroups() {
  using rex::f32;
  using rex::u32;
  using Sign = rex::xenos::TextureSign;
  std::vector<TextureRuleGroup<Draw>> groups;
  TextureRuleGroup<Draw>& group = groups.emplace_back();
  TextureRuleTexture texture;
  texture.point_sampled = true;
  texture.layer_count = 2;
  texture.texel = [](u32, u32, u32, u32) { return Float4{9.0f, 9.0f, 9.0f, 9.0f}; };
  group.texture = texture;
  group.tolerance = 0.0f;
  FetchOptions fetch;
  fetch.dimension = rex::xenos::FetchOpDimension::k3DOrStacked;
  group.ucode = AssembleFetch(fetch);
  // The fetch constant's own order, y z x 1, and w 0 1 x.
  constexpr u32 kSwizzles[] = {0b011'010'001'000, 0b101'000'010'001, 0b000'101'100'011};
  for (const Sign sign : {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
    for (u32 color = 0; color < 4; ++color) {
      for (u32 options = 0; options < 4; ++options) {
        for (const u32 swizzle : kSwizzles) {
          const bool force_w_to_max = (options & 1) != 0;
          const bool integer = (options & 2) != 0;
          Draw draw;
          draw.fetch = MakeFetch(1, 1);
          draw.fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
          draw.fetch.swizzle = swizzle;
          draw.fetch.clamp_z = rex::xenos::ClampMode::kClampToBorder;
          draw.fetch.stacked = 1;
          draw.fetch.size_2d.stack_depth = 1;
          draw.fetch.sign_x = draw.fetch.sign_y = draw.fetch.sign_z = draw.fetch.sign_w = sign;
          draw.fetch.border_color = static_cast<rex::xenos::BorderColor>(color);
          draw.fetch.force_bc_w_to_max = force_w_to_max;
          draw.fetch.num_format = integer;
          draw.constants[0] = {0.5f, 0.5f, 2.0f, 0.0f};
          // An integer point fetch reads signed components through the unsigned texture.
          u32 twos_complement = 0;
          for (u32 component = 0; component < 4; ++component) {
            if (integer && sign == Sign::kSigned && ((swizzle >> (component * 3)) & 4) == 0) {
              twos_complement |= 1u << component;
            }
          }
          const rex::u8 signs = rex::xenos::SwizzleSigns(draw.fetch);
          draw.texture_swizzled_signs = signs;
          for (u32 component = 0; component < 4; ++component) {
            if ((twos_complement >> component) & 1) {
              draw.texture_swizzled_signs &= static_cast<rex::u8>(~(3u << (component * 2)));
            }
          }
          draw.texture_conversion_bits =
              rex::gpu::GetTextureConversionBits(draw.fetch, signs, twos_complement);
          draw.layer_border_color = rex::gpu::GetTextureLayerBorderColor(
              draw.fetch, rex::gpu::GetTextureBorderValues(draw.fetch, signs, twos_complement));
          group.draws.push_back(draw);
          Float4 expected;
          for (u32 component = 0; component < 4; ++component) {
            const u32 source = (swizzle >> (component * 3)) & 0b111;
            f32 value = source == 5 ? 1.0f : 0.0f;
            if (source < 4) {
              const bool forced = force_w_to_max && source == 3;
              const u32 byte = forced ? 255 : rex::gpu::fetch::kBorderColors8[color][source];
              value =
                  std::bit_cast<f32>(rex::gpu::fetch::kBorderColorBits[forced ? 1 : color][source]);
              if (sign == Sign::kSigned || sign == Sign::kUnsignedBiased) {
                value = byte != 255 ? 0.0f : integer ? 127.0f : 1.0f;
              } else if (integer) {
                value = static_cast<f32>(byte);
              }
            }
            expected[component] = value;
          }
          group.expected.push_back(expected);
          group.labels.push_back(std::format(
              "sign {}, color {}, force_w_to_max {}, integer {}, swizzle {}",
              static_cast<u32>(std::to_underlying(sign)), color, force_w_to_max, integer, swizzle));
        }
      }
    }
  }
  return groups;
}

inline Float4 GetRecordWeights(std::span<const rex::u32> record, size_t first) {
  return {std::bit_cast<rex::f32>(record[first]), std::bit_cast<rex::f32>(record[first + 1]),
          std::bit_cast<rex::f32>(record[first + 2]), 0.0f};
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeGetWeightsGroups() {
  using rex::f32;
  using rex::u32;
  using rex::xenos::ClampMode;
  using rex::xenos::DataDimension;
  using rex::xenos::FetchOpDimension;
  using rex::xenos::TextureFilter;
  const ConsoleRecords records = ReadConsoleRecords("T-GETWEIGHTS.txt");
  REQUIRE(records.columns == "width,height,depth,linear,layer_linear,layer_mode,x,y,z,wx,wy,wz");
  /** The records that one shader fetches, with the filters of the instruction. */
  struct Filters {
    FetchOpDimension dimension;
    bool is_linear;
    bool is_layer_linear;
    std::vector<size_t> records;
  };
  std::vector<Filters> filters;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const FetchOpDimension dimension = record[2]   ? FetchOpDimension::k3DOrStacked
                                       : record[1] ? FetchOpDimension::k2D
                                                   : FetchOpDimension::k1D;
    const bool is_linear = record[3] != 0;
    const bool is_layer_linear = record[4] != 0;
    auto entry = std::ranges::find_if(filters, [&](const Filters& other) {
      return other.dimension == dimension && other.is_linear == is_linear &&
             other.is_layer_linear == is_layer_linear;
    });
    if (entry == filters.end()) {
      entry = filters.insert(entry, Filters{dimension, is_linear, is_layer_linear, {}});
    }
    entry->records.push_back(i);
  }
  const auto get_filter = [](bool is_linear) {
    return is_linear ? TextureFilter::kLinear : TextureFilter::kPoint;
  };
  std::vector<TextureRuleGroup<Draw>> groups;
  size_t fetched = 0;
  for (const Filters& entry : filters) {
    for (const bool is_3d : {false, true}) {
      // The layers of a stack and the depth of a 3D texture take the same weights.
      if (is_3d && entry.dimension != FetchOpDimension::k3DOrStacked) {
        continue;
      }
      for (const bool from_fetch_constant : {false, true}) {
        TextureRuleGroup<Draw>& group = groups.emplace_back();
        FetchOptions fetch;
        fetch.opcode = rex::xenos::ucode::FetchOpcode::kGetTextureWeights;
        fetch.dimension = entry.dimension;
        if (!from_fetch_constant) {
          fetch.mag_filter = fetch.min_filter = get_filter(entry.is_linear);
          fetch.vol_mag_filter = fetch.vol_min_filter = get_filter(entry.is_layer_linear);
        }
        group.ucode = AssembleFetch(fetch);
        for (const size_t index : entry.records) {
          const std::span<const u32> record = records.GetRecord(index);
          Draw draw;
          draw.fetch = MakeFetch(1, 1);
          draw.fetch.clamp_x = ClampMode::kRepeat;
          draw.fetch.clamp_y = ClampMode::kRepeat;
          draw.fetch.clamp_z = static_cast<ClampMode>(record[5]);
          if (entry.dimension == FetchOpDimension::k1D) {
            draw.fetch.dimension = DataDimension::k1D;
            draw.fetch.size_1d.width = record[0] - 1;
          } else if (is_3d) {
            draw.fetch.dimension = DataDimension::k3D;
            draw.fetch.size_3d.width = record[0] - 1;
            draw.fetch.size_3d.height = record[1] - 1;
            draw.fetch.size_3d.depth = record[2] - 1;
          } else {
            draw.fetch.size_2d.width = record[0] - 1;
            draw.fetch.size_2d.height = record[1] - 1;
            if (record[2]) {
              draw.fetch.stacked = 1;
              draw.fetch.size_2d.stack_depth = record[2] - 1;
            }
          }
          // The fetch constant has the opposite filters when the instruction sets its own.
          draw.fetch.mag_filter = draw.fetch.min_filter =
              get_filter(entry.is_linear == from_fetch_constant);
          draw.fetch.vol_mag_filter = draw.fetch.vol_min_filter =
              entry.is_layer_linear == from_fetch_constant;
          draw.constants[0] = {std::bit_cast<f32>(record[6]), std::bit_cast<f32>(record[7]),
                               std::bit_cast<f32>(record[8]), 0.0f};
          group.draws.push_back(draw);
          group.expected.push_back(GetRecordWeights(record, 9));
          group.labels.push_back(std::format("3D {}, filters from the constant {}, record {}",
                                             is_3d, from_fetch_constant, index));
        }
        fetched += is_3d ? 0 : group.draws.size();
      }
    }
  }
  CHECK(fetched == 2 * records.count);
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeWeightOffsetGroups() {
  using rex::f32;
  using rex::i32;
  using rex::u32;
  using rex::xenos::ClampMode;
  const ConsoleRecords records = ReadConsoleRecords("T-WEIGHTOFFSET.txt");
  REQUIRE(records.columns ==
          "width,height,depth,mode,layer_mode,offset_x,offset_y,offset_z,x,y,z,wx,wy,wz");
  // The records that one shader fetches, by the depth and the offsets.
  std::map<std::array<u32, 4>, std::vector<size_t>> shaders;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    shaders[{record[2], record[5], record[6], record[7]}].push_back(i);
  }
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const auto& [key, indices] : shaders) {
    const auto [depth, offset_x, offset_y, offset_z] = key;
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    FetchOptions fetch;
    fetch.opcode = rex::xenos::ucode::FetchOpcode::kGetTextureWeights;
    fetch.dimension =
        depth ? rex::xenos::FetchOpDimension::k3DOrStacked : rex::xenos::FetchOpDimension::k2D;
    fetch.axis_offsets = {static_cast<i32>(offset_x), static_cast<i32>(offset_y),
                          static_cast<i32>(offset_z)};
    group.ucode = AssembleFetch(fetch);
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      Draw draw;
      draw.fetch = MakeFetch(record[0], record[1]);
      draw.fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
      draw.fetch.clamp_x = static_cast<ClampMode>(record[3]);
      draw.fetch.clamp_y = static_cast<ClampMode>(record[3]);
      draw.fetch.clamp_z = static_cast<ClampMode>(record[4]);
      if (depth) {
        draw.fetch.stacked = 1;
        draw.fetch.size_2d.stack_depth = depth - 1;
        draw.fetch.vol_mag_filter = 1;
      }
      draw.constants[0] = {std::bit_cast<f32>(record[8]), std::bit_cast<f32>(record[9]),
                           std::bit_cast<f32>(record[10]), 0.0f};
      group.draws.push_back(draw);
      group.expected.push_back(GetRecordWeights(record, 11));
      group.labels.push_back(std::format("record {}", index));
    }
  }
  return groups;
}

template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeWeightCubeGroups() {
  using rex::f32;
  using rex::u32;
  using rex::xenos::ClampMode;
  using rex::xenos::TextureFilter;
  const ConsoleRecords records = ReadConsoleRecords("T-WEIGHTCUBE.txt");
  REQUIRE(records.columns == "size,linear,mode,s,t,wx,wy,wz");
  std::vector<TextureRuleGroup<Draw>> groups;
  TextureRuleGroup<Draw>& group = groups.emplace_back();
  FetchOptions fetch;
  fetch.opcode = rex::xenos::ucode::FetchOpcode::kGetTextureWeights;
  fetch.dimension = rex::xenos::FetchOpDimension::kCube;
  group.ucode = AssembleFetch(fetch);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    Draw draw;
    draw.fetch = MakeFetch(record[0], record[0]);
    draw.fetch.dimension = rex::xenos::DataDimension::kCube;
    draw.fetch.mag_filter = record[1] ? TextureFilter::kLinear : TextureFilter::kPoint;
    draw.fetch.clamp_x = static_cast<ClampMode>(record[2]);
    draw.fetch.clamp_y = static_cast<ClampMode>(record[2]);
    draw.constants[0] = {std::bit_cast<f32>(record[3]), std::bit_cast<f32>(record[4]), 0.0f, 0.0f};
    group.draws.push_back(draw);
    group.expected.push_back(GetRecordWeights(record, 5));
    group.labels.push_back(std::format("record {}", i));
  }
  return groups;
}

/** The fetches of T-BASEMAP with the base map filter in the instruction. */
template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeBaseMapGroups() {
  using rex::f32;
  using rex::u32;
  using rex::xenos::TextureFilter;
  namespace corpus = ucode_corpus_detail;
  namespace ucode = rex::xenos::ucode;
  const std::vector<LODTexture> textures = ReadBaseMapTextures();
  const std::vector<LODFetch> fetches = ReadBaseMapFetches();
  // The records that one shader and sampler fetch, by the texture, the filters, the level limits
  // and whether the console magnifies.
  std::map<std::array<u32, 5>, std::vector<size_t>> samplers;
  for (size_t i = 0; i < fetches.size(); ++i) {
    const LODFetch& record = fetches[i];
    const auto [mag, min, mip, aniso] = record.filters;
    if (mip != std::to_underlying(TextureFilter::kBaseMap)) {
      continue;
    }
    // The console cuts the level to 1/64 before it selects the filter, and the hosts do not.
    const f32 lod = std::bit_cast<f32>(record.register_lod);
    const bool is_minified = lod >= 1.0f / 64.0f;
    if (mag != min && lod > 0.0f && !is_minified) {
      continue;
    }
    samplers[{record.texture, mag, min, record.constant[4], is_minified}].push_back(i);
  }
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const auto& [key, indices] : samplers) {
    const auto [texture_index, mag, min, limits, is_minified] = key;
    const LODTexture& source = textures[texture_index];
    const LODFetch& first = fetches[indices.front()];
    rex::xenos::TextureFetch constant = MakeFetch(source.width, source.height);
    constant.base_address = 1;
    constant.mip_address = 2;
    constant.mip_min_level = (limits >> 2) & 0b1111;
    constant.mip_max_level = (limits >> 6) & 0b1111;
    // The instruction overrides the filters of the constant.
    constant.mag_filter = static_cast<TextureFilter>(first.filters[0] ^ 1);
    constant.min_filter = static_cast<TextureFilter>(first.filters[1] ^ 1);
    constant.mip_filter = TextureFilter::kPoint;

    TextureRuleGroup<Draw>& group = groups.emplace_back();
    TextureRuleTexture texture;
    texture.width = source.width;
    texture.height = source.height;
    texture.mip_count = static_cast<u32>(source.levels.size());
    texture.linear = mag != 0;
    texture.linear_min = min != 0;
    // The level range of the sampler of the texture caches.
    u32 base_page = 0;
    u32 lowest = 0;
    rex::xenos::GetSubresourcesFromFetchConstant(constant, nullptr, nullptr, nullptr, &base_page,
                                                 nullptr, &lowest, nullptr, true);
    texture.min_lod = base_page ? 0.0f : static_cast<f32>(lowest);
    texture.max_lod = rex::gpu::TextureCache::GetSamplerMaxLOD(true, false);
    if (texture_index == 0) {
      texture.texel = [source](u32 mip, u32 x, u32 y, u32) {
        return UnpackTexel(source.levels[mip][size_t{y} * source.GetWidth(mip) + x]);
      };
    } else {
      texture.texel = [source](u32 mip, u32, u32, u32) {
        const u32 word = source.levels[mip].front();
        const f32 y = static_cast<f32>(word >> 16) / 65535.0f;
        return Float4{static_cast<f32>(word & 0xFFFF) / 65535.0f, y, y, y};
      };
    }
    group.texture = texture;
    // A linear fetch takes the weights of the host. A point fetch reads one texel.
    group.tolerance = (is_minified ? min : mag) != 0 ? 1.0f / 64.0f : 1.0f / 4096.0f;
    FetchOptions fetch;
    fetch.mag_filter = static_cast<TextureFilter>(mag);
    fetch.min_filter = static_cast<TextureFilter>(min);
    fetch.mip_filter = TextureFilter::kBaseMap;
    fetch.aniso_filter = rex::xenos::AnisoFilter::kDisabled;
    fetch.use_computed_lod = false;
    fetch.use_register_lod = true;
    group.ucode = corpus::AssembleExecs(
        {LoadConstant(0, 0), LoadConstant(2, 1), SetTextureLOD(2), Fetch(fetch),
         corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), 1)});
    for (const size_t index : indices) {
      const LODFetch& record = fetches[index];
      Draw draw;
      draw.fetch = constant;
      draw.constants[0] = {std::bit_cast<f32>(record.coordinate[0]),
                           std::bit_cast<f32>(record.coordinate[1]), 0.0f, 0.0f};
      draw.constants[1] = {std::bit_cast<f32>(record.register_lod), 0.0f, 0.0f, 0.0f};
      group.draws.push_back(draw);
      group.expected.push_back(GetRecordValue(record.result, 0));
      group.labels.push_back(std::format("record {}", index));
    }
  }
  return groups;
}

/**
 * Fetches with the base map mip filter from textures locked to one level, unnormalized ones of a 2D
 * texture, whose coordinates count the texels of the level that the sampler reads.
 */
template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeBaseMapLockedLevelGroups() {
  using rex::f32;
  using rex::u32;
  using rex::xenos::TextureFilter;
  struct Case {
    const char* label;
    u32 base_address;
    TextureFilter instruction_filter;
    u32 level;
  };
  const Case cases[] = {
      {"base address, instruction", 1, TextureFilter::kBaseMap, 0},
      {"base address, fetch constant", 1, TextureFilter::kUseFetchConst, 0},
      {"no base address", 0, TextureFilter::kBaseMap, 2},
  };
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const Case& c : cases) {
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    TextureRuleTexture texture;
    texture.width = 32;
    texture.height = 16;
    texture.mip_count = 3;
    texture.min_lod = static_cast<f32>(c.level);
    texture.max_lod = std::max(texture.min_lod, 0.25f);
    texture.texel = [](u32 mip, u32 x, u32 y, u32) {
      return Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(mip), 1.0f};
    };
    group.texture = texture;
    group.tolerance = 0.0f;
    FetchOptions fetch;
    fetch.mip_filter = c.instruction_filter;
    fetch.unnormalized = true;
    fetch.use_computed_lod = false;
    group.ucode = AssembleFetch(fetch);
    Draw draw;
    draw.fetch = MakeFetch(32, 16);
    draw.fetch.base_address = c.base_address;
    draw.fetch.mip_address = 2;
    draw.fetch.mip_min_level = 2;
    draw.fetch.mip_max_level = 2;
    draw.fetch.mip_filter = TextureFilter::kBaseMap;
    draw.constants[0] = {5.5f, 2.5f, 0.0f, 0.0f};
    group.draws.push_back(draw);
    group.expected.push_back({5.0f, 2.0f, static_cast<f32>(c.level), 1.0f});
    group.labels.emplace_back(c.label);
  }
  return groups;
}

/**
 * Point filtered slices of a 3D texture with the base map mip filter, from a host sampler that
 * filters the depth like the other axes, so a result is one slice only at its center.
 */
template <typename Draw>
std::vector<TextureRuleGroup<Draw>> MakeBaseMapSliceGroups() {
  using rex::f32;
  using rex::u32;
  using rex::xenos::TextureFilter;
  constexpr u32 kSize = 8;
  struct Case {
    const char* label;
    u32 base_address;
    TextureFilter instruction_filter;
    u32 level;
  };
  const Case cases[] = {
      {"no base address, instruction", 0, TextureFilter::kBaseMap, 1},
      {"no base address, fetch constant", 0, TextureFilter::kUseFetchConst, 1},
      {"base address", 1, TextureFilter::kBaseMap, 0},
  };
  std::vector<TextureRuleGroup<Draw>> groups;
  for (const Case& c : cases) {
    TextureRuleGroup<Draw>& group = groups.emplace_back();
    TextureRuleTexture texture;
    texture.width = kSize;
    texture.height = kSize;
    texture.depth = kSize;
    texture.mip_count = 2;
    texture.linear = true;
    texture.min_lod = static_cast<f32>(c.level);
    texture.max_lod = std::max(texture.min_lod, 0.25f);
    texture.texel = [](u32 mip, u32 x, u32, u32 z) {
      return Float4{static_cast<f32>(z), static_cast<f32>(mip), static_cast<f32>(x), 1.0f};
    };
    group.texture = texture;
    // The fraction of a host filter.
    group.tolerance = 1.0f / 64.0f;
    FetchOptions fetch;
    fetch.dimension = rex::xenos::FetchOpDimension::k3DOrStacked;
    fetch.mip_filter = c.instruction_filter;
    fetch.vol_mag_filter = TextureFilter::kPoint;
    fetch.vol_min_filter = TextureFilter::kPoint;
    fetch.use_computed_lod = false;
    group.ucode = AssembleFetch(fetch);
    // The center of a texel of the level on x and y.
    const f32 center = c.level ? 5.0f / kSize : 4.5f / kSize;
    const f32 texel_x = c.level ? 2.0f : 4.0f;
    for (const f32 w : {0.3125f, 0.6875f}) {
      Draw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = rex::xenos::DataDimension::k3D;
      draw.fetch.size_3d.width = kSize - 1;
      draw.fetch.size_3d.height = kSize - 1;
      draw.fetch.size_3d.depth = kSize - 1;
      draw.fetch.base_address = c.base_address;
      draw.fetch.mip_address = 2;
      draw.fetch.mip_min_level = 1;
      draw.fetch.mip_max_level = 1;
      draw.fetch.mag_filter = TextureFilter::kLinear;
      draw.fetch.min_filter = TextureFilter::kLinear;
      draw.fetch.mip_filter = TextureFilter::kBaseMap;
      draw.constants[0] = {center, center, w, 0.0f};
      group.draws.push_back(draw);
      const f32 slice = std::floor(w * static_cast<f32>(kSize >> c.level));
      group.expected.push_back({slice, static_cast<f32>(c.level), texel_x, 1.0f});
      group.labels.push_back(std::format("{}, w {}", c.label, w));
    }
  }
  return groups;
}

}  // namespace rex::test::texture_rules
