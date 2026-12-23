/**
 * @file        tests/unit/gpu/texture_fetch_field_test.cpp
 * @brief       The shader code steps that read a field of a texture fetch constant.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "cpu_code_emitter.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"
#include "xenos/shader/texture_fetch_field.h"

namespace {

using rex::i32;
using rex::u32;
using rex::test::CPUCodeEmitter;
using rex::xenos::TextureFetch;
namespace fetch = rex::gpu::fetch;

/** Reads one field of a fetch constant with the steps. */
u32 ReadField(CPUCodeEmitter& e, std::span<const u32, 6> words,
              const fetch::TextureFetchField& field) {
  return fetch::EmitTextureFetchField(e, words[field.word], field);
}

/** Counts the OpBitFieldUExtract instructions whose offset and count are those of the field. */
u32 CountExtracts(const std::vector<u32>& words, const fetch::TextureFetchField& field) {
  std::map<u32, u32> constants;
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::Op::OpConstant) {
      constants[words[i + 2]] = words[i + 3];
    } else if (op == spv::Op::OpBitFieldUExtract) {
      const auto offset = constants.find(words[i + 4]);
      const auto width = constants.find(words[i + 5]);
      count += static_cast<u32>(offset != constants.end() && width != constants.end() &&
                                offset->second == field.offset && width->second == field.width);
    }
  }
  return count;
}

u32 AsWord(i32 value) {
  return static_cast<u32>(value);
}

}  // namespace

