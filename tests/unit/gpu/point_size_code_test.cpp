/**
 * @file        tests/unit/gpu/point_size_code_test.cpp
 * @brief       The shader code steps of a written point size against console results.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <ios>
#include <span>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "point_size_records.h"
#include "shadergen/point_size_code.h"

namespace {

using rex::u32;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;

/** The steps on the CPU emitter. A step the targets leave open fails the test. */
u32 GetEighths(u32 bits, u32 minimum, u32 maximum) {
  CPUCodeEmitter emitter;
  const u32 eighths = rex::gpu::EmitPointSizeEighths(emitter, bits, minimum, maximum);
  REQUIRE_FALSE(emitter.IsMisused());
  return eighths;
}

}  // namespace

REX_TEST_CASE("R-POINTSIZE: the point size steps give the points the console draws",
              "[gpu][shader][console]") {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("R-POINTSIZE.txt");
  REQUIRE(records.column_count == 6);
  REQUIRE(records.count == 384);
  u32 matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 eighths = GetEighths(record[2], record[3] & 0xFFFF, record[3] >> 16);
    matched += rex::test::IsPointRecordLit(record, eighths) ? 1u : 0u;
  }
  CHECK(matched == records.count);
}

REX_TEST_CASE("The point size steps round and limit a written size", "[gpu][shader]") {
  for (const rex::test::PointSizeCase& test : rex::test::kPointSizeCases) {
    CAPTURE(std::hex, test.bits, test.minimum, test.maximum);
    CHECK(GetEighths(test.bits, test.minimum, test.maximum) == test.eighths);
  }
}
