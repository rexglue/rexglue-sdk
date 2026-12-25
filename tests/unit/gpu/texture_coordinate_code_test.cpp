/**
 * @file        tests/unit/gpu/texture_coordinate_code_test.cpp
 * @brief       The shader code steps of the texel coordinate of a texture fetch and of getWeights.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cstddef>
#include <ios>
#include <limits>
#include <map>
#include <span>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"

namespace {

using rex::f32;
using rex::i32;
using rex::i64;
using rex::u32;
using rex::test::CPUCodeEmitter;
namespace fetch = rex::gpu::fetch;

constexpr u32 kSizes[] = {1, 2, 5, 600, 8192, (u32{1} << 24) - 1, u32{1} << 24};
constexpr u32 kMantissas[] = {0, 1, 0x400000, 0x555555, 0x7FFFFF};

/** The bits of the getWeights result of an axis with a normalized coordinate. */
u32 GetWeightBits(CPUCodeEmitter& e, u32 bits, u32 size, u32 clamp_mode, bool is_linear) {
  if (!size || !is_linear) {
    return 0;
  }
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  const auto coordinate = coordinates.Coordinate(bits, size, clamp_mode, false);
  const u32 weight = coordinates.LinearWeight(coordinate, size, clamp_mode);
  return std::bit_cast<u32>(static_cast<f32>(weight) / 64.0f);
}

}  // namespace

