/**
 * @file        tests/unit/gpu/color_conversion_cases.h
 * @brief       Inputs of the color and depth conversions of the shader translators with the
 * expected bits.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

namespace rex::test {

/** The inputs of a conversion and the expected result of each. */
struct ConversionCases {
  std::vector<u32> inputs;
  std::vector<u32> expected;

  void Add(u32 input, u32 result) {
    inputs.push_back(input);
    expected.push_back(result);
  }
};

/** Fails the test with the first results that differ. */
inline void CheckConversion(const ConversionCases& cases, std::span<const u32> results) {
  REQUIRE(results.size() == cases.expected.size());
  size_t count = 0;
  std::string first;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i] != cases.expected[i] && ++count <= 8) {
      first += std::format("input 0x{:08X} gives 0x{:08X} in place of 0x{:08X}\n", cases.inputs[i],
                           results[i], cases.expected[i]);
    }
  }
  INFO(count << " of " << results.size() << " results differ\n" << first);
  CHECK(count == 0);
}

/** @return True for a float32 denormal, which a shader may flush. */
inline bool IsDenormalFloat(u32 bits) {
  return !(bits & 0x7F800000) && (bits & 0x007FFFFF);
}

/** Cases of the clamped float32 to 7e3 conversion away from the ties between two codes. */
inline ConversionCases Float32To7e3Cases() {
  ConversionCases cases;
  for (u32 code = 0; code <= 0x3FF; ++code) {
    const f32 value = xenos::Float7e3To32(code);
    const u32 bits = std::bit_cast<u32>(value);
    cases.Add(bits, code);
    cases.Add(bits + 1, code);
    if (code) {
      cases.Add(bits - 1, code);
    }
    if (code == 0x3FF) {
      continue;
    }
    const u32 tie = std::bit_cast<u32>((value + xenos::Float7e3To32(code + 1)) * 0.5f);
    cases.Add(tie - 1, code);
  }
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
  for (const f32 value : {-0.0f, -1.0f, -kInfinity, -kNaN}) {
    cases.Add(std::bit_cast<u32>(value), 0);
  }
  for (const f32 value : {32.0f, 1e30f, kInfinity}) {
    cases.Add(std::bit_cast<u32>(value), 0x3FF);
  }
  return cases;
}

/**
 * Cases of the ties between two 7e3 codes and the values one bit above them. The console stores a
 * tie as the upper code.
 */
inline ConversionCases Float32To7e3TieCases() {
  ConversionCases cases;
  for (u32 code = 0; code < 0x3FF; ++code) {
    const u32 tie =
        std::bit_cast<u32>((xenos::Float7e3To32(code) + xenos::Float7e3To32(code + 1)) * 0.5f);
    cases.Add(tie, code + 1);
    cases.Add(tie + 1, code + 1);
  }
  return cases;
}

/** Cases of the positive NaNs, which the console stores as the largest 7e3 code. */
inline ConversionCases Float32To7e3NaNCases() {
  ConversionCases cases;
  cases.Add(0x7FC00000, 0x3FF);
  cases.Add(0x7F800001, 0x3FF);
  return cases;
}

/** Cases of the 7e3 to float32 conversion for every code at a bit offset, with other bits set. */
inline ConversionCases Float7e3To32Cases(u32 shift) {
  ConversionCases cases;
  const u32 others = 0xA5A5A5A5 & ~(u32{0x3FF} << shift);
  for (u32 code = 0; code <= 0x3FF; ++code) {
    cases.Add(others | (code << shift), std::bit_cast<u32>(xenos::Float7e3To32(code)));
  }
  return cases;
}

/** 20e4 codes with every exponent, and every leading bit of the denormal mantissa. */
inline std::vector<u32> Float20e4Codes() {
  std::vector<u32> codes;
  for (u32 exponent = 0; exponent <= 0xF; ++exponent) {
    for (const u32 mantissa : {0x0u, 0x1u, 0x2u, 0x3u, 0x12345u, 0x7FFFFu, 0x80000u, 0x80001u,
                               0xABCDEu, 0xFFFFEu, 0xFFFFFu}) {
      codes.push_back((exponent << 20) | mantissa);
    }
  }
  for (u32 bit = 2; bit < 20; ++bit) {
    codes.push_back(u32{1} << bit);
    codes.push_back((u32{1} << bit) - 1);
  }
  return codes;
}

/**
 * Cases of the float32 to 20e4 conversion of a depth that is clamped to [0, 2).
 *
 * @param round_half_up Round as the GPU does. The values end below 0x3FFFFFFC.
 * @param remap The shader takes half of the depth.
 */
