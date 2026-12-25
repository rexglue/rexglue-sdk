/**
 * @file        tests/unit/gpu/texture_host_coordinate_code_test.cpp
 * @brief       The shader code steps of the coordinate of a texture fetch that a host sampler
 * reads.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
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
#include <cstddef>
#include <limits>
#include <span>
#include <string_view>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_host_coordinate_code.h"

namespace {

using rex::f32;
using rex::i32;
using rex::i64;
using rex::u32;
using rex::test::CPUCodeEmitter;
namespace fetch = rex::gpu::fetch;

using HostSteps = fetch::HostCoordinateCodeEmitter<CPUCodeEmitter>;
using ConsoleSteps = fetch::TexelCoordinateCodeEmitter<CPUCodeEmitter>;

/** The weight of a linear fetch at a cut, the one of the console steps for its 64ths. */
u32 GetCutWeight(ConsoleSteps& console, f32 cut, u32 size, u32 clamp_mode) {
  const u32 magnitude = static_cast<u32>(std::fabs(cut));
  return console.LinearWeight({magnitude, u32{std::signbit(cut)}}, size, clamp_mode);
}

/** The weight of getWeights of a hardware slot, the console steps on the second coordinate. */
u32 GetHostWeight(HostSteps& host, ConsoleSteps& console, f32 cut, u32 size, u32 clamp_mode) {
  const f32 coordinate = host.WeightsCoordinate(cut, static_cast<f32>(size));
  const auto texels = console.Coordinate(std::bit_cast<u32>(coordinate), size, clamp_mode, false);
  return console.LinearWeight(texels, size, clamp_mode);
}

/** The bits of a weight in 64ths. */
u32 GetWeightBits(u32 weight) {
  return std::bit_cast<u32>(static_cast<f32>(weight) / 64.0f);
}

/** Whether two magnitudes read the same texels of an axis. */
bool IsSameCoordinate(u32 a, u32 b, u32 size, u32 clamp_mode) {
  if (clamp_mode >= 2) {
    return a == b;
  }
  const u32 period = 64 * size << clamp_mode;
  return a % period == b % period;
}

/** The cut of a coordinate of a T-UNNORM record, with the step of an unnormalized one. */
f32 GetRecordCut(HostSteps& host, ConsoleSteps& console, std::span<const u32> record) {
  const u32 size = record[3];
  const f32 size_float = static_cast<f32>(size);
  f32 coordinate = std::bit_cast<f32>(record[2]);
  if (record[0]) {
    const f32 texels =
        host.UnnormalizedTexels(coordinate, size_float, console.CountsTexels(record[1]));
    coordinate = texels / size_float;
  }
  return host.Cut(coordinate, size_float);
}

/**
 * The texel that a host sampler with 8 bits of subtexel reads at a coordinate with a point filter,
 * -1 for the border.
 */
i32 GetHostTexel(f32 coordinate, u32 size, u32 clamp_mode) {
  const i64 fixed = static_cast<i64>(
      std::nearbyint(static_cast<double>(coordinate) * static_cast<double>(size) * 256.0));
  const i64 texel = fixed >> 8;
  const i64 last = i64{size} - 1;
  switch (clamp_mode) {
    case 0:
      return static_cast<i32>((texel % size + size) % size);
    case 1: {
      const i64 period = i64{size} * 2;
      const i64 position = (texel % period + period) % period;
      return static_cast<i32>(position < size ? position : period - 1 - position);
    }
    case 2:
    case 4:
      return static_cast<i32>(std::clamp<i64>(texel, 0, last));
    case 3:
    case 5:
      return static_cast<i32>(std::min(texel < 0 ? -1 - texel : texel, last));
    default:
      return texel < 0 || texel > last ? -1 : static_cast<i32>(texel);
  }
}

