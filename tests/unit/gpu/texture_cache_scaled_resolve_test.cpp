/**
 * @file        tests/unit/gpu/texture_cache_scaled_resolve_test.cpp
 * @brief       Scaled resolve pages and the textures over them loaded at 1x.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <vector>

#include <rex/memory.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::test::FakeTitleContext;
using rex::test::TestSharedMemory;
using rex::test::TestTextureCache;
using Run = TestTextureCache::ScaledResolveRun;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kAddress = 0x01000000;
constexpr u32 kPage = 4096;

/** The size shared memory invalidates a CPU write by: the host page, at least the guest one. */
u32 HostPage() {
  return std::max<u32>(kPage, static_cast<u32>(rex::memory::GetPageSize()));
}

void WriteFromCpu(TestSharedMemory& shared, u32 address, u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Scaled resolve runs split where the resolved pixel size changes",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared, 2, 2);
  std::vector<Run> runs;

  // 32bpp pages 0-2, 64bpp pages 3-4, page 5 never resolved, 64bpp page 6.
  cache.MarkRangeAsResolved(kAddress, 3 * kPage, 2);
  cache.MarkRangeAsResolved(kAddress + 3 * kPage, 2 * kPage, 3);
  cache.MarkRangeAsResolved(kAddress + 6 * kPage, kPage, 3);
  // A range starting and ending within pages takes them whole.
  cache.GetScaledResolveRuns(kAddress + 100, 7 * kPage, runs);
  CHECK(runs == std::vector<Run>{{kAddress, 3 * kPage, 2},
                                 {kAddress + 3 * kPage, 2 * kPage, 3},
                                 {kAddress + 6 * kPage, kPage, 3}});
  cache.GetScaledResolveRuns(kAddress + 4 * kPage, 3 * kPage, runs);
  CHECK(runs ==
        std::vector<Run>{{kAddress + 4 * kPage, kPage, 3}, {kAddress + 6 * kPage, kPage, 3}});

  // A newer 8bpp resolve over page 1 splits the 32bpp run.
  cache.MarkRangeAsResolved(kAddress + kPage, kPage, 0);
  cache.GetScaledResolveRuns(kAddress, 3 * kPage, runs);
  CHECK(runs == std::vector<Run>{{kAddress, kPage, 2},
                                 {kAddress + kPage, kPage, 0},
                                 {kAddress + 2 * kPage, kPage, 2}});

  cache.GetScaledResolveRuns(kAddress + 5 * kPage, kPage, runs);
  CHECK(runs.empty());
}

REX_TEST_CASE_METHOD(Fixture, "Scaled resolve runs leave out the pages a CPU write unmarked",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  const u32 host_page = HostPage();
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared, 2, 2);
  std::vector<Run> runs;

  cache.MarkRangeAsResolved(kAddress, 4 * host_page, 1);
  WriteFromCpu(shared, kAddress + host_page, host_page);
  cache.GetScaledResolveRuns(kAddress, 4 * host_page, runs);
  CHECK(runs ==
        std::vector<Run>{{kAddress, host_page, 1}, {kAddress + 2 * host_page, 2 * host_page, 1}});
}

REX_TEST_CASE_METHOD(Fixture, "Unscaled resolves leave no scaled resolve runs",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  std::vector<Run> runs{{kAddress, kPage, 2}};

  cache.MarkRangeAsResolved(kAddress, kPage, 2);
  cache.GetScaledResolveRuns(kAddress, kPage, runs);
  CHECK(runs.empty());
}
