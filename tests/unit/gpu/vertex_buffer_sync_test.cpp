/**
 * @file        tests/unit/gpu/vertex_buffer_sync_test.cpp
 * @brief       Tests of the vertex buffer sync bits against CPU writes to guest memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "fake_title_context.h"
#include "gpu_test_doubles.h"
#include "gpu/xenos/draw_range_gather.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::GatherVertexFetchRanges;
using rex::gpu::RevalidateVertexFetchSync;
using rex::gpu::VertexFetchGatherError;
using rex::test::FakeTitleContext;
using rex::test::TestSharedMemory;
using Ranges = std::vector<std::pair<u32, u32>>;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kBufferAddress = 0x00100000;
constexpr u32 kBufferBytes = 0x1000;

/** A CPU write of exactly the range, as from a write fault. */
void WriteFromCpu(TestSharedMemory& shared, u32 address, u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

bool IsValid(TestSharedMemory& shared, u32 address, u32 length) {
  auto lock = shared.AcquireLock();
  return shared.IsRangeValid(lock, address, length);
}

/** The vertex buffer state of a command processor, drawing with fetch constant 0. */
struct Draws {
  TestSharedMemory& shared;
  rex::xenos::VertexFetch fetch{};
  u64 in_sync[2] = {};
  u64 synced_generation = 0;

  explicit Draws(TestSharedMemory& shared_memory) : shared(shared_memory) {
    fetch.type = rex::xenos::FetchConstantType::kVertex;
    fetch.address = kBufferAddress >> 2;
    fetch.size = kBufferBytes >> 2;
    synced_generation = shared.GetInvalidationGeneration();
  }

  /** Gathers and requests the ranges like a backend draw, and returns the gathered ranges. */
  Ranges Draw(bool revalidate) {
    if (revalidate) {
      RevalidateVertexFetchSync(in_sync, synced_generation, shared.GetInvalidationGeneration());
    }
    const u32 bitmap[3] = {1, 0, 0};
    Ranges ranges;
    u64 gathered[2] = {};
    REQUIRE(GatherVertexFetchRanges(
                bitmap, in_sync, false, [this](u32) { return fetch; }, ranges, gathered)
                .error == VertexFetchGatherError::kNone);
    REQUIRE(shared.RequestRanges(ranges.data(), ranges.size()));
    in_sync[0] |= gathered[0];
    in_sync[1] |= gathered[1];
    return ranges;
  }
};

}  // namespace

REX_TEST_CASE("The vertex fetch sync keeps its bits while the generation is unchanged",
              "[gpu][xenos]") {
  u64 in_sync[2] = {0b101, u64{1} << 31};
  u64 synced_generation = 7;
  CHECK_FALSE(RevalidateVertexFetchSync(in_sync, synced_generation, 7));
  CHECK(in_sync[0] == 0b101);
  CHECK(in_sync[1] == u64{1} << 31);
  CHECK(synced_generation == 7);
}

REX_TEST_CASE("The vertex fetch sync clears its bits once when the generation changes",
              "[gpu][xenos]") {
  u64 in_sync[2] = {0b101, u64{1} << 31};
  u64 synced_generation = 7;
  CHECK(RevalidateVertexFetchSync(in_sync, synced_generation, 8));
  CHECK(in_sync[0] == 0);
  CHECK(in_sync[1] == 0);
  CHECK(synced_generation == 8);

  in_sync[0] = 0b10;
  CHECK_FALSE(RevalidateVertexFetchSync(in_sync, synced_generation, 8));
  CHECK(in_sync[0] == 0b10);
}

REX_TEST_CASE_METHOD(Fixture,
                     "CPU invalidations advance the shared memory generation and GPU writes do not",
                     "[gpu][xenos]") {
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);

  u64 generation = shared.GetInvalidationGeneration();
  REQUIRE(shared.RequestRange(kBufferAddress, kBufferBytes));
  CHECK(shared.GetInvalidationGeneration() == generation);
  shared.RangeWrittenByGPU(kBufferAddress, kBufferBytes);
  CHECK(shared.GetInvalidationGeneration() == generation);

  WriteFromCpu(shared, kBufferAddress, 4);
  CHECK(shared.GetInvalidationGeneration() != generation);
  generation = shared.GetInvalidationGeneration();

  shared.InvalidateAllPages();
  CHECK(shared.GetInvalidationGeneration() != generation);
  generation = shared.GetInvalidationGeneration();

  shared.ClearCache();
  CHECK(shared.GetInvalidationGeneration() != generation);
}

REX_TEST_CASE_METHOD(Fixture,
                     "Without revalidation a CPU write under an in sync vertex buffer is not "
                     "uploaded until the frame ends",
                     "[gpu][xenos]") {
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  Draws draws(shared);

  CHECK(draws.Draw(false) == Ranges{{kBufferAddress, kBufferBytes}});
  const u32 uploads = shared.uploads;
  CHECK(draws.Draw(false).empty());

  WriteFromCpu(shared, kBufferAddress + 0x100, 4);
  // The fetch constant was not rewritten, so the draw skips the buffer and its page stays stale.
  CHECK(draws.Draw(false).empty());
  CHECK(shared.uploads == uploads);
  CHECK_FALSE(IsValid(shared, kBufferAddress, kBufferBytes));
}

REX_TEST_CASE_METHOD(Fixture,
                     "With revalidation a CPU write under an in sync vertex buffer is uploaded at "
                     "the next draw",
                     "[gpu][xenos]") {
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  Draws draws(shared);

  CHECK(draws.Draw(true) == Ranges{{kBufferAddress, kBufferBytes}});
  const u32 uploads = shared.uploads;
  // No write since, so the buffer stays in sync.
  CHECK(draws.Draw(true).empty());
  CHECK(shared.uploads == uploads);

  WriteFromCpu(shared, kBufferAddress + 0x100, 4);
  CHECK(draws.Draw(true) == Ranges{{kBufferAddress, kBufferBytes}});
  CHECK(shared.uploads == uploads + 1);
  CHECK(IsValid(shared, kBufferAddress, kBufferBytes));

  CHECK(draws.Draw(true).empty());
  CHECK(shared.uploads == uploads + 1);
}
