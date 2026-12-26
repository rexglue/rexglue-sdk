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
#include <rex/xenos/texture.h>

#include "gpu/xenos/texture_border_color.h"
#include "gpu/xenos/texture_fixed_conversion.h"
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

using rex::u8;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFormat;
using rex::xenos::TextureSign;

constexpr TextureSign kSignModes[] = {TextureSign::kUnsigned, TextureSign::kSigned,
                                      TextureSign::kUnsignedBiased, TextureSign::kGamma};

/** A point sampled 2D fetch constant with the sign modes of x to w and no component swizzle. */
TextureFetch MakeBorderFetch(TextureFormat format, std::array<TextureSign, 4> signs,
                             BorderColor border_color, bool force_w_to_max, bool integer) {
  TextureFetch fetch{};
  fetch.format = format;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.swizzle = 0b011'010'001'000;
  fetch.sign_x = signs[0];
  fetch.sign_y = signs[1];
  fetch.sign_z = signs[2];
  fetch.sign_w = signs[3];
  fetch.border_color = border_color;
  fetch.force_bc_w_to_max = force_w_to_max;
  fetch.num_format = integer;
  return fetch;
}

/** The host border color and the shader state of a fetch, as the texture cache builds them. */
struct BorderSample {
  Color host;
  u8 host_signs;
  u32 conversion_bits;
};

/** @param linear_gamma Whether the gamma components are loaded as linear. */
BorderSample MakeBorderSample(const TextureFetch& fetch, bool linear_gamma = false) {
  const u8 signs = rex::xenos::SwizzleSigns(fetch);
  u8 host_signs = signs;
  // The border values take the signs from before the two's complement replacement.
  u8 border_signs = signs;
  u32 unsigned_mask = 0;
  u32 twos_complement_components = 0;
  for (u32 i = 0; i < 4; ++i) {
    const auto sign = static_cast<TextureSign>((signs >> (i * 2)) & 0b11);
    // A point sampled integer fetch reads signed components through the unsigned texture.
    const bool twos_complement = sign == TextureSign::kSigned && fetch.num_format &&
                                 rex::gpu::IsTextureFetchPointSampled(fetch);
    if (twos_complement || (sign == TextureSign::kGamma && linear_gamma)) {
      host_signs &= static_cast<u8>(~(0b11u << (i * 2)));
      twos_complement_components |= u32{twos_complement} << i;
      unsigned_mask |= 1u << i;
    }
    if (sign == TextureSign::kGamma && linear_gamma) {
      border_signs &= static_cast<u8>(~(0b11u << (i * 2)));
    }
  }
  return {GetTextureBorderColor(
              fetch.border_color, fetch.force_bc_w_to_max != 0,
              rex::gpu::GetTextureBorderValues(fetch, border_signs, twos_complement_components)),
          host_signs, rex::gpu::GetTextureConversionBits(fetch, signs, unsigned_mask)};
}

/** A result component of a border texel, from the steps of the shader on the CPU. */
f32 ShadeBorderComponent(const TextureFetch& fetch, const BorderSample& sample, u32 component) {
  const bool point_sampled = rex::gpu::IsTextureFetchPointSampled(fetch);
  const u32 bits = sample.conversion_bits;
  const u32 field = (bits >> (component * rex::gpu::kTextureConversionFieldBits)) &
                    rex::gpu::kTextureConversionFieldMask;
  f32 value = sample.host[rex::gpu::GetStoredTextureComponent(fetch.format, component)];
  switch (static_cast<TextureSign>((sample.host_signs >> (component * 2)) & 0b11)) {
    case TextureSign::kUnsignedBiased:
      value = rex::gpu::DecodeTextureUnsignedBiased(value, field, !fetch.num_format, point_sampled);
      break;
    case TextureSign::kGamma:
      value = rex::gpu::ConvertTextureGamma(value, point_sampled);
      break;
    default:
      break;
  }
  if (!rex::xenos::FormatInfo::Get(fetch.format)->fixed) {
    return value;
  }
  if (!fetch.num_format) {
    u32 min_field = bits >> rex::gpu::kTextureConversionMinFieldShift;
    if (!point_sampled) {
      min_field = std::max(min_field, rex::gpu::kTextureConversionFilteredMinField);
    }
    return rex::gpu::ConvertTextureFraction(
        value, field, min_field,
        point_sampled && (bits & rex::gpu::kTextureConversionSnapBit) != 0);
  }
  const bool flagged = (bits >> (rex::gpu::kTextureConversionComponentFlagShift + component)) & 1;
  const bool loaded_gamma = (bits & rex::gpu::kTextureConversionLoadedGammaBit) != 0;
  return rex::gpu::ConvertTextureInteger(value, field, point_sampled, flagged && loaded_gamma,
                                         flagged && !loaded_gamma);
}

