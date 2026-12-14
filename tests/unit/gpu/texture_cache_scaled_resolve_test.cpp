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
#include <cstdio>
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

/** Turns gpu.xenos.resolution_scale_unfit_textures_at_1x on while it lives. */
struct UnfitAt1x {
  UnfitAt1x() {
    REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_unfit_textures_at_1x", "true"));
  }
  ~UnfitAt1x() {
    if (!REX_SETTINGS().Reset("gpu.xenos.resolution_scale_unfit_textures_at_1x")) {
      std::fprintf(stderr, "resolution_scale_unfit_textures_at_1x reset failed\n");
    }
  }
};

/** A cache at 2x2 that can load textures scaled and at 1x, with one texture fetch. */
struct ScaledCache {
  FakeTitleContext title{rex::test::GetTestMemory()};
  TestSharedMemory shared{title};
  rex::xenos::RegisterFile registers;
  TestTextureCache cache;

  ScaledCache(const rex::gpu::XenosSettings& settings, const rex::xenos::TextureFetch& fetch)
      : cache(registers, settings, shared, 2, 2) {
    rex::test::SetTextureFetch(registers, 0, fetch);
    cache.scaled_resolve_supported = true;
    cache.scaled_resolves_at_1x = true;
  }

  TestTextureCache::TextureKey Key() const {
    TestTextureCache::TextureKey key;
    cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
    REQUIRE(key.is_valid);
    return key;
  }
  u32 BaseBytes() const { return Key().GetGuestLayout().base.level_data_extent_bytes; }
  TestTextureCache::ScaledResolveSkip Skip() {
    TestTextureCache::TextureKey key = Key();
    return cache.GetScaledResolveSkip(key, key.GetGuestLayout());
  }

  /** Whether the texture bound by a request is a scaled resolve. */
  bool IsBoundScaled() {
    cache.RequestTextures(1);
    const TestTextureCache::Texture* texture = cache.BoundTexture(0);
    REQUIRE(texture != nullptr);
    return texture->GetKey().scaled_resolve != 0;
  }
};

rex::xenos::TextureFetch MakeFetch(rex::xenos::TextureFormat format, u32 width, u32 height) {
  rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(kAddress, width, height);
  fetch.format = format;
  return fetch;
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

REX_TEST_CASE("Loading unfit textures over scaled resolves at 1x is off unless set",
              "[gpu][texture_cache][resolution_scale][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.resolution_scale_unfit_textures_at_1x.Get());
  CHECK(settings.resolution_scale_unfit_textures_at_1x.GetDefaultText() == "false");
}

REX_TEST_CASE_METHOD(Fixture, "A packed-block texture over a scaled resolve loads at 1x when set",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  // DXT1 blocks are 8 bytes, like the pixels of a 64bpp resolve.
  ScaledCache scaled(settings, MakeFetch(rex::xenos::TextureFormat::k_DXT1, 128, 128));
  scaled.cache.MarkRangeAsResolved(kAddress, scaled.BaseBytes(), 3);

  SECTION("Off") {
    CHECK(scaled.IsBoundScaled());
  }
  SECTION("On") {
    UnfitAt1x unfit_at_1x;
    CHECK_FALSE(scaled.IsBoundScaled());
    CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kPackedBlock);
  }
  SECTION("On, on a backend that cannot load at 1x") {
    UnfitAt1x unfit_at_1x;
    scaled.cache.scaled_resolves_at_1x = false;
    CHECK(scaled.IsBoundScaled());
  }
}

REX_TEST_CASE_METHOD(Fixture, "A texture the scaled layout fits loads scaled when set",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  UnfitAt1x unfit_at_1x;
  ScaledCache scaled(settings, MakeFetch(rex::xenos::TextureFormat::k_8_8_8_8, 64, 64));
  scaled.cache.MarkRangeAsResolved(kAddress, scaled.BaseBytes(), 2);
  CHECK(scaled.IsBoundScaled());
  CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kNone);
}

