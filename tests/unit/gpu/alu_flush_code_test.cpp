/**
 * @file        tests/unit/gpu/alu_flush_code_test.cpp
 * @brief       The shader code steps of the Xenos compare operand flush against console results.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cstddef>
#include <ios>
#include <span>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "xenos/shader/alu_flush_code.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;
using rex::test::GetHeaderField;
using rex::test::ReadConsoleRecords;
namespace alu = rex::gpu::alu;
namespace fetch = rex::gpu::fetch;

constexpr u32 kOne = 0x3F800000;

enum class Relation : u8 { kEqual, kNotEqual, kGreater, kGreaterEqual, kLess };

/** What an operation returns for a compare that holds and for one that does not. */
enum class Result : u8 {
  /** 1.0 or 0. */
  kOneOrZero,
  /** b or c. */
  kBOrC,
  /** a or b. */
  kAOrB,
};

/** An operation of the fixtures by the name in their `ops` header field. */
struct Operation {
  std::string_view name;
  Relation relation;
  /** The compare reads b, else it compares a with 0. */
  bool is_b_compared;
  Result result;
};

constexpr Operation kOperations[] = {
    {"seq", Relation::kEqual, true, Result::kOneOrZero},
    {"sne", Relation::kNotEqual, true, Result::kOneOrZero},
    {"sgt", Relation::kGreater, true, Result::kOneOrZero},
    {"sge", Relation::kGreaterEqual, true, Result::kOneOrZero},
    {"seqs", Relation::kEqual, false, Result::kOneOrZero},
    {"snes", Relation::kNotEqual, false, Result::kOneOrZero},
    {"sgts", Relation::kGreater, false, Result::kOneOrZero},
    {"sges", Relation::kGreaterEqual, false, Result::kOneOrZero},
    {"cndeq", Relation::kEqual, false, Result::kBOrC},
    {"cndge", Relation::kGreaterEqual, false, Result::kBOrC},
    {"cndgt", Relation::kGreater, false, Result::kBOrC},
    {"max", Relation::kGreaterEqual, true, Result::kAOrB},
    {"maxs", Relation::kGreaterEqual, true, Result::kAOrB},
    {"min", Relation::kLess, true, Result::kAOrB},
    {"mins", Relation::kLess, true, Result::kAOrB},
};

/** Returns the operations of the `ops` header field in the order of their record indices. */
std::vector<const Operation*> GetOperations(const ConsoleRecords& records) {
  std::vector<const Operation*> operations;
  std::string_view rest = GetHeaderField(records, "ops");
  REQUIRE(!rest.empty());
  while (true) {
    const size_t end = rest.find(',');
    const std::string_view name = rest.substr(0, end);
    const Operation* found = nullptr;
    for (const Operation& operation : kOperations) {
      if (operation.name == name) {
        found = &operation;
      }
    }
    INFO("unknown operation " << name);
    REQUIRE(found != nullptr);
    operations.push_back(found);
    if (end == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(end + 1);
  }
  return operations;
}

bool IsDenormal(u32 bits) {
  return !(bits & 0x7F800000) && (bits & 0x007FFFFF);
}

/** A float compare of the host CPU, false for every relation with a NaN except kNotEqual. */
bool Holds(Relation relation, u32 left_bits, u32 right_bits) {
  const f32 left = std::bit_cast<f32>(left_bits);
  const f32 right = std::bit_cast<f32>(right_bits);
  switch (relation) {
    case Relation::kEqual:
      return left == right;
    case Relation::kNotEqual:
      return left != right;
    case Relation::kGreater:
      return left > right;
    case Relation::kGreaterEqual:
      return left >= right;
    case Relation::kLess:
      return left < right;
  }
  return false;
}

/** Whether the host CPU compares a denormal as a value that is not 0, read at run time. */
bool HostKeepsDenormals() {
  volatile u32 lowest_denormal = 1;
  return Holds(Relation::kGreater, lowest_denormal, 0);
}

/** The flush steps on the three CPU emitters. They give the same bits or the result is false. */
struct HostFlush {
  u32 bits = 0;
  bool is_same = false;
};

HostFlush FlushOnHost(u32 bits) {
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  fetch::HostCodeEmitter host_emitter;
  const u32 msb_bits = alu::FlushCodeEmitter(msb_emitter).Flush(bits);
  const u32 firstbit_bits = alu::FlushCodeEmitter(firstbit_emitter).Flush(bits);
  const u32 host_bits = alu::FlushCodeEmitter(host_emitter).Flush(bits);
  return {msb_bits, msb_bits == firstbit_bits && msb_bits == host_bits &&
                        !msb_emitter.IsMisused() && !firstbit_emitter.IsMisused()};
}

/**
 * Runs an operation with a host float compare.
 *
 * @param operation The operation.
 * @param a The bits of operand a.
 * @param b The bits of operand b.
 * @param c The bits of operand c.
 * @param compared_a The bits the compare reads for a.
 * @param compared_b The bits the compare reads for b.
 * @return The result bits. A selected operand keeps the bits of a, b or c.
 */
u32 Run(const Operation& operation, u32 a, u32 b, u32 c, u32 compared_a, u32 compared_b) {
  const bool holds =
      Holds(operation.relation, compared_a, operation.is_b_compared ? compared_b : 0);
  switch (operation.result) {
    case Result::kOneOrZero:
      return holds ? kOne : 0;
    case Result::kBOrC:
      return holds ? b : c;
    case Result::kAOrB:
      return holds ? a : b;
  }
  return 0;
}

/** Record counts of one operation. */
struct OperationScore {
  u32 total = 0;
  /** Records with a denormal in an operand the compare reads. */
  u32 with_denormal = 0;
  u32 matched_flushed = 0;
  u32 matched_unflushed = 0;
};

struct Score {
  std::vector<OperationScore> operations;
  u32 total = 0;
  u32 matched_flushed = 0;
  u32 matched_unflushed = 0;
};

/**
 * Scores the operations against the records of a fixture, with the compare operands flushed by
 * the emitted steps and with the operands as they are.
 *
 * @param records The fixture, with the columns op, a, b, c and result.
 * @return The counts for each operation of the `ops` header field and their sums.
 */
Score ScoreRecords(const ConsoleRecords& records) {
  REQUIRE(records.columns == "op,a,b,c,result");
  const std::vector<const Operation*> operations = GetOperations(records);
  Score score;
  score.operations.resize(operations.size());
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[0] < operations.size());
    const Operation& operation = *operations[record[0]];
    const u32 a = record[1];
    const u32 b = record[2];
    const u32 c = record[3];
    const u32 console_result = record[4];
    const HostFlush flushed_a = FlushOnHost(a);
    const HostFlush flushed_b = FlushOnHost(b);
    const u32 flushed_result = Run(operation, a, b, c, flushed_a.bits, flushed_b.bits);
    const bool is_flushed_match =
        flushed_a.is_same && flushed_b.is_same && flushed_result == console_result;
    if (!is_flushed_match) {
      UNSCOPED_INFO(records.issue << " record " << i << " " << operation.name << std::hex << " a "
                                  << a << " b " << b << " c " << c << " gives " << flushed_result
                                  << " console " << console_result);
    }
    OperationScore& operation_score = score.operations[record[0]];
    ++operation_score.total;
    operation_score.with_denormal +=
        static_cast<u32>(IsDenormal(a) || (operation.is_b_compared && IsDenormal(b)));
    operation_score.matched_flushed += static_cast<u32>(is_flushed_match);
    operation_score.matched_unflushed +=
        static_cast<u32>(Run(operation, a, b, c, a, b) == console_result);
  }
  for (const OperationScore& operation_score : score.operations) {
    score.total += operation_score.total;
    score.matched_flushed += operation_score.matched_flushed;
    score.matched_unflushed += operation_score.matched_unflushed;
  }
  return score;
}