REX_TEST_CASE(
    "The texel coordinate steps keep every shift below 32 and every tap inside the range of the "
    "tap steps",
    "[gpu]") {
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  fetch::TapIndexCodeEmitter taps(e);
  u32 bad_weights = 0;
  u32 bad_taps = 0;
  u32 far_taps = 0;
  u32 different_weights = 0;
  u32 outside_texels = 0;
  for (u32 high = 0; high < 512; ++high) {
    for (const u32 mantissa : kMantissas) {
      const u32 bits = (high << 23) | mantissa;
      for (const u32 size : kSizes) {
        for (u32 mode = 0; mode < 8; ++mode) {
          for (const bool is_unnormalized : {false, true}) {
            const auto coordinate = coordinates.Coordinate(bits, size, mode, is_unnormalized);
            const u32 point = coordinates.PointTap(coordinate);
            const auto linear = coordinates.LinearTaps(coordinate, size, mode);
            bad_weights += static_cast<u32>(linear.first_weight + linear.second_weight != 64 ||
                                            linear.second_weight > 63);
            bad_taps += static_cast<u32>(linear.second != linear.first + 1);
            if (mode < 2) {
              // The tap steps take a tap at most one period outside the axis.
              const i64 period = i64{size} << mode;
              const i64 first = static_cast<i32>(linear.first);
              const i64 point_tap = static_cast<i32>(point);
              far_taps += static_cast<u32>(first < -period - 1 || first + 1 > period);
              far_taps += static_cast<u32>(point_tap < -period || point_tap >= period);
            }
            // getWeights keeps the sign that clamp mode 5 removes from the taps.
            const bool is_mirrored = mode == 5 && coordinate.is_negative;
            const u32 expected_weight =
                is_mirrored ? (64 - linear.second_weight) % 64 : linear.second_weight;
            const u32 weight = coordinates.LinearWeight(coordinate, size, mode);
            different_weights += static_cast<u32>(weight != expected_weight);
            outside_texels += static_cast<u32>(taps.Index(point, size, mode, false).index >= size);
            outside_texels +=
                static_cast<u32>(taps.Index(linear.first, size, mode, true).index >= size);
            outside_texels +=
                static_cast<u32>(taps.Index(linear.second, size, mode, true).index >= size);
          }
        }
      }
    }
  }
  CHECK(bad_weights == 0);
  CHECK(bad_taps == 0);
  CHECK(far_taps == 0);
  CHECK(different_weights == 0);
  CHECK(outside_texels == 0);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The taps of a fetch are the texels around the texel coordinate", "[gpu]") {
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  struct Case {
    f32 texels;
    u32 clamp_mode;
    i32 point;
    i32 first;
    u32 second_weight;
  };
  // Unnormalized coordinates on an axis of 8 texels.
  constexpr Case kCases[] = {
      {0.0f, 2, 0, -1, 32},    {0.5f, 2, 0, 0, 0},      {3.75f, 2, 3, 3, 16},
      {-0.25f, 2, -1, -1, 16}, {-1.0f, 6, -1, -2, 32},  {7.984375f, 6, 7, 7, 31},
      {9.25f, 4, 9, 7, 32},    {-0.25f, 4, -1, -1, 32}, {3.76f, 2, 3, 3, 16},
  };
  for (const Case& c : kCases) {
    CAPTURE(c.texels, c.clamp_mode);
    const auto coordinate =
        coordinates.Coordinate(std::bit_cast<u32>(c.texels), 8, c.clamp_mode, true);
    CHECK(static_cast<i32>(coordinates.PointTap(coordinate)) == c.point);
    const auto linear = coordinates.LinearTaps(coordinate, 8, c.clamp_mode);
    CHECK(static_cast<i32>(linear.first) == c.first);
    CHECK(linear.second_weight == c.second_weight);
    CHECK(coordinates.LinearWeight(coordinate, 8, c.clamp_mode) == c.second_weight);
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The layer steps give the console's blends of a stacked texture (T-UNNORM)",
              "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-UNNORM.layers.txt");
  REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  fetch::TapIndexCodeEmitter taps(e);
  size_t matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 mode = record[1];
    const u32 size = record[3];
    const auto coordinate = coordinates.Coordinate(record[2], size, mode, record[0] != 0);
    const auto layers = coordinates.StackLayerTaps(coordinate, size, mode);
    // The console blends each byte of the two floats.
    const std::array<u32, 2> weights = {layers.first_weight, layers.second_weight};
    std::array<u32, 4> sums = {};
    for (size_t tap = 0; tap < 2; ++tap) {
      const auto texel = taps.Index(tap ? layers.second : layers.first, size, mode, true);
      const f32 value = static_cast<f32>(record[4] + texel.index * record[5]);
      const u32 word = texel.is_border != 0 ? 0 : std::bit_cast<u32>(value);
      for (u32 byte = 0; byte < 4; ++byte) {
        sums[byte] += (word >> (byte * 8) & 0xFF) * weights[tap];
      }
    }
    u32 blend = 0;
    for (u32 byte = 0; byte < 4; ++byte) {
      blend |= sums[byte] / 64 << (byte * 8);
    }
    if (blend != record[6]) {
      UNSCOPED_INFO("record " << i);
    }
    matched += blend == record[6];
    CHECK((layers.second_weight & 1) == 0);
  }
  CHECK(matched == records.count);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The face steps give the face of a z coordinate and limit x and y to it", "[gpu]") {
  constexpr u32 kSize = 8;
  constexpr u32 kFaceClampMode = 4;
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  const auto get_face = [&coordinates](f32 z) { return coordinates.Face(std::bit_cast<u32>(z)); };
  for (u32 face = 0; face < 6; ++face) {
    CHECK(get_face(static_cast<f32>(face)) == face);
    CHECK(get_face(static_cast<f32>(face) + 0.75f) == face);
    CHECK(get_face(-static_cast<f32>(face)) == face);
  }
  for (const f32 z : {6.0f, 7.5f, 100.0f, 1e30f, std::numeric_limits<f32>::infinity(),
                      std::numeric_limits<f32>::quiet_NaN()}) {
    CHECK(get_face(z) == 0);
    CHECK(get_face(-z) == 0);
  }
  const auto get_texels = [&](f32 coordinate, bool is_unnormalized) {
    const auto normalized = is_unnormalized
                                ? decltype(coordinates)::NormalizedCoordinate{0, 0}
                                : coordinates.Normalized(std::bit_cast<u32>(coordinate));
    const u32 texels = is_unnormalized ? coordinates.TexelCount(std::bit_cast<u32>(coordinate)) : 0;
    const auto at_level =
        coordinates.AtLevel(coordinates.FromFaceStart(normalized), texels, kSize, kFaceClampMode);
    return coordinates.LimitToFace(at_level, kSize);
  };
  CHECK(get_texels(1.0f, false) == 0);
  CHECK(get_texels(0.5f, false) == 0);
  CHECK(get_texels(-3.0f, false) == 0);
  CHECK(get_texels(1.5f, false) == 4 * 64);
  CHECK(get_texels(1.875f, false) == 7 * 64);
  CHECK(get_texels(2.0f, false) == 8 * 64);
  CHECK(get_texels(1e30f, false) == 8 * 64);
  CHECK(get_texels(11.5f, true) == 3 * 64 + 32);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The center steps limit the coordinate of a cube fetch to the face", "[gpu]") {
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  struct Case {
    f32 coordinate;
    u32 whole;
    u32 fraction;
  };
  // A face coordinate is 1 to 2, and the center counts from 1.
  constexpr Case kCases[] = {
      {0.25f, 0, 0},           {-3.0f, 0, 0}, {1.0f, 0, 0},       {1.25f, 0, 0x40000000},
      {1.875f, 0, 0xE0000000}, {2.0f, 1, 0},  {2.5f, 1, 0},       {1e30f, 1, 0},
      {kInfinity, 1, 0},       {kNaN, 1, 0},  {-kInfinity, 0, 0}, {-kNaN, 0, 0},
  };
  for (const Case& c : kCases) {
    CAPTURE(c.coordinate);
    const auto normalized = coordinates.Normalized(std::bit_cast<u32>(c.coordinate));
    const auto center = coordinates.LimitCenterToFace(coordinates.FromFaceStart(normalized));
    CHECK(center.whole == c.whole);
    CHECK(center.fraction == c.fraction);
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The weight steps give the console's getWeights results (T-GETWEIGHTS)", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-GETWEIGHTS.txt");
  REQUIRE(records.issue == "T-GETWEIGHTS");
  REQUIRE(records.columns == "width,height,depth,linear,layer_linear,layer_mode,x,y,z,wx,wy,wz");
  CPUCodeEmitter e;
  u32 matched = 0;
  // By the clamp mode of the layers, for stacks with a linear layer filter.
  std::map<u32, u32> layer_mode_records;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const bool is_linear = record[3] != 0;
    const bool is_layer_linear = record[4] != 0;
    const u32 layer_mode = record[5];
    const std::array<u32, 3> weights = {
        GetWeightBits(e, record[6], record[0], 0, is_linear),
        GetWeightBits(e, record[7], record[1], 0, is_linear),
        GetWeightBits(e, record[8], record[2], layer_mode, is_layer_linear)};
    const std::array<u32, 3> expected = {record[9], record[10], record[11]};
    if (weights != expected) {
      UNSCOPED_INFO("record " << i << std::hex << " gives " << weights[0] << " " << weights[1]
                              << " " << weights[2]);
    }
    matched += static_cast<u32>(weights == expected);
    if (is_layer_linear) {
      ++layer_mode_records[layer_mode];
    }
  }
  CHECK(matched == records.count);
  CHECK(layer_mode_records.size() == 7);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("An offset adds to the texel coordinate with its sign", "[gpu]") {
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  u32 different = 0;
  for (const i32 texels : {0, 1, 31, 32, 63, 64, 511, 512, 513, 0x40000000}) {
    for (const bool is_negative : {false, true}) {
      for (i32 offset = -512; offset <= 480; offset += 32) {
        const i64 value = is_negative ? -i64{texels} : i64{texels};
        const auto sum = coordinates.AddOffset({static_cast<u32>(texels), u32{is_negative}},
                                               static_cast<u32>(offset));
        const i64 actual = sum.is_negative ? -i64{sum.magnitude} : i64{sum.magnitude};
        different += static_cast<u32>(actual != value + offset);
      }
    }
  }
  CHECK(different == 0);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The offset steps give the console's getWeights results (T-WEIGHTOFFSET)", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-WEIGHTOFFSET.txt");
  REQUIRE(records.columns ==
          "width,height,depth,mode,layer_mode,offset_x,offset_y,offset_z,x,y,z,wx,wy,wz");
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  u32 matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    bool is_equal = true;
    for (u32 axis = 0; axis < 3; ++axis) {
      const u32 size = record[axis];
      u32 weight = 0;
      if (size) {
        const u32 mode = record[axis == 2 ? 4 : 3];
        const auto coordinate = coordinates.Coordinate(record[8 + axis], size, mode, false);
        const auto sum = coordinates.AddOffset(coordinate, record[5 + axis] * 32);
        weight = coordinates.LinearWeight(sum, size, mode);
      }
      is_equal &= std::bit_cast<u32>(static_cast<f32>(weight) / 64.0f) == record[11 + axis];
    }
    if (!is_equal) {
      UNSCOPED_INFO("record " << i);
    }
    matched += static_cast<u32>(is_equal);
  }
  CHECK(matched == records.count);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The face steps give the console's getWeights results of cube maps (T-WEIGHTCUBE)",
              "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-WEIGHTCUBE.txt");
  REQUIRE(records.columns == "size,linear,mode,s,t,wx,wy,wz");
  constexpr u32 kClampToHalfway = 4;
  CPUCodeEmitter e;
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  u32 matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 size = record[0];
    bool is_equal = record[7] == 0;
    for (u32 axis = 0; axis < 2; ++axis) {
      const auto coordinate = coordinates.FaceCoordinate(record[3 + axis], size, record[2], false);
      const u32 weight = coordinates.LinearWeight(coordinate, size, kClampToHalfway);
      const u32 expected = record[1] ? weight : 0;
      is_equal &= std::bit_cast<u32>(static_cast<f32>(expected) / 64.0f) == record[5 + axis];
    }
    if (!is_equal) {
      UNSCOPED_INFO("record " << i);
    }
    matched += static_cast<u32>(is_equal);
  }
  CHECK(matched == records.count);
  CHECK(!e.IsMisused());
}