REX_TEST_CASE_METHOD(Fixture, "A texture over a resolve of another pixel size loads at 1x when set",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  // 4-byte elements over 8-byte resolved pixels.
  ScaledCache scaled(settings, MakeFetch(rex::xenos::TextureFormat::k_8_8_8_8, 64, 64));
  scaled.cache.MarkRangeAsResolved(kAddress, scaled.BaseBytes(), 3);

  SECTION("Off") {
    CHECK(scaled.IsBoundScaled());
  }
  SECTION("On") {
    UnfitAt1x unfit_at_1x;
    CHECK_FALSE(scaled.IsBoundScaled());
    CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kPixelSize);
  }
}

REX_TEST_CASE_METHOD(Fixture, "The newest resolve under a texture decides whether it loads scaled",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  UnfitAt1x unfit_at_1x;
  ScaledCache scaled(settings, MakeFetch(rex::xenos::TextureFormat::k_8_8_8_8, 128, 128));
  const u32 bytes = scaled.BaseBytes();
  REQUIRE(bytes == 16 * kPage);

  // A narrower 32bpp resolve over an older 64bpp one leaves 64bpp pages past its end.
  scaled.cache.MarkRangeAsResolved(kAddress, bytes, 3);
  scaled.cache.MarkRangeAsResolved(kAddress, bytes / 2, 2);
  CHECK(scaled.IsBoundScaled());
  CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kNone);

  // A newer 64bpp one over its last page.
  scaled.cache.MarkRangeAsResolved(kAddress + bytes - kPage, kPage, 3);
  CHECK_FALSE(scaled.IsBoundScaled());
  CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kPixelSize);
}

REX_TEST_CASE_METHOD(Fixture, "A 3D texture over a scaled resolve loads at 1x when set",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  rex::xenos::TextureFetch fetch = MakeFetch(rex::xenos::TextureFormat::k_8_8_8_8, 32, 32);
  fetch.dimension = rex::xenos::DataDimension::k3D;
  fetch.size_3d.width = 32 - 1;
  fetch.size_3d.height = 32 - 1;
  fetch.size_3d.depth = 4 - 1;
  ScaledCache scaled(settings, fetch);
  REQUIRE(scaled.Key().dimension == rex::xenos::DataDimension::k3D);
  scaled.cache.MarkRangeAsResolved(kAddress, scaled.BaseBytes(), 2);

  SECTION("Off") {
    CHECK(scaled.IsBoundScaled());
  }
  SECTION("On") {
    UnfitAt1x unfit_at_1x;
    CHECK_FALSE(scaled.IsBoundScaled());
    CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::k3D);
  }
}

REX_TEST_CASE_METHOD(
    Fixture, "A stacked texture with two slices from one scaled resolve loads at 1x when set",
    "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  rex::xenos::TextureFetch fetch = MakeFetch(rex::xenos::TextureFormat::k_8_8_8_8, 64, 64);
  fetch.stacked = 1;
  fetch.size_2d.stack_depth = 4 - 1;
  ScaledCache scaled(settings, fetch);
  REQUIRE(scaled.Key().GetDepthOrArraySize() == 4);
  const u32 slice_bytes = scaled.Key().GetGuestLayout().base.array_layer_stride_bytes;
  REQUIRE(slice_bytes == 64 * 64 * 4);

  SECTION("Off") {
    scaled.cache.MarkRangeAsResolved(kAddress, 2 * slice_bytes, 2);
    CHECK(scaled.IsBoundScaled());
  }
  SECTION("On, one resolve over the first two slices") {
    UnfitAt1x unfit_at_1x;
    scaled.cache.MarkRangeAsResolved(kAddress, 2 * slice_bytes, 2);
    CHECK_FALSE(scaled.IsBoundScaled());
    CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kStackedTable);
  }
  SECTION("On, a resolve into each slice") {
    UnfitAt1x unfit_at_1x;
    for (u32 slice = 0; slice < 4; ++slice) {
      scaled.cache.MarkRangeAsResolved(kAddress + slice * slice_bytes, slice_bytes, 2);
    }
    CHECK(scaled.IsBoundScaled());
    CHECK(scaled.Skip() == TestTextureCache::ScaledResolveSkip::kNone);
  }
}