/** The face and the face coordinates that a host cube map reads at a direction. */
std::array<f32, 3> GetHostFace(const std::array<f32, 3>& direction) {
  const auto [x, y, z] = direction;
  f32 face = 0.0f;
  f32 s = 0.0f;
  f32 t = 0.0f;
  f32 major = 0.0f;
  if (std::fabs(x) >= std::fabs(y) && std::fabs(x) >= std::fabs(z)) {
    face = x < 0.0f ? 1.0f : 0.0f;
    s = x < 0.0f ? z : -z;
    t = -y;
    major = std::fabs(x);
  } else if (std::fabs(y) >= std::fabs(z)) {
    face = y < 0.0f ? 3.0f : 2.0f;
    s = x;
    t = y < 0.0f ? -z : z;
    major = std::fabs(y);
  } else {
    face = z < 0.0f ? 5.0f : 4.0f;
    s = z < 0.0f ? -x : x;
    t = -y;
    major = std::fabs(z);
  }
  return {face, (s / major + 1.0f) * 0.5f, (t / major + 1.0f) * 0.5f};
}

}  // namespace

REX_TEST_CASE(
    "The second cut of getWeights returns the cut of the fetch next to every limit of a 64th",
    "[gpu]") {
  CPUCodeEmitter e;
  HostSteps host(e);
  ConsoleSteps console(e);
  u32 different = 0;
  u32 different_faces = 0;
  for (u32 size = 1; size <= 8192; ++size) {
    const f32 size_float = static_cast<f32>(size);
    const i32 length = static_cast<i32>(size * 64);
    // Limits next to the ends of one and two periods, and far ones, below 2^22 64ths.
    const std::array<i32, 12> limits = {0,          1,           33,
                                        64,         length - 32, length,
                                        length + 1, length * 2,  static_cast<i32>(size * 37 + 5),
                                        0x20000,    0x200000,    0x3FFFFF};
    for (const i32 limit : limits) {
      const f32 at_limit = static_cast<f32>(limit) / (64.0f * size_float);
      for (const f32 next : {std::nextafter(at_limit, 0.0f), at_limit,
                             std::nextafter(at_limit, std::numeric_limits<f32>::infinity())}) {
        for (const f32 coordinate : {next, -next}) {
          const f32 cut = host.Cut(coordinate, size_float);
          if (std::fabs(cut) >= 4194304.0f) {
            continue;
          }
          for (u32 mode = 0; mode < 8; ++mode) {
            different += u32{GetHostWeight(host, console, cut, size, mode) !=
                             GetCutWeight(console, cut, size, mode)};
          }
          // A face coordinate is on the range of 1 to 2.
          if (std::fabs(cut) <= static_cast<f32>(length)) {
            const f32 face_coordinate = 1.0f + host.WeightsCoordinate(cut, size_float);
            const auto normalized = console.Normalized(std::bit_cast<u32>(face_coordinate));
            const auto texels = console.AtLevel(console.FromFaceStart(normalized), 0, size, 4);
            const u32 expected = std::signbit(cut) ? 0 : static_cast<u32>(cut);
            different_faces += u32{console.LimitToFace(texels, size) != expected};
          }
        }
      }
    }
  }
  CHECK(different == 0);
  CHECK(different_faces == 0);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The host steps give the console's getWeights results (T-GETWEIGHTS)", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-GETWEIGHTS.txt");
  REQUIRE(records.columns == "width,height,depth,linear,layer_linear,layer_mode,x,y,z,wx,wy,wz");
  CPUCodeEmitter e;
  HostSteps host(e);
  ConsoleSteps console(e);
  u32 error_term = 0;
  u32 rounded_product = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    CAPTURE(i);
    for (u32 axis = 0; axis < 3; ++axis) {
      CAPTURE(axis);
      const u32 size = record[axis];
      const bool is_linear = record[axis == 2 ? 4 : 3] != 0;
      const u32 mode = axis == 2 ? record[5] : 0;
      const u32 bits = record[6 + axis];
      const u32 expected = record[9 + axis];
      if (!size || !is_linear) {
        CHECK(expected == 0);
        continue;
      }
      const f32 coordinate = std::bit_cast<f32>(bits);
      REQUIRE(std::isfinite(coordinate));
      const f32 size_float = static_cast<f32>(size);
      const f32 cut = host.Cut(coordinate, size_float);
      const u32 weight = GetHostWeight(host, console, cut, size, mode);
      CHECK(weight == GetCutWeight(console, cut, size, mode));
      const auto exact = console.Coordinate(bits, size, mode, false);
      const u32 magnitude = static_cast<u32>(std::fabs(cut));
      if (IsSameCoordinate(magnitude, exact.magnitude, size, mode)) {
        CHECK(GetWeightBits(weight) == expected);
        continue;
      }
      // The float steps of the run-time translators cut to the next 64th, by the error term or
      // where the float32 product rounds up.
      CHECK(IsSameCoordinate(magnitude, exact.magnitude + 1, size, mode));
      CHECK(weight == console.LinearWeight({exact.magnitude + 1, exact.is_negative}, size, mode));
      const f32 product = std::trunc(coordinate * size_float * 64.0f);
      if (IsSameCoordinate(static_cast<u32>(std::fabs(product)), exact.magnitude, size, mode)) {
        ++error_term;
      } else {
        ++rounded_product;
      }
    }
  }
  CHECK(error_term == 160);
  CHECK(rounded_product == 24);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("getWeights has the weight of the cut that the fetch uses (T-UNNORM)", "[gpu]") {
  CPUCodeEmitter e;
  HostSteps host(e);
  ConsoleSteps console(e);
  for (const std::string_view name :
       {"T-UNNORM.point.txt", "T-UNNORM.linear.txt", "T-UNNORM.layers.txt"}) {
    CAPTURE(name);
    const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords(name);
    REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
    u32 different = 0;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      if (!std::isfinite(std::bit_cast<f32>(record[2]))) {
        continue;
      }
      const u32 mode = record[1];
      const u32 size = record[3];
      const f32 cut = GetRecordCut(host, console, record);
      different += u32{GetHostWeight(host, console, cut, size, mode) !=
                       GetCutWeight(console, cut, size, mode)};
    }
    CHECK(different == 0);
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The host steps give the console's texels of point fetches (T-UNNORM)", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-UNNORM.point.txt");
  REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
  CPUCodeEmitter e;
  HostSteps host(e);
  ConsoleSteps console(e);
  u32 mirrored_limits = 0;
  u32 next_cuts = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    CAPTURE(i);
    const u32 mode = record[1];
    const u32 size = record[3];
    const f32 size_float = static_cast<f32>(size);
    const f32 cut = GetRecordCut(host, console, record);
    // A NaN and an infinity read as the largest coordinate, the rule of the run-time translators.
    if (!std::isfinite(std::bit_cast<f32>(record[2]))) {
      CHECK(std::fabs(cut) == 1073741824.0f);
      continue;
    }
    const f32 coordinate =
        host.HalfwayClamp(host.FetchCoordinate(cut, size_float), size_float, mode);
    const i32 texel = GetHostTexel(coordinate, size, mode);
    const u32 value =
        texel < 0
            ? 0
            : std::bit_cast<u32>(static_cast<f32>(record[4] + static_cast<u32>(texel) * record[5]));
    if (value == record[6]) {
      continue;
    }
    const auto exact = console.Coordinate(record[2], size, mode, record[0] != 0);
    const u32 magnitude = static_cast<u32>(std::fabs(cut));
    if ((mode & 5) == 5 && std::signbit(cut) && magnitude % 64 == 0) {
      // Clamp modes 5 and 7 take the absolute value after the rounding offset, which leaves a
      // coordinate on a texel limit 3/2048 below it, and 8 bits of subtexel round that up.
      ++mirrored_limits;
    } else {
      CHECK(!IsSameCoordinate(magnitude, exact.magnitude, size, mode));
      ++next_cuts;
    }
  }
  CHECK(mirrored_limits == 8);
  CHECK(next_cuts == 2);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("A host cube map reads the direction of a face at the face coordinates", "[gpu]") {
  CPUCodeEmitter e;
  HostSteps host(e);
  for (u32 face = 0; face < 6; ++face) {
    for (const f32 s : {0.125f, 0.5f, 0.75f}) {
      for (const f32 t : {0.25f, 0.5f, 0.875f}) {
        CAPTURE(face, s, t);
        const auto read = GetHostFace(host.CubeDirection(s, t, face));
        CHECK(read[0] == static_cast<f32>(face));
        CHECK(read[1] == s);
        CHECK(read[2] == t);
      }
    }
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("A locked size is the size of the one mip level of the fetch constant", "[gpu]") {
  CPUCodeEmitter e;
  HostSteps host(e);
  CHECK(host.LockedSize(640, 0, 0) == 640);
  CHECK(host.LockedSize(640, 2, 2) == 160);
  CHECK(host.LockedSize(640, 2, 3) == 640);
  CHECK(host.LockedSize(5, 4, 4) == 1);
  CHECK(!e.IsMisused());
}
