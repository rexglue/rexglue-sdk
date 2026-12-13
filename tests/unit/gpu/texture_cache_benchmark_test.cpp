/**
 * @file        tests/unit/gpu/texture_cache_benchmark_test.cpp
 * @brief       Texture request benchmarks after bound textures are written, with the work counted.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <string>
#include <string_view>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::test::FakeTitleContext;
using rex::test::MakeTextureFetch2D;
using rex::test::SetTextureFetch;
using rex::test::TestSharedMemory;
using rex::test::TestTextureCache;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** Counts of the work the texture cache did, read before and after a row. */
struct Work {
  rex::u64 loads = 0;
  rex::u64 binding_slots = 0;
  rex::u64 locks = 0;
};

Work CountWork(const TestTextureCache& cache, const FakeTitleContext& title) {
  return {cache.loads, cache.binding_slots, title.GetWriteWatchLockCount()};
}

/** The calls of one row and the work done during them. */
struct Row {
  rex::u64 calls = 0;
  Work work;
};

double PerCall(rex::u64 count, rex::u64 calls) {
  return calls ? static_cast<double>(count) / static_cast<double>(calls) : 0.0;
}

/** Times body as one benchmark row and counts its calls and work. */
template <typename Body>
Row TimeRow(std::string_view name, const TestTextureCache& cache, const FakeTitleContext& title,
            Body body) {
  Row row;
  const Work before = CountWork(cache, title);
  BENCHMARK(std::string(name)) {
    body();
    return ++row.calls;
  };
  const Work after = CountWork(cache, title);
  row.work = {after.loads - before.loads, after.binding_slots - before.binding_slots,
              after.locks - before.locks};
  WARN(name << ": " << row.calls << " calls, " << PerCall(row.work.loads, row.calls) << " loads, "
            << PerCall(row.work.binding_slots, row.calls) << " binding slots, "
            << PerCall(row.work.locks, row.calls) << " write-watch locks per call");
  return row;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Texture requests of 16 bound textures after one or all are written",
                     "[gpu][texture_cache][benchmark]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();

  constexpr rex::u32 kTextureCount = 16;
  constexpr rex::u32 kUsedMask = (rex::u32{1} << kTextureCount) - 1;
  constexpr rex::u32 kFirstAddress = 0x01000000;
  constexpr rex::u32 kAddressStride = 0x10000;
  constexpr rex::u32 kWrittenSlot = 7;

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };

  const auto run_scale = [&](rex::u32 scale) {
    FakeTitleContext title(memory);
    title.SetLockingWriteWatches(true);
    TestSharedMemory shared(title);
    rex::xenos::RegisterFile registers;
    for (rex::u32 i = 0; i < kTextureCount; ++i) {
      SetTextureFetch(registers, i, MakeTextureFetch2D(kFirstAddress + i * kAddressStride, 64, 64));
    }
    TestTextureCache cache(registers, settings, shared, scale, scale);
    cache.scaled_resolve_supported = scale > 1;
    cache.record_binding_masks = false;

    TestTextureCache::TextureKey key;
    cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
    REQUIRE(key.is_valid);
    const rex::u32 texture_bytes = key.GetGuestLayout().base.level_data_extent_bytes;
    REQUIRE(texture_bytes != 0);

    cache.RequestTextures(kUsedMask);
    REQUIRE(cache.loads == kTextureCount);

    const std::string prefix = "scale " + std::to_string(scale) + ": ";
    const Row in_sync = TimeRow(prefix + "RequestTextures, 16 bound textures in sync", cache, title,
                                [&] { cache.RequestTextures(kUsedMask); });
    const Row one_written = TimeRow(
        prefix + "one of 16 bound textures written, then RequestTextures", cache, title, [&] {
          shared.RangeWrittenByGPU(kFirstAddress + kWrittenSlot * kAddressStride, texture_bytes);
          cache.RequestTextures(kUsedMask);
        });
    const Row all_written =
        TimeRow(prefix + "all 16 bound textures written, then RequestTextures", cache, title, [&] {
          for (rex::u32 i = 0; i < kTextureCount; ++i) {
            shared.RangeWrittenByGPU(kFirstAddress + i * kAddressStride, texture_bytes);
          }
          cache.RequestTextures(kUsedMask);
        });

    CHECK(in_sync.work.loads == 0);
    CHECK(one_written.work.loads == one_written.calls);
    CHECK(all_written.work.loads == kTextureCount * all_written.calls);
  };
  run_scale(1);
  run_scale(2);
}
