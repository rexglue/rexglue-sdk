/**
 * @file        tests/unit/gpu/zpd_interlock_counter_test.cpp
 * @brief       Layout and readback of the interlock occlusion sample counters.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <set>

#include <rex/types.h>

#include "gpu/xenos/zpd_interlock_counter.h"

namespace {

using rex::u32;
using rex::u64;
namespace counter = rex::gpu::zpd_interlock_counter;

/** CommandProcessor::kMaxOcclusionQueries, the host query indices. */
constexpr u32 kSlotCount = 8192;

}  // namespace

REX_TEST_CASE("Each pixel of a 4x4 tile adds to its own counter copy", "[gpu]") {
  std::set<u32> copies;
  for (u32 y = 0; y < 4; ++y) {
    for (u32 x = 0; x < 4; ++x) {
      copies.insert(counter::GetCopyIndex(x, y));
      // The tile repeats.
      CHECK(counter::GetCopyIndex(x + 4, y + 8) == counter::GetCopyIndex(x, y));
    }
  }
  CHECK(copies.size() == counter::kCopies);
  CHECK(*copies.rbegin() == counter::kCopies - 1);
  CHECK(counter::GetCopyIndex(1, 0) == 1);
  CHECK(counter::GetCopyIndex(0, 1) == 4);
  CHECK(counter::GetCopyIndex(3, 3) == 15);
}

REX_TEST_CASE("Interlock counter copies are in separate 128-byte lines of their slot", "[gpu]") {
  CHECK(counter::kSlotBytes == 2048);
  CHECK(counter::GetCounterWord(0, 0, 0) == 0);
  CHECK(counter::GetCounterWord(0, 1, 0) == 32);
  CHECK(counter::GetCounterWord(0, 3, 3) == 15 * 32);
  CHECK(counter::GetCounterWord(2, 1, 1) == 2 * 512 + 5 * 32);
  // The last word of the last slot is in a buffer of a slot per host occlusion query.
  CHECK(u64{counter::GetCounterWord(kSlotCount - 1, 3, 3)} * sizeof(u32) <
        u64{counter::kSlotBytes} * kSlotCount);
}

REX_TEST_CASE("Interlock counter readback packs the copies of a slot", "[gpu]") {
  for (u32 slot : {0u, 1u, 77u, kSlotCount - 1}) {
    CAPTURE(slot);
    const auto copies = counter::GetReadbackCopies(slot);
    for (u32 i = 0; i < counter::kCopies; ++i) {
      CHECK(copies[i].source_offset ==
            u64{slot} * counter::kSlotBytes + u64{i} * counter::kCopyStrideBytes);
      CHECK(copies[i].source_offset ==
            u64{counter::GetCounterWord(slot, i & 3, i >> 2)} * sizeof(u32));
      CHECK(copies[i].dest_offset == u64{slot} * 64 + u64{i} * 4);
    }
    CHECK(copies.back().dest_offset + sizeof(u32) == u64{slot + 1} * counter::kReadbackSlotBytes);
  }
}

REX_TEST_CASE("Interlock counter readback sums the copies beyond 32 bits", "[gpu]") {
  std::array<u32, counter::kCopies> counters = {};
  CHECK(counter::SumReadbackSlot(counters) == 0);
  counters[0] = 5;
  counters[15] = 7;
  CHECK(counter::SumReadbackSlot(counters) == 12);
  counters.fill(UINT32_C(0xFFFFFFFF));
  CHECK(counter::SumReadbackSlot(counters) == u64{0xFFFFFFFF} * counter::kCopies);
}
