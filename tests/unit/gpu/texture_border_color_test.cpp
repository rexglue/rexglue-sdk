/**
 * @file        tests/unit/gpu/texture_border_color_test.cpp
 * @brief       Host border colors of texture fetch constants, with ForceBCWToMax.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// For spv::HasResultAndType.
#define SPV_ENABLE_UTILITY_CODE

#include "rex_test.h"

#include <array>
#include <bit>
#include <cstddef>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_border_color.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"
#include "xenos/shader/texture_border_code.h"

using rex::f32;
using rex::u32;
using rex::gpu::BuiltinTextureBorderColor;
using rex::gpu::GetBuiltinTextureBorderColor;
using rex::gpu::GetFallbackTextureBorderColor;
using rex::gpu::GetTextureBorderColor;
using rex::xenos::BorderColor;

namespace {

using Color = std::array<f32, 4>;

/** The 8 bit values 128 and 16 of video black as the console returns them. */
constexpr f32 kVideo128 = std::bit_cast<f32>(u32{0x3F008100});
constexpr f32 kVideo16 = std::bit_cast<f32>(u32{0x3D808000});

constexpr BorderColor kBorderColors[] = {
    BorderColor::k_ABGR_Black,
    BorderColor::k_ABGR_White,
    BorderColor::k_ACBYCR_Black,
    BorderColor::k_ACBCRY_Black,
};

/** Translates a pixel shader of one tfetch3D from tf0, which takes the stacked texture path. */
std::vector<u32> TranslateTextureFetch3D() {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 0);
  // One control flow pair, then the tfetch: set its dimension.
  ucode[3 + 2] = (ucode[3 + 2] & ~(u32{0b11} << 14)) |
                 (std::to_underlying(rex::xenos::FetchOpDimension::k3DOrStacked) << 14);
  return rex::test::TranslateSPIRV(ucode);
}

/**
 * Whether the SPIR-V tests a fetch constant word for bit 2, ForceBCWToMax in word 5, and ORs the
 * result into another condition.
 */
bool HasForceBCWToMaxTest(const std::vector<u32>& words) {
  std::set<u32> uint_types;
  std::set<u32> uint_4;
  std::set<u32> and_4;
  std::set<u32> and_4_nonzero;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::Op::OpTypeInt && words[i + 2] == 32 && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (op == spv::Op::OpConstant && uint_types.count(words[i + 1]) && words[i + 3] == 4) {
      uint_4.insert(words[i + 2]);
    } else if (op == spv::Op::OpBitwiseAnd &&
               (uint_4.count(words[i + 3]) || uint_4.count(words[i + 4]))) {
      and_4.insert(words[i + 2]);
    } else if (op == spv::Op::OpINotEqual &&
               (and_4.count(words[i + 3]) || and_4.count(words[i + 4]))) {
      and_4_nonzero.insert(words[i + 2]);
    } else if (op == spv::Op::OpLogicalOr &&
               (and_4_nonzero.count(words[i + 3]) || and_4_nonzero.count(words[i + 4]))) {
      return true;
    }
  }
  return false;
}

/**
 * Counts the vector OpCompositeConstructs with a constituent whose type is neither the vector's
 * component type nor a vector of it.
 */
size_t CountMistypedVectorConstructs(const std::vector<u32>& words) {
  std::map<u32, u32> vector_component_types;
  std::map<u32, u32> value_types;
  size_t mistyped = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    const size_t word_count = words[i] >> 16;
    if (op == spv::Op::OpTypeVector) {
      vector_component_types[words[i + 1]] = words[i + 2];
      continue;
    }
    bool has_result = false, has_result_type = false;
    spv::HasResultAndType(op, &has_result, &has_result_type);
    if (!has_result || !has_result_type) {
      continue;
    }
    value_types[words[i + 2]] = words[i + 1];
    if (op != spv::Op::OpCompositeConstruct) {
      continue;
    }
    const auto vector_it = vector_component_types.find(words[i + 1]);
    if (vector_it == vector_component_types.end()) {
      continue;
    }
    for (size_t j = 3; j < word_count; ++j) {
      const auto type_it = value_types.find(words[i + j]);
      if (type_it == value_types.end()) {
        continue;
      }
      u32 type = type_it->second;
      const auto constituent_vector_it = vector_component_types.find(type);
      if (constituent_vector_it != vector_component_types.end()) {
        type = constituent_vector_it->second;
      }
      if (type != vector_it->second) {
        ++mistyped;
        break;
      }
    }
  }
  return mistyped;
}

