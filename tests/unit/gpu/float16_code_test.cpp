/**
 * @file        tests/unit/gpu/float16_code_test.cpp
 * @brief       The shader code steps of the Xenos float16 decode and encode against console
 * results.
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
#include <span>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "xenos/shader/float16_code.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace {

using rex::u16;
using rex::u32;
using rex::u8;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;
using rex::test::ReadConsoleRecords;
namespace fetch = rex::gpu::fetch;
namespace float16 = rex::gpu::float16;

/** The value classes of a float16 that the records are counted by. */
enum class Float16Class : u8 { kZero, kDenormal, kNormal, kExponent31, kCount };

Float16Class GetFloat16Class(u32 half) {
  const u32 magnitude = half & 0x7FFF;
  if (!magnitude) {
    return Float16Class::kZero;
  }
  if (magnitude < 0x0400) {
    return Float16Class::kDenormal;
  }
  return magnitude >= 0x7C00 ? Float16Class::kExponent31 : Float16Class::kNormal;
}

/** The decode steps on the three CPU emitters. They give the same bits or the result is false. */
struct HostDecode {
  u32 bits = 0;
  bool is_same = false;
};

HostDecode DecodeOnHost(u32 half) {
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  fetch::HostCodeEmitter host_emitter;
  const u32 msb_bits = float16::DecodeCodeEmitter(msb_emitter).Decode(half);
  const u32 firstbit_bits = float16::DecodeCodeEmitter(firstbit_emitter).Decode(half);
  const u32 host_bits = float16::DecodeCodeEmitter(host_emitter).Decode(half);
  return {msb_bits, msb_bits == firstbit_bits && msb_bits == host_bits &&
                        !msb_emitter.IsMisused() && !firstbit_emitter.IsMisused()};
}

/** Matched and total records, for each sign bit of the float16 and each class of its value. */
struct Score {
  std::array<std::array<u32, static_cast<size_t>(Float16Class::kCount)>, 2> matched = {};
  std::array<std::array<u32, static_cast<size_t>(Float16Class::kCount)>, 2> total = {};

  void Add(u32 half, bool is_match) {
    const size_t sign = (half >> 15) & 1;
    const size_t value_class = static_cast<size_t>(GetFloat16Class(half));
    matched[sign][value_class] += static_cast<u32>(is_match);
    ++total[sign][value_class];
  }
  u32 GetTotal(size_t sign, Float16Class value_class) const {
    return total[sign][static_cast<size_t>(value_class)];
  }
};

/**
 * Scores the decode against the records of a fixture.
 *
 * @param half_column The column of the float16.
 * @param result_columns The columns that hold its float32 bits.
 */
Score ScoreRecords(const ConsoleRecords& records, size_t half_column,
                   std::span<const size_t> result_columns) {
  Score score;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 half = record[half_column];
    const HostDecode decode = DecodeOnHost(half);
    bool is_match = decode.is_same;
    for (const size_t column : result_columns) {
      is_match &= decode.bits == record[column];
    }
    if (!is_match) {
      UNSCOPED_INFO(records.issue << " record " << i << std::hex << " half " << half << " gives "
                                  << decode.bits);
    }
    score.Add(half, is_match);
  }
  return score;
}

/** Every record matches, and both signs hold denormals and exponent 31. */
void CheckScore(const Score& score) {
  CHECK(score.matched == score.total);
  for (size_t sign = 0; sign < 2; ++sign) {
    CAPTURE(sign);
    CHECK(score.GetTotal(sign, Float16Class::kDenormal) != 0);
    CHECK(score.GetTotal(sign, Float16Class::kNormal) != 0);
    CHECK(score.GetTotal(sign, Float16Class::kExponent31) != 0);
  }
}

REX_TEST_CASE("The float16 decode steps give the console's vertex fetch results (V-HALF)",
              "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("V-HALF.txt");
  REQUIRE(records.issue == "V-HALF");
  REQUIRE(records.columns == "half,x,y");
  constexpr size_t kResultColumns[] = {1, 2};
  CheckScore(ScoreRecords(records, 0, kResultColumns));
}

