/**
 * @file        tests/unit/gpu/packet_memory_write_test.cpp
 * @brief       Visibility of the stores of command processor packets to fetches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/types.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "test_memory.h"

namespace {

using rex::u32;

struct Scene {
  Scene() : title(rex::test::GetTestMemory()), memory(title) {}

  u32 Address(u32 page) const { return page << memory.PageSizeLog2(); }
  bool IsValid(u32 page) const {
    auto lock = memory.AcquireLock();
    return memory.IsRangeValid(lock, Address(page), 4);
  }

  rex::test::FakeTitleContext title;
  rex::test::TestSharedMemory memory;
};

struct Watch {
  static void Callback(void* context, void*, rex::u64, bool invalidated_by_gpu) {
    auto& watch = *static_cast<Watch*>(context);
    ++watch.calls;
    watch.by_gpu |= invalidated_by_gpu;
  }
  u32 calls = 0;
  bool by_gpu = false;
};

}  // namespace

REX_TEST_CASE("Packet stores reach fetches at the next fetch cache invalidate",
              "[gpu][packet_memory_write]") {
  Scene scene;
  REQUIRE(scene.memory.RequestRange(scene.Address(10), scene.Address(3)));
  Watch watch;
  {
    auto lock = scene.memory.AcquireLock();
    scene.memory.WatchMemoryRange(lock, scene.Address(11), 64, Watch::Callback, &watch, nullptr, 0);
  }
  const rex::u64 generation = scene.memory.GetInvalidationGeneration();
  scene.memory.RangeWrittenByCommandProcessor(scene.Address(11) + 128, 4);
  CHECK(scene.IsValid(11));
  CHECK(watch.calls == 0);
  CHECK(scene.memory.GetInvalidationGeneration() == generation);

  scene.memory.ApplyCommandProcessorWrites();
  CHECK(scene.IsValid(10));
  CHECK_FALSE(scene.IsValid(11));
  CHECK(scene.IsValid(12));
  CHECK(watch.calls == 1);
  CHECK_FALSE(watch.by_gpu);
  CHECK(scene.memory.GetInvalidationGeneration() != generation);

  // Applied once.
  REQUIRE(scene.memory.RequestRange(scene.Address(11), 4));
  scene.memory.ApplyCommandProcessorWrites();
  CHECK(scene.IsValid(11));
}

REX_TEST_CASE("Packet stores to pages not uploaded need no invalidation",
              "[gpu][packet_memory_write]") {
  Scene scene;
  scene.memory.RangeWrittenByCommandProcessor(scene.Address(20), 4);
  scene.memory.RangeWrittenByCommandProcessor(scene.Address(20), 0);
  scene.memory.RangeWrittenByCommandProcessor(rex::gpu::SharedMemory::kBufferSize, 4);
  REQUIRE(scene.memory.RequestRange(scene.Address(20), 4));
  scene.memory.ApplyCommandProcessorWrites();
  CHECK(scene.IsValid(20));
}

REX_TEST_CASE("Packet stores keep the pages that hold data of the GPU",
              "[gpu][packet_memory_write]") {
  Scene scene;
  REQUIRE(scene.memory.RequestRange(scene.Address(30), scene.Address(3)));
  scene.memory.RangeWrittenByGPU(scene.Address(31), 64);
  // One store over the three pages.
  scene.memory.RangeWrittenByCommandProcessor(scene.Address(30), scene.Address(3));
  scene.memory.ApplyCommandProcessorWrites();
  CHECK_FALSE(scene.IsValid(30));
  CHECK(scene.IsValid(31));
  CHECK_FALSE(scene.IsValid(32));
}

REX_TEST_CASE("Any number of packet stores is applied", "[gpu][packet_memory_write]") {
  Scene scene;
  constexpr u32 kPages = 300;
  REQUIRE(scene.memory.RequestRange(0, scene.Address(kPages)));
  for (u32 page = 0; page < kPages; page += 2) {
    scene.memory.RangeWrittenByCommandProcessor(scene.Address(page), 4);
    scene.memory.RangeWrittenByCommandProcessor(scene.Address(page) + 4, 4);
  }
  scene.memory.ApplyCommandProcessorWrites();
  u32 wrong = 0;
  for (u32 page = 0; page < kPages; ++page) {
    wrong += scene.IsValid(page) != ((page & 1) != 0);
  }
  CHECK(wrong == 0);
}
