/**
 * @file        tests/unit/gpu/texture_wide_1d_test.cpp
 * @brief       1D textures wider than 8192 texels, loaded into rows of 8192 texels.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/texture.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::test::FakeTitleContext;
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

constexpr u32 kAddress = 0x01000000;
constexpr u32 kRowTexels = rex::xenos::kTexture2DCubeMaxWidthHeight;
/** Bytes of a row of 8_8_8_8 texels. */
constexpr u32 kRowBytes = kRowTexels * 4;

/** A linear 1D 8_8_8_8 texture with one level. */
rex::xenos::TextureFetch MakeTextureFetch1D(u32 address, u32 width) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.endianness = rex::xenos::Endian::k8in32;
  fetch.base_address = address >> 12;
  fetch.size_1d.width = width - 1;
  fetch.dimension = rex::xenos::DataDimension::k1D;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  return fetch;
}

TestTextureCache::TextureKey KeyOf(const TestTextureCache& cache,
                                   const rex::xenos::TextureFetch& fetch) {
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  return key;
}

void WriteFromCpu(TestSharedMemory& shared, u32 address, u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture is ignored unless the backend fetches its rows",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);

  CHECK(!KeyOf(cache, MakeTextureFetch1D(kAddress, kRowTexels + 1)).is_valid);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, kRowTexels)).is_valid);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture is keyed as rows of 8192 texels",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey key = KeyOf(cache, MakeTextureFetch1D(kAddress, 20000));
  REQUIRE(key.is_valid);
  CHECK(key.dimension == rex::xenos::DataDimension::k1D);
  CHECK(key.base_page == kAddress >> 12);
  CHECK(key.GetWidth() == kRowTexels);
  CHECK(key.GetHeight() == 3);
  CHECK(key.GetDepthOrArraySize() == 1);
  CHECK(key.pitch == kRowTexels >> 5);
  CHECK(key.mip_max_level == 0);
  CHECK(key.mip_page == 0);
  CHECK(!key.tiled);

  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  CHECK(layout.base.row_pitch_bytes == kRowBytes);
  CHECK(layout.base.x_extent_blocks == kRowTexels);
  CHECK(layout.base.y_extent_blocks == 3);
  CHECK(layout.base.level_data_extent_bytes == 3 * kRowBytes);
  CHECK(layout.mips_total_extent_bytes == 0);

  const rex::gpu::TextureHostExtent host_extent = cache.GetHostExtent(key);
  CHECK(host_extent.width == kRowTexels);
  CHECK(host_extent.height == 3);
  CHECK(host_extent.depth_or_array_size == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture has a row for every started 8192 texels",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey narrow = KeyOf(cache, MakeTextureFetch1D(kAddress, 8192));
  REQUIRE(narrow.is_valid);
  CHECK(narrow.GetWidth() == kRowTexels);
  CHECK(narrow.GetHeight() == 1);
  CHECK(narrow.GetGuestLayout().base.level_data_extent_bytes == kRowBytes);

  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 8193)).GetHeight() == 2);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 16384)).GetHeight() == 2);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 16385)).GetHeight() == 3);
  // 786432 texels need 96 rows.
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 786432)).GetHeight() == 96);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture loads at most kTexture1DWideMaxRows rows",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey key =
      KeyOf(cache, MakeTextureFetch1D(kAddress, rex::xenos::kTexture1DMaxWidth));
  REQUIRE(key.is_valid);
  CHECK(key.GetWidth() == kRowTexels);
  CHECK(key.GetHeight() == rex::xenos::kTexture1DWideMaxRows);
  CHECK(key.GetGuestLayout().base.level_data_extent_bytes ==
        rex::xenos::kTexture1DWideMaxRows * kRowBytes);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture drops its mips", "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  rex::xenos::TextureFetch fetch = MakeTextureFetch1D(kAddress, 20000);
  fetch.mip_address = (kAddress + 0x100000) >> 12;
  fetch.mip_max_level = 4;
  const TestTextureCache::TextureKey key = KeyOf(cache, fetch);
  REQUIRE(key.is_valid);
  CHECK(key.mip_max_level == 0);
  CHECK(key.mip_page == 0);
  CHECK(key.GetHeight() == 3);

  // The mip page alone gives no base level to load into the rows.
  fetch.base_address = 0;
  CHECK(!KeyOf(cache, fetch).is_valid);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture of blocks taller than a texel is ignored",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  rex::xenos::TextureFetch fetch = MakeTextureFetch1D(kAddress, 20000);
  fetch.format = rex::xenos::TextureFormat::k_DXT1;
  CHECK(!KeyOf(cache, fetch).is_valid);
  // 2x1 blocks still fit rows of 8192 texels.
  fetch.format = rex::xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP;
  CHECK(KeyOf(cache, fetch).GetHeight() == 3);
}

REX_TEST_CASE_METHOD(Fixture, "A bound wide 1D texture loads all its rows once",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  shared.record = true;
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeTextureFetch1D(kAddress, 20000));
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.load_bytes == rex::u64{3} * kRowBytes);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  CHECK(texture->GetKey().GetHeight() == 3);
  CHECK(texture->GetGuestBaseSize() == 3 * kRowBytes);
  REQUIRE(shared.uploads == 1);
  REQUIRE(!shared.recorded.empty());
  const u32 page_size_log2 = shared.PageSizeLog2();
  CHECK(shared.recorded.front().first == kAddress >> page_size_log2);
  CHECK(shared.pages << page_size_log2 >= rex::u64{3} * kRowBytes);

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A CPU write to the last row of a wide 1D texture reloads it",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeTextureFetch1D(kAddress, 20000));
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);

  // The last texel, in the third row.
  WriteFromCpu(shared, kAddress + 4 * (20000 - 1), 4);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  CHECK(cache.BoundTexture(0) == texture);
}