REX_TEST_CASE("The float16 decode steps give the console's texture fetch results (T-HALF)",
              "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-HALF.txt");
  REQUIRE(records.issue == "T-HALF");
  REQUIRE(records.columns == "format,component,h,value");
  constexpr size_t kResultColumns[] = {3};
  CheckScore(ScoreRecords(records, 2, kResultColumns));
}

REX_TEST_CASE(
    "The float16 decode steps give the console's results in every texture sign mode (T-SIGNFLOAT)",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-SIGNFLOAT.txt");
  REQUIRE(records.issue == "T-SIGNFLOAT");
  REQUIRE(records.columns == "format,sign,number,component,h,value");
  constexpr size_t kResultColumns[] = {5};
  CheckScore(ScoreRecords(records, 4, kResultColumns));
  // Unsigned, signed and biased, each in the fraction and the integer number mode.
  u32 matched[3][2] = {};
  u32 total[3][2] = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[1] < 3);
    REQUIRE(record[2] < 2);
    const HostDecode decode = DecodeOnHost(record[4]);
    matched[record[1]][record[2]] += static_cast<u32>(decode.is_same && decode.bits == record[5]);
    ++total[record[1]][record[2]];
  }
  for (size_t sign_mode = 0; sign_mode < 3; ++sign_mode) {
    for (size_t number_mode = 0; number_mode < 2; ++number_mode) {
      CAPTURE(sign_mode, number_mode);
      CHECK(total[sign_mode][number_mode] != 0);
      CHECK(matched[sign_mode][number_mode] == total[sign_mode][number_mode]);
    }
  }
}

REX_TEST_CASE("The float16 encode steps give the console's memory export results (M-HALF)",
              "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("M-HALF.txt");
  REQUIRE(records.issue == "M-HALF");
  REQUIRE(records.columns == "value,half");
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    CPUCodeEmitter emitter;
    const u32 half = float16::EncodeCodeEmitter(emitter).Encode(record[0]);
    INFO("record " << i << std::hex << " value " << record[0]);
    CHECK(half == record[1]);
    CHECK_FALSE(emitter.IsMisused());
  }
}

REX_TEST_CASE("The float16 encode steps return every float16 to itself", "[gpu]") {
  u32 mismatches = 0;
  for (u32 half = 0; half <= 0xFFFF; ++half) {
    CPUCodeEmitter emitter;
    const u32 bits = float16::DecodeCodeEmitter(emitter).Decode(half);
    mismatches += static_cast<u32>(float16::EncodeCodeEmitter(emitter).Encode(bits) != half);
  }
  CHECK(mismatches == 0);
}

REX_TEST_CASE("The float16 decode steps give one result on every emitter for every value",
              "[gpu]") {
  u32 differing = 0;
  u32 mismatches = 0;
  u32 upper_bit_mismatches = 0;
  u32 specials = 0;
  for (u32 half = 0; half <= 0xFFFF; ++half) {
    const HostDecode decode = DecodeOnHost(half);
    differing += static_cast<u32>(!decode.is_same);
    // The CPU conversion the shader interpreter uses.
    mismatches += static_cast<u32>(
        decode.bits != std::bit_cast<u32>(rex::xenos::HalfToFloat(static_cast<u16>(half), true)));
    // Bits 16 to 31 of the input are ignored.
    upper_bit_mismatches +=
        static_cast<u32>(DecodeOnHost(half | (~half << 16)).bits != decode.bits);
    // No infinity and no NaN.
    specials += static_cast<u32>((decode.bits & 0x7F800000) == 0x7F800000);
  }
  CHECK(differing == 0);
  CHECK(mismatches == 0);
  CHECK(upper_bit_mismatches == 0);
  CHECK(specials == 0);
}

}  // namespace