/**
 * Every record matches with the flush, every operation holds records with a denormal operand, and
 * the host compare alone matches the given count of records.
 */
void CheckScore(const Score& score, u32 expected_unflushed) {
  // The count without the flush is of a host that compares denormals as values.
  REQUIRE(HostKeepsDenormals());
  CHECK(score.matched_flushed == score.total);
  CHECK(score.matched_unflushed == expected_unflushed);
  CHECK(score.matched_unflushed < score.total);
  for (size_t i = 0; i < score.operations.size(); ++i) {
    CAPTURE(i);
    CHECK(score.operations[i].with_denormal != 0);
    CHECK(score.operations[i].matched_flushed == score.operations[i].total);
  }
}

REX_TEST_CASE(
    "The compare flush steps give the console's compare and conditional move results (A-COMPARE)",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("A-COMPARE.txt");
  REQUIRE(records.issue == "A-COMPARE");
  REQUIRE(records.count == 2155);
  // A host compare with no flush matches 1841 of the 2155 records.
  CheckScore(ScoreRecords(records), 1841);
}

REX_TEST_CASE("The compare flush steps give the console's max and min results (A-MAXMIN)",
              "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("A-MAXMIN.txt");
  REQUIRE(records.issue == "A-MAXMIN");
  REQUIRE(records.count == 1733);
  // A host compare with no flush matches 1723 of the 1733 records.
  CheckScore(ScoreRecords(records), 1723);
}

REX_TEST_CASE("The compare flush steps give one result on every emitter for every exponent",
              "[gpu]") {
  constexpr u32 kMantissas[] = {0, 1, 2, 0x00400000, 0x00555555, 0x007FFFFE, 0x007FFFFF};
  u32 differing = 0;
  u32 mismatches = 0;
  u32 denormal_results = 0;
  u32 repeat_mismatches = 0;
  for (u32 sign_and_exponent = 0; sign_and_exponent < 0x200; ++sign_and_exponent) {
    for (const u32 mantissa : kMantissas) {
      const u32 bits = (sign_and_exponent << 23) | mantissa;
      const HostFlush flushed = FlushOnHost(bits);
      differing += static_cast<u32>(!flushed.is_same);
      // A zero and a denormal give the sign bit, every other value keeps its bits.
      const u32 expected = (bits & 0x7F800000) ? bits : (bits & UINT32_C(0x80000000));
      mismatches += static_cast<u32>(flushed.bits != expected);
      denormal_results += static_cast<u32>(IsDenormal(flushed.bits));
      repeat_mismatches += static_cast<u32>(FlushOnHost(flushed.bits).bits != flushed.bits);
    }
  }
  CHECK(differing == 0);
  CHECK(mismatches == 0);
  CHECK(denormal_results == 0);
  CHECK(repeat_mismatches == 0);
}

}  // namespace