inline ConversionCases Float32To20e4Cases(bool round_half_up, bool remap) {
  ConversionCases cases;
  const u32 end = round_half_up ? 0x3FFFFFFC : 0x40000000;
  const auto add = [&](u32 bits) {
    if (bits >= end) {
      return;
    }
    const f32 value = std::bit_cast<f32>(bits);
    cases.Add(std::bit_cast<u32>(remap ? value * 0.5f : value),
              xenos::Float32To20e4(value, round_half_up));
  };
  for (const u32 code : Float20e4Codes()) {
    const f32 value = xenos::Float20e4To32(code);
    const u32 bits = std::bit_cast<u32>(value);
    add(bits);
    // The neighbors of 0 are denormals, which halve with a loss.
    if (code) {
      add(bits - 1);
      add(bits + 1);
    }
    if (code < 0xFFFFFF) {
      const u32 tie = std::bit_cast<u32>((value + xenos::Float20e4To32(code + 1)) * 0.5f);
      add(tie - 1);
      add(tie);
      add(tie + 1);
    }
  }
  for (const u32 bits : {0x3F800000u, 0x387FFFFFu, 0x38800000u, 0x38800001u, 0x3FFFFFF7u,
                         0x3FFFFFF8u, 0x3FFFFFFBu, 0x3FFFFFFFu}) {
    add(bits);
  }
  if (!remap) {
    cases.Add(0x80000000, 0);
  }
  return cases;
}

/**
 * Cases of -0 in the float32 to 20e4 conversion with the remap. The console stores a depth of -0
 * as 0.
 */
inline ConversionCases NegativeZeroRemapTo20e4Cases() {
  ConversionCases cases;
  cases.Add(0x80000000, 0);
  return cases;
}

/**
 * Cases of the 20e4 to float32 conversion of a code at a bit offset, with other bits set.
 *
 * @param remap The shader gives half of the depth.
 */
inline ConversionCases Float20e4To32Cases(u32 shift, bool remap) {
  ConversionCases cases;
  const u32 others = 0xA5A5A5A5 & ~(u32{0xFFFFFF} << shift);
  for (const u32 code : Float20e4Codes()) {
    const f32 value = xenos::Float20e4To32(code);
    cases.Add(others | (code << shift), std::bit_cast<u32>(remap ? value * 0.5f : value));
  }
  return cases;
}

/**
 * Cases of the 20e4 codes above 0xF00000, which are depths above 1, through the float32 with the
 * remap and back.
 */
inline ConversionCases Float20e4AboveOneCases() {
  ConversionCases cases;
  cases.Add(0xF00001, 0xF00001);
  for (const u32 code : Float20e4Codes()) {
    if (code > 0xF00000) {
      cases.Add(code, code);
    }
  }
  return cases;
}

/** Each value with its neighbors one bit below and above, and the values outside [0, 1]. */
inline std::vector<u32> GammaInputs(const std::vector<f32>& values) {
  std::vector<u32> inputs;
  for (const f32 value : values) {
    const u32 bits = std::bit_cast<u32>(value);
    for (const u32 input : {bits - 1, bits, bits + 1}) {
      // The neighbors of 0 are a NaN and a denormal.
      if ((bits || input == bits) && !IsDenormalFloat(input)) {
        inputs.push_back(input);
      }
    }
  }
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
  for (const f32 value : {0.0f, -0.0f, -1.0f, 2.0f, kInfinity, -kInfinity, kNaN, -kNaN}) {
    inputs.push_back(std::bit_cast<u32>(value));
  }
  return inputs;
}

/**
 * Cases of the linear to piecewise linear gamma conversion a quarter of a 10 bit step past the
 * start of each gamma step and three quarters before it.
 */
inline ConversionCases LinearToPWLGammaCases() {
  std::vector<f32> values;
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    const u32 start = byte < 64    ? byte
                      : byte < 96  ? (byte - 32) * 2
                      : byte < 192 ? (byte - 64) * 4
                                   : (byte - 128) * 8;
    values.push_back((static_cast<f32>(start) + 0.25f) / 1023.0f);
    if (start) {
      values.push_back((static_cast<f32>(start) - 0.75f) / 1023.0f);
    }
  }
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
  for (const f32 value : {1.0f, 2.0f, 0.0f, -0.0f, -1.0f, kInfinity, -kInfinity, -kNaN}) {
    values.push_back(value);
  }
  ConversionCases cases;
  for (const f32 value : values) {
    cases.Add(std::bit_cast<u32>(value), std::bit_cast<u32>(xenos::LinearToPWLGamma(value)));
  }
  return cases;
}

/** Cases of the piecewise linear gamma to linear conversion at every gamma byte. */
inline ConversionCases PWLGammaToLinearCases() {
  std::vector<f32> values;
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    values.push_back(static_cast<f32>(byte) / 255.0f);
  }
  ConversionCases cases;
  for (const u32 input : GammaInputs(values)) {
    cases.Add(input, std::bit_cast<u32>(xenos::PWLGammaToLinear(std::bit_cast<f32>(input))));
  }
  return cases;
}

/** Cases of the round trip linear value of every gamma byte. */
inline ConversionCases PWLGammaByteCases() {
  ConversionCases cases;
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    cases.Add(byte, std::bit_cast<u32>(xenos::PWLGammaByteToRoundTripLinear(byte)));
  }
  return cases;
}

}  // namespace rex::test
