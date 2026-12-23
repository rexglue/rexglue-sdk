/**
 * @file        tests/unit/gpu/d3d12/d3d12_gpu_timestamps_test.cpp
 * @brief       Timestamps of nested zones on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/d3d12_warp_draw.h"
#include "rex_test.h"

#include <algorithm>
#include <array>

#include <rex/types.h>

#include "gpu/xenos/host/d3d12/d3d12_gpu_timestamps.h"

using rex::u32;
using rex::u64;
using rex::gpu::d3d12::D3D12GPUTimestamps;
using rex::test::WARPDevice;

REX_TEST_CASE("Nested zones have ascending timestamps on the clock of the queue", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  constexpr u32 kQueryCount = 16;
  D3D12GPUTimestamps timestamps;
  REQUIRE(timestamps.Initialize(kQueryCount, device.GetDevice(), device.GetQueue()));
  CHECK(timestamps.GetNsPerTick() > 0.0);
  const u64 before = timestamps.ReadClock().value_or(0);
  REQUIRE(before != 0);
  // The second range does not start at the first query of the heap.
  for (const u32 first : {0u, 10u}) {
    INFO("first query " << first);
    std::array<u64, 4> ticks = {};
    device.RunCommands([&](ID3D12GraphicsCommandList* list) {
      for (u32 i = 0; i < ticks.size(); ++i) {
        timestamps.Write(list, first + i);
      }
      timestamps.Resolve(list, first, static_cast<u32>(ticks.size()));
    });
    REQUIRE(timestamps.Read(first, ticks));
    CHECK(std::ranges::is_sorted(ticks));
    CHECK(ticks.front() >= before);
    CHECK(ticks.back() <= timestamps.ReadClock().value_or(0));
  }
}