REX_TEST_CASE("The fetch constant field steps read every field of a texture fetch constant",
              "[gpu]") {
  CPUCodeEmitter e;
  u32 state = 0x2545F491;
  u32 mismatches = 0;
  for (u32 round = 0; round < 4096; ++round) {
    std::array<u32, 6> words;
    for (u32& word : words) {
      state = state * 1664525 + 1013904223;
      word = state;
    }
    if (round < 2) {
      words.fill(round ? 0xFFFFFFFF : 0);
    }
    TextureFetch constant;
    static_assert(sizeof(constant) == sizeof(words));
    std::memcpy(&constant, words.data(), sizeof(constant));
    const auto check = [&](const fetch::TextureFetchField& field, u32 expected) {
      mismatches += static_cast<u32>(ReadField(e, words, field) != expected);
    };
    check(fetch::kTextureSignFields[0], static_cast<u32>(constant.sign_x));
    check(fetch::kTextureSignFields[1], static_cast<u32>(constant.sign_y));
    check(fetch::kTextureSignFields[2], static_cast<u32>(constant.sign_z));
    check(fetch::kTextureSignFields[3], static_cast<u32>(constant.sign_w));
    check(fetch::kTextureClampModeFields[0], static_cast<u32>(constant.clamp_x));
    check(fetch::kTextureClampModeFields[1], static_cast<u32>(constant.clamp_y));
    check(fetch::kTextureClampModeFields[2], static_cast<u32>(constant.clamp_z));
    check(fetch::kTextureFormatField, static_cast<u32>(constant.format));
    check(fetch::kTextureSize1DField, constant.size_1d.width);
    check(fetch::kTextureSize2DFields[0], constant.size_2d.width);
    check(fetch::kTextureSize2DFields[1], constant.size_2d.height);
    check(fetch::kTextureSize2DFields[2], constant.size_2d.stack_depth);
    check(fetch::kTextureSize3DFields[0], constant.size_3d.width);
    check(fetch::kTextureSize3DFields[1], constant.size_3d.height);
    check(fetch::kTextureSize3DFields[2], constant.size_3d.depth);
    check(fetch::kTextureNumberModeField, constant.num_format);
    for (u32 component = 0; component < 4; ++component) {
      check(fetch::kTextureSwizzleFields[component], (constant.swizzle >> (component * 3)) & 7);
    }
    check(fetch::kTextureExponentBiasField, AsWord(constant.exp_adjust));
    check(fetch::kTextureFilterFields[0], static_cast<u32>(constant.mag_filter));
    check(fetch::kTextureFilterFields[1], static_cast<u32>(constant.min_filter));
    check(fetch::kTextureFilterFields[2], static_cast<u32>(constant.mip_filter));
    check(fetch::kTextureFilterFields[3], static_cast<u32>(constant.aniso_filter));
    check(fetch::kTextureBorderSizeField, constant.border_size);
    check(fetch::kTextureVolumeFilterFields[0], constant.vol_mag_filter);
    check(fetch::kTextureVolumeFilterFields[1], constant.vol_min_filter);
    check(fetch::kTextureMipLimitFields[0], constant.mip_min_level);
    check(fetch::kTextureMipLimitFields[1], constant.mip_max_level);
    check(fetch::kTextureAnisoWalkFields[0], constant.mag_aniso_walk);
    check(fetch::kTextureAnisoWalkFields[1], constant.min_aniso_walk);
    check(fetch::kTextureLODBiasField, AsWord(constant.lod_bias));
    check(fetch::kTextureGradientBiasFields[0], AsWord(constant.grad_exp_adjust_h));
    check(fetch::kTextureGradientBiasFields[1], AsWord(constant.grad_exp_adjust_v));
    check(fetch::kTextureBorderFields[0], static_cast<u32>(constant.border_color));
    check(fetch::kTextureBorderFields[1], constant.force_bc_w_to_max);
    check(fetch::kTextureTrilinearThresholdField, constant.tri_clamp);
    check(fetch::kTextureAnisoBiasField, AsWord(constant.aniso_bias) & 15);
    check(fetch::kTextureDimensionField, static_cast<u32>(constant.dimension));
    mismatches +=
        static_cast<u32>(fetch::EmitTextureFetchSize(e, words[2], fetch::kTextureSize2DFields[1]) !=
                         constant.size_2d.height + 1);
  }
  CHECK(mismatches == 0);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The translators read the fields of a fetch constant at the positions of the table",
              "[gpu]") {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 0);
  // One control flow pair, then the tfetch. Make its coordinates unnormalized and set its
  // dimension.
  ucode[3] |= u32{1} << 25;
  ucode[3 + 2] = (ucode[3 + 2] & ~(u32{0b11} << 14)) |
                 (std::to_underlying(rex::xenos::FetchOpDimension::k3DOrStacked) << 14);
  const std::vector<u32> words = rex::test::TranslateSPIRV(ucode);
  CHECK(CountExtracts(words, fetch::kTextureDimensionField) > 0);
  for (u32 axis = 0; axis < 3; ++axis) {
    CAPTURE(axis);
    CHECK(CountExtracts(words, fetch::kTextureSize2DFields[axis]) > 0);
    CHECK(CountExtracts(words, fetch::kTextureSize3DFields[axis]) > 0);
    CHECK(CountExtracts(words, fetch::kTextureClampModeFields[axis]) > 0);
  }
  CHECK(CountExtracts(words, fetch::kTextureBorderFields[0]) > 0);
}

REX_TEST_CASE("The class masks of a texture fetch constant hold the fields that select code",
              "[gpu][hlsl]") {
  CHECK(fetch::kTextureClassMasks ==
        std::array<u32, 6>{0x7FFFC, 0x43F, 0, 0x8FF81FFF, 0xC03, 0x7F8});
  CHECK(fetch::IsTextureClassField(fetch::kTextureSwizzleFields[0]));
  CHECK(fetch::IsTextureClassField(fetch::kTextureClampModeFields[0]));
  CHECK_FALSE(fetch::IsTextureClassField(fetch::kTextureSize2DFields[0]));
  CHECK_FALSE(fetch::IsTextureClassField(fetch::kTextureBasePageField));
  CHECK_FALSE(fetch::IsTextureClassField(fetch::kTextureLODBiasField));
  CHECK_FALSE(fetch::IsTextureClassField(fetch::kTextureBorderFields[0]));
}