/** The unsigned fraction of a border byte. */
f32 GetByteFraction(u32 byte) {
  return byte == 0 ? 0.0f : byte == 16 ? kVideo16 : byte == 128 ? kVideo128 : 1.0f;
}

}  // namespace

REX_TEST_CASE("Signed and biased border components read 1 or 0 of their channel", "[gpu]") {
  /** The formats and the channel widths of their stored components. */
  constexpr std::pair<TextureFormat, std::array<u32, 4>> kFormats[] = {
      {TextureFormat::k_1_5_5_5, {5, 5, 5, 1}},
      {TextureFormat::k_4_4_4_4, {4, 4, 4, 4}},
      {TextureFormat::k_5_6_5, {5, 6, 5, 5}},
      {TextureFormat::k_8_8_8_8, {8, 8, 8, 8}},
      {TextureFormat::k_2_10_10_10, {10, 10, 10, 2}},
      {TextureFormat::k_10_11_11, {11, 11, 10, 11}},
      {TextureFormat::k_16_16_16_16, {16, 16, 16, 16}},
      {TextureFormat::k_DXT1, {8, 8, 8, 8}},
  };
  for (const auto& [format, widths] : kFormats) {
    for (TextureSign sign : {TextureSign::kSigned, TextureSign::kUnsignedBiased}) {
      for (BorderColor border_color : kBorderColors) {
        for (u32 options = 0; options < 8; ++options) {
          const bool force_w_to_max = options & 1;
          const bool integer = options & 2;
          TextureFetch fetch = MakeBorderFetch(format, {sign, sign, sign, sign}, border_color,
                                               force_w_to_max, integer);
          if (options & 4) {
            fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
          }
          const BorderSample sample = MakeBorderSample(fetch);
          for (u32 component = 0; component < 4; ++component) {
            const u32 stored = rex::gpu::GetStoredTextureComponent(format, component);
            const u32 byte = rex::gpu::GetTextureBorderByte(border_color, force_w_to_max, stored);
            const u32 width = widths[stored];
            const f32 full = integer ? static_cast<f32>((1u << (width - 1)) - 1) : 1.0f;
            CAPTURE(std::to_underlying(format), std::to_underlying(sign),
                    std::to_underlying(border_color), options, component);
            CHECK(ShadeBorderComponent(fetch, sample, component) == (byte == 255 ? full : 0.0f));
          }
        }
      }
    }
  }
}