/** Whether the SPIR-V declares a 32 bit float constant with the bits of value. */
bool HasFloatConstant(const std::vector<u32>& words, f32 value) {
  std::set<u32> float_types;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::Op::OpTypeFloat && words[i + 2] == 32) {
      float_types.insert(words[i + 1]);
    } else if (op == spv::Op::OpConstant && float_types.count(words[i + 1]) &&
               words[i + 3] == std::bit_cast<u32>(value)) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("Border colors without ForceBCWToMax keep their own W", "[gpu]") {
  CHECK(GetTextureBorderColor(BorderColor::k_ABGR_Black, false) == Color{0.0f, 0.0f, 0.0f, 0.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ABGR_White, false) == Color{1.0f, 1.0f, 1.0f, 1.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ACBYCR_Black, false) ==
        Color{kVideo128, kVideo16, kVideo128, 0.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ACBCRY_Black, false) ==
        Color{kVideo16, kVideo128, kVideo128, 0.0f});
}

REX_TEST_CASE("Host border colors have the bits of the console's 8 bit border colors", "[gpu]") {
  const auto expected_bits = [](u32 value) -> u32 {
    switch (value) {
      case 0:
        return 0;
      case 16:
        return 0x3D808000;
      case 128:
        return 0x3F008100;
      default:
        return 0x3F800000;
    }
  };
  for (BorderColor border_color : kBorderColors) {
    for (bool force_w_to_max : {false, true}) {
      const u32 index = std::to_underlying(border_color);
      const Color color = GetTextureBorderColor(border_color, force_w_to_max);
      for (u32 component = 0; component < 4; ++component) {
        CAPTURE(index, force_w_to_max, component);
        const u32 value = component == 3 && force_w_to_max
                              ? 255
                              : rex::gpu::fetch::kBorderColors8[index][component];
        CHECK(std::bit_cast<u32>(color[component]) == expected_bits(value));
      }
    }
  }
}

REX_TEST_CASE("ForceBCWToMax makes only the W of the border color white", "[gpu]") {
  for (BorderColor border_color : kBorderColors) {
    CAPTURE(std::to_underlying(border_color));
    const Color plain = GetTextureBorderColor(border_color, false);
    const Color forced = GetTextureBorderColor(border_color, true);
    CHECK(forced[0] == plain[0]);
    CHECK(forced[1] == plain[1]);
    CHECK(forced[2] == plain[2]);
    CHECK(forced[3] == 1.0f);
  }
}

REX_TEST_CASE("ABGR border colors map to the built-in host border colors", "[gpu]") {
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_Black, false) ==
        BuiltinTextureBorderColor::kTransparentBlack);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_Black, true) ==
        BuiltinTextureBorderColor::kOpaqueBlack);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_White, false) ==
        BuiltinTextureBorderColor::kOpaqueWhite);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_White, true) ==
        BuiltinTextureBorderColor::kOpaqueWhite);
}

REX_TEST_CASE("YCbCr border colors need a custom border color and fall back to black", "[gpu]") {
  for (bool force_w_to_max : {false, true}) {
    CAPTURE(force_w_to_max);
    CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ACBYCR_Black, force_w_to_max) ==
          BuiltinTextureBorderColor::kNone);
    CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ACBCRY_Black, force_w_to_max) ==
          BuiltinTextureBorderColor::kNone);
  }
  CHECK(GetFallbackTextureBorderColor(false) == BuiltinTextureBorderColor::kTransparentBlack);
  CHECK(GetFallbackTextureBorderColor(true) == BuiltinTextureBorderColor::kOpaqueBlack);
}

REX_TEST_CASE("The stacked texture layer border in SPIR-V honors ForceBCWToMax", "[gpu]") {
  CHECK(HasForceBCWToMaxTest(TranslateTextureFetch3D()));
  // 2D fetches have no layer border emulation.
  CHECK_FALSE(HasForceBCWToMaxTest(rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 0))));
}

REX_TEST_CASE("The stacked texture layer border is built from float components", "[gpu]") {
  CHECK(CountMistypedVectorConstructs(TranslateTextureFetch3D()) == 0);
  CHECK(CountMistypedVectorConstructs(
            rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 0))) == 0);
}

REX_TEST_CASE("The stacked texture layer border reads video black for the YCbCr border colors",
              "[gpu]") {
  const std::vector<u32> words = TranslateTextureFetch3D();
  CHECK(HasFloatConstant(words, kVideo128));
  CHECK(HasFloatConstant(words, kVideo16));
}