REX_TEST_CASE("Unsigned and gamma border components of 8 bits read their byte", "[gpu]") {
  for (TextureSign sign : {TextureSign::kUnsigned, TextureSign::kGamma}) {
    for (BorderColor border_color : kBorderColors) {
      for (u32 options = 0; options < 16; ++options) {
        const bool force_w_to_max = options & 1;
        const bool integer = options & 2;
        const bool linear_filter = options & 4;
        const bool linear_gamma = options & 8;
        TextureFetch fetch = MakeBorderFetch(TextureFormat::k_8_8_8_8, {sign, sign, sign, sign},
                                             border_color, force_w_to_max, integer);
        if (linear_filter) {
          fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
        }
        const BorderSample sample = MakeBorderSample(fetch, linear_gamma);
        for (u32 component = 0; component < 4; ++component) {
          const u32 byte = rex::gpu::GetTextureBorderByte(border_color, force_w_to_max, component);
          CAPTURE(std::to_underlying(sign), std::to_underlying(border_color), options, component);
          const f32 result = ShadeBorderComponent(fetch, sample, component);
          // A filtered integer fetch of an unsigned component scales the fraction, which is not on
          // the grid of the byte.
          const bool loaded_unsigned = sign == TextureSign::kUnsigned || linear_gamma;
          const f32 expected = !integer                           ? GetByteFraction(byte)
                               : linear_filter && loaded_unsigned ? GetByteFraction(byte) * 255.0f
                                                                  : static_cast<f32>(byte);
          // The curve has no stored value that a filtered fetch turns into 128.
          if (sign == TextureSign::kGamma && byte == 128 && !linear_gamma && linear_filter) {
            CHECK(std::abs(result - expected) <= (integer ? 1.0f / 128.0f : 1.0f / 32768.0f));
          } else {
            CHECK(result == expected);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("Gamma border components of 10 bits loaded as linear read their byte as integers",
              "[gpu]") {
  constexpr TextureSign kGamma = TextureSign::kGamma;
  for (BorderColor border_color : kBorderColors) {
    const TextureFetch fetch = MakeBorderFetch(
        TextureFormat::k_2_10_10_10, {kGamma, kGamma, kGamma, kGamma}, border_color, false, true);
    const BorderSample sample = MakeBorderSample(fetch, true);
    for (u32 component = 0; component < 3; ++component) {
      CAPTURE(std::to_underlying(border_color), component);
      CHECK(ShadeBorderComponent(fetch, sample, component) ==
            static_cast<f32>(rex::gpu::GetTextureBorderByte(border_color, false, component)));
    }
  }
}

REX_TEST_CASE("Border components that two result components read take one sign mode", "[gpu]") {
  for (BorderColor border_color : kBorderColors) {
    const TextureFetch fetch = MakeBorderFetch(TextureFormat::k_16_16,
                                               {TextureSign::kSigned, TextureSign::kUnsignedBiased,
                                                TextureSign::kUnsigned, TextureSign::kUnsigned},
                                               border_color, false, false);
    const BorderSample sample = MakeBorderSample(fetch);
    for (u32 component = 0; component < 4; ++component) {
      const u32 byte = rex::gpu::GetTextureBorderByte(border_color, false, component & 1);
      CAPTURE(std::to_underlying(border_color), component);
      CHECK(ShadeBorderComponent(fetch, sample, component) == (byte == 255 ? 1.0f : 0.0f));
    }
  }
}

REX_TEST_CASE("Float border components read 1 or 0 outside the gamma mode", "[gpu]") {
  for (TextureSign sign : kSignModes) {
    for (BorderColor border_color : kBorderColors) {
      const TextureFetch fetch = MakeBorderFetch(
          TextureFormat::k_16_16_16_16_FLOAT, {sign, sign, sign, sign}, border_color, false, false);
      const BorderSample sample = MakeBorderSample(fetch);
      for (u32 component = 0; component < 4; ++component) {
        const u32 byte = rex::gpu::GetTextureBorderByte(border_color, false, component);
        const f32 expected = sign == TextureSign::kGamma ? GetByteFraction(byte)
                             : byte == 255               ? 1.0f
                                                         : 0.0f;
        CAPTURE(std::to_underlying(sign), std::to_underlying(border_color), component);
        CHECK(sample.host[component] == expected);
      }
    }
  }
}

REX_TEST_CASE("Host border values are set only where they differ from the unsigned fractions",
              "[gpu]") {
  const auto get_values = [](TextureSign sign, BorderColor border_color) {
    const TextureFetch fetch = MakeBorderFetch(TextureFormat::k_8_8_8_8, {sign, sign, sign, sign},
                                               border_color, false, false);
    return rex::gpu::GetTextureBorderValues(fetch, rex::xenos::SwizzleSigns(fetch), 0);
  };
  for (BorderColor border_color : kBorderColors) {
    CHECK(get_values(TextureSign::kUnsigned, border_color) == 0);
  }
  for (BorderColor border_color : {BorderColor::k_ABGR_Black, BorderColor::k_ABGR_White}) {
    CHECK(get_values(TextureSign::kSigned, border_color) == 0);
    CHECK(get_values(TextureSign::kGamma, border_color) == 0);
  }
  CHECK(get_values(TextureSign::kUnsignedBiased, BorderColor::k_ABGR_White) == 0);
  const u32 biased_black = get_values(TextureSign::kUnsignedBiased, BorderColor::k_ABGR_Black);
  CHECK(biased_black != 0);
  for (bool force_w_to_max : {false, true}) {
    CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_Black, force_w_to_max, biased_black) ==
          BuiltinTextureBorderColor::kNone);
  }
  CHECK(
      GetBuiltinTextureBorderColor(BorderColor::k_ACBYCR_Black, false,
                                   get_values(TextureSign::kSigned, BorderColor::k_ACBYCR_Black)) ==
      BuiltinTextureBorderColor::kTransparentBlack);
}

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
