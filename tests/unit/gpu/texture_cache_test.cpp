/**
 * @file        tests/unit/gpu/texture_cache_test.cpp
 * @brief       Texture cache requests through the device-free test double.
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
#include <memory>
#include <vector>

#include <rex/memory.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/texture.h>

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

constexpr rex::u32 kFirstAddress = 0x01000000;
constexpr rex::u32 kAddressStride = 0x10000;

rex::u32 TextureAddress(rex::u32 index) {
  return kFirstAddress + index * kAddressStride;
}

/** Sets fetch constants 0 to count - 1 to 64x64 textures kAddressStride apart. */
void SetTextureFetches(rex::xenos::RegisterFile& registers, rex::u32 count) {
  for (rex::u32 i = 0; i < count; ++i) {
    SetTextureFetch(registers, i, MakeTextureFetch2D(TextureAddress(i), 64, 64));
  }
}

rex::u32 TextureBytes(TestTextureCache& cache, const rex::xenos::RegisterFile& registers) {
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
  REQUIRE(key.is_valid);
  return key.GetGuestLayout().base.level_data_extent_bytes;
}

/** A CPU write of exactly the range, as from a write fault. */
/** The size shared memory invalidates a CPU write by: the host page, at least the 4 KiB guest one.
 */
rex::u32 HostPage() {
  return std::max<rex::u32>(4096, static_cast<rex::u32>(rex::memory::GetPageSize()));
}

void WriteFromCpu(TestSharedMemory& shared, rex::u32 address, rex::u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

/** Turns gpu.xenos.texture_compare_texels on while it lives. */
struct CompareTexels {
  CompareTexels() { REQUIRE(REX_SETTINGS().SetText("gpu.xenos.texture_compare_texels", "true")); }
  ~CompareTexels() {
    if (!REX_SETTINGS().Reset("gpu.xenos.texture_compare_texels")) {
      std::fprintf(stderr, "texture_compare_texels reset failed\n");
    }
  }
};

/** Allocates guest physical memory for texels, 64 KiB aligned, and returns its address. */
rex::u32 AllocateTexels(rex::u32 size) {
  auto& memory = rex::test::GetTestMemory();
  const rex::u32 block = memory.SystemHeapAlloc(size, 0x10000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  return memory.GetPhysicalAddress(block);
}

/** Changes a byte of guest memory as a CPU write. */
void ChangeFromCpu(TestSharedMemory& shared, rex::u32 address) {
  rex::u8* byte = rex::test::GetTestMemory().TranslatePhysical<rex::u8*>(address);
  *byte = static_cast<rex::u8>(*byte ^ 0xFF);
  WriteFromCpu(shared, address, 1);
}

/** Bytes of the blocks a 2D tiled texture level stores, by offset. */
std::vector<bool> TiledBlockBytes(rex::u32 extent_bytes, rex::u32 width_blocks,
                                  rex::u32 height_blocks, rex::u32 pitch_blocks,
                                  rex::u32 bytes_per_block_log2) {
  std::vector<bool> bytes(extent_bytes);
  bool in_extent = true;
  for (rex::u32 y = 0; y < height_blocks; ++y) {
    for (rex::u32 x = 0; x < width_blocks; ++x) {
      const rex::u32 offset = static_cast<rex::u32>(rex::xenos::GetTiledOffset2D(
          static_cast<rex::i32>(x), static_cast<rex::i32>(y), pitch_blocks, bytes_per_block_log2));
      const rex::u32 end = offset + (1u << bytes_per_block_log2);
      in_extent = in_extent && end <= extent_bytes;
      for (rex::u32 i = offset; i < std::min(end, extent_bytes); ++i) {
        bytes[i] = true;
      }
    }
  }
  CHECK(in_extent);
  return bytes;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A bound texture loads once and a second request loads nothing",
                     "[gpu]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);

  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.load_bytes == key.GetGuestLayout().base.level_data_extent_bytes);
  CHECK(cache.load_bytes != 0);
  REQUIRE(cache.binding_masks.size() == 1);
  CHECK((cache.binding_masks[0] & 1) != 0);
  CHECK(shared.uploads == 1);

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.binding_masks.size() == 1);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A write to one of 8 bound textures reloads only it",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const TestTextureCache::Texture* bound[8];
  for (rex::u32 i = 0; i < 8; ++i) {
    bound[i] = cache.BoundTexture(i);
    REQUIRE(bound[i] != nullptr);
  }

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.RequestTextures(0xFF);
  CHECK(cache.loads == 9);
  for (rex::u32 i = 0; i < 8; ++i) {
    CHECK(cache.BoundTexture(i) == bound[i]);
  }
}

REX_TEST_CASE_METHOD(Fixture,
                     "A write to a bound texture reloads it after its fetch constant is rewritten",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const TestTextureCache::Texture* bound[8];
  for (rex::u32 i = 0; i < 8; ++i) {
    bound[i] = cache.BoundTexture(i);
    REQUIRE(bound[i] != nullptr);
  }
  const rex::u64 binding_slots = cache.binding_slots;

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.TextureFetchConstantsWritten(0, 7);
  cache.RequestTextures(0xFF);
  CHECK(cache.loads == 9);
  CHECK(cache.binding_slots == binding_slots);
  for (rex::u32 i = 0; i < 8; ++i) {
    CHECK(cache.BoundTexture(i) == bound[i]);
  }
}

REX_TEST_CASE_METHOD(Fixture, "An outdated unused binding reloads at its next use",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 2);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b11);
  REQUIRE(cache.loads == 2);
  const TestTextureCache::Texture* texture_1 = cache.BoundTexture(1);

  WriteFromCpu(shared, TextureAddress(1), TextureBytes(cache, registers));
  cache.RequestTextures(0b01);
  CHECK(cache.loads == 2);
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 3);
  CHECK(cache.BoundTexture(1) == texture_1);
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 3);
}

REX_TEST_CASE_METHOD(
    Fixture,
    "A scaled resolve over a bound texture toggles it scaled and a CPU write toggles it back",
    "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  const rex::u32 texture_bytes = TextureBytes(cache, registers);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  const TestTextureCache::Texture* unscaled = cache.BoundTexture(0);
  REQUIRE(unscaled != nullptr);
  CHECK(unscaled->GetKey().scaled_resolve == 0);

  const size_t masks_before_toggle = cache.binding_masks.size();
  cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  const TestTextureCache::Texture* scaled = cache.BoundTexture(0);
  REQUIRE(scaled != nullptr);
  CHECK(scaled != unscaled);
  CHECK(scaled->GetKey().scaled_resolve == 1);
  CHECK(cache.loads == 2);
  REQUIRE(cache.binding_masks.size() > masks_before_toggle);
  CHECK((cache.binding_masks.back() & 1) != 0);

  const size_t masks_before_write = cache.binding_masks.size();
  WriteFromCpu(shared, TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  CHECK(cache.BoundTexture(0) == unscaled);
  CHECK(cache.loads == 3);
  REQUIRE(cache.binding_masks.size() > masks_before_write);
  CHECK((cache.binding_masks.back() & 1) != 0);
}

REX_TEST_CASE_METHOD(Fixture,
                     "An active binding key goes stale when a scaled resolve switches the texture",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  const rex::u32 texture_bytes = TextureBytes(cache, registers);

  TestTextureCache::ActiveTextureBindingKey unbound;
  cache.GetActiveTextureBindingKey(0, unbound);
  CHECK_FALSE(unbound.key.is_valid);
  CHECK(cache.IsActiveTextureBindingKeyUpToDate(0, unbound));

  cache.RequestTextures(1);
  CHECK_FALSE(cache.IsActiveTextureBindingKeyUpToDate(0, unbound));
  TestTextureCache::ActiveTextureBindingKey unscaled;
  cache.GetActiveTextureBindingKey(0, unscaled);
  REQUIRE(cache.BoundTexture(0));
  REQUIRE(unscaled.texture_uid == cache.BoundTexture(0)->GetUid());
  cache.RequestTextures(1);
  CHECK(cache.IsActiveTextureBindingKeyUpToDate(0, unscaled));

  // The guest key, swizzle and signs stay the same; only the texture changes.
  cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  TestTextureCache::ActiveTextureBindingKey scaled;
  cache.GetActiveTextureBindingKey(0, scaled);
  REQUIRE(scaled.texture_uid != unscaled.texture_uid);
  CHECK(scaled.key == unscaled.key);
  CHECK(scaled.host_swizzle == unscaled.host_swizzle);
  CHECK(scaled.swizzled_signs == unscaled.swizzled_signs);
  CHECK_FALSE(cache.IsActiveTextureBindingKeyUpToDate(0, unscaled));
  CHECK(cache.IsActiveTextureBindingKeyUpToDate(0, scaled));

  WriteFromCpu(shared, TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  REQUIRE(cache.BoundTexture(0)->GetUid() == unscaled.texture_uid);
  CHECK_FALSE(cache.IsActiveTextureBindingKeyUpToDate(0, scaled));
  CHECK(cache.IsActiveTextureBindingKeyUpToDate(0, unscaled));
}

REX_TEST_CASE_METHOD(Fixture,
                     "An active binding key goes stale when its texture is destroyed and recreated",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  TestTextureCache::ActiveTextureBindingKey before;
  cache.GetActiveTextureBindingKey(0, before);
  REQUIRE(before.texture_uid != 0);
  CHECK(before.texture_signed_uid == 0);

  // The recreated texture may reuse the destroyed one's address; the key must still go stale.
  cache.ClearCache();
  rex::u32 creates_before = cache.creates;
  cache.RequestTextures(1);
  REQUIRE(cache.creates == creates_before + 1);
  TestTextureCache::ActiveTextureBindingKey after;
  cache.GetActiveTextureBindingKey(0, after);
  CHECK(after.key == before.key);
  CHECK(after.texture_uid != before.texture_uid);
  CHECK_FALSE(cache.IsActiveTextureBindingKeyUpToDate(0, before));
  CHECK(cache.IsActiveTextureBindingKeyUpToDate(0, after));
}

REX_TEST_CASE_METHOD(Fixture,
                     "A scaled texture generates the mips no resolve wrote only when set to",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  constexpr rex::u32 kMipAddress = 0x02000000;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 256, 256);
  fetch.mip_address = kMipAddress >> 12;
  fetch.mip_max_level = 8;
  fetch.packed_mips = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  REQUIRE(key.mip_max_level == 8);
  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  REQUIRE(layout.packed_level == 4);

  // Only the base is a resolve output.
  cache.MarkRangeAsResolved(TextureAddress(0), layout.base.level_data_extent_bytes);
  cache.RequestTextures(1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  REQUIRE(texture->GetKey().scaled_resolve == 1);
  CHECK_FALSE(cache.IsRangeScaledResolved(kMipAddress, layout.mips_total_extent_bytes));
  // Off by default: every mip loads, as before.
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0);

  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_mips", "true"));
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0b1'1111'1110);
  // The title resolves into level 1 (DestLevel 1): it loads, level 2 on is generated.
  cache.MarkRangeAsResolved(kMipAddress + layout.mip_offsets_bytes[1],
                            layout.mips[1].level_data_extent_bytes);
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0b1'1111'1100);
  // Every stored mip resolved, the packed tail included: nothing is generated.
  cache.MarkRangeAsResolved(kMipAddress, layout.mips_total_extent_bytes);
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolution_scale_mips"));
  CHECK_FALSE(settings.resolution_scale_mips.Get());
}

REX_TEST_CASE_METHOD(Fixture,
                     "A resolved scaled mip below one no resolve wrote loads instead of generating",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  constexpr rex::u32 kMipAddress = 0x02000000;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 256, 256);
  fetch.mip_address = kMipAddress >> 12;
  fetch.mip_max_level = 8;
  fetch.packed_mips = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  REQUIRE(layout.packed_level == 4);
  // Each of mips 1 to 3 is stored in its own pages.
  REQUIRE(layout.mip_offsets_bytes[2] - layout.mip_offsets_bytes[1] >= 4096);
  REQUIRE(layout.mip_offsets_bytes[3] - layout.mip_offsets_bytes[2] >= 4096);

  // The base and DestLevel 1 to 3 are resolve outputs, then the CPU overwrites mip 1.
  cache.MarkRangeAsResolved(TextureAddress(0), layout.base.level_data_extent_bytes);
  for (rex::u32 level = 1; level <= 3; ++level) {
    cache.MarkRangeAsResolved(kMipAddress + layout.mip_offsets_bytes[level],
                              layout.mips[level].level_data_extent_bytes);
  }
  WriteFromCpu(shared, kMipAddress + layout.mip_offsets_bytes[1],
               layout.mips[1].level_data_extent_bytes);
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_mips", "true"));
  cache.RequestTextures(1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  REQUIRE(texture->GetKey().scaled_resolve == 1);
  // Mip 1 and the packed tail are generated; mips 2 and 3 still load the scaled resolves.
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0b1'1111'0010);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolution_scale_mips"));
}

REX_TEST_CASE_METHOD(Fixture,
                     "Mips generated in the unsigned view load again once the texture is fetched "
                     "signed",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  constexpr rex::u32 kMipAddress = 0x02000000;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 256, 256);
  fetch.mip_address = kMipAddress >> 12;
  fetch.mip_max_level = 8;
  fetch.packed_mips = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  cache.generates_scaled_mips = true;
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  cache.MarkRangeAsResolved(TextureAddress(0), key.GetGuestLayout().base.level_data_extent_bytes);
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_mips", "true"));

  rex::xenos::TextureFetch fetch_signed = fetch;
  fetch_signed.sign_x = rex::xenos::TextureSign::kSigned;

  SECTION("A shared signed view") {
    cache.shared_signed_view = true;
    cache.RequestTextures(1);
    const TestTextureCache::Texture* texture = cache.BoundTexture(0);
    REQUIRE(texture != nullptr);
    REQUIRE(texture->GetKey().scaled_resolve == 1);
    CHECK(cache.loads == 1);
    CHECK(cache.generated_mips == 0b1'1111'1110);
    CHECK(cache.mip_loads == 0);

    // The first signed fetch drops the generated mips, which load from memory.
    SetTextureFetch(registers, 0, fetch_signed);
    cache.TextureFetchConstantWritten(0);
    cache.RequestTextures(1);
    CHECK(cache.BoundTexture(0) == texture);
    CHECK(texture->IsSampledSigned());
    CHECK(cache.loads == 2);
    CHECK(cache.generated_mips == 0);
    CHECK(cache.mip_loads == 1);

    // Back to unsigned, the texture stays as it is, and later loads generate nothing.
    SetTextureFetch(registers, 0, fetch);
    cache.TextureFetchConstantWritten(0);
    cache.RequestTextures(1);
    SetTextureFetch(registers, 0, fetch_signed);
    cache.TextureFetchConstantWritten(0);
    cache.RequestTextures(1);
    CHECK(cache.loads == 2);
    WriteFromCpu(shared, TextureAddress(0), 16);
    cache.MarkRangeAsResolved(TextureAddress(0), key.GetGuestLayout().base.level_data_extent_bytes);
    cache.RequestTextures(1);
    CHECK(cache.loads == 3);
    CHECK(cache.generated_mips == 0);
  }
  SECTION("No shared signed view") {
    cache.RequestTextures(1);
    REQUIRE(cache.BoundTexture(0) != nullptr);
    CHECK(cache.loads == 1);
    CHECK(cache.generated_mips == 0b1'1111'1110);
    // A signed fetch reads the same format, so the generated mips stay.
    SetTextureFetch(registers, 0, fetch_signed);
    cache.TextureFetchConstantWritten(0);
    cache.RequestTextures(1);
    CHECK(cache.loads == 1);
    CHECK(cache.mip_loads == 0);
  }
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolution_scale_mips"));
}

REX_TEST_CASE_METHOD(Fixture, "An unscaled texture never generates mips",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 256, 256);
  fetch.mip_address = 0x02000000 >> 12;
  fetch.mip_max_level = 8;
  fetch.packed_mips = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_mips", "true"));
  cache.RequestTextures(1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  CHECK(texture->GetKey().scaled_resolve == 0);
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolution_scale_mips"));
}

REX_TEST_CASE_METHOD(Fixture, "A scaled texture without a base generates no mips",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  constexpr rex::u32 kMipAddress = 0x02000000;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0, 256, 256);
  fetch.mip_address = kMipAddress >> 12;
  fetch.mip_max_level = 8;
  fetch.packed_mips = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  REQUIRE(key.base_page == 0);
  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  // Level 1 resolved makes the texture scaled; levels 2 on have nothing to come from.
  cache.MarkRangeAsResolved(kMipAddress, layout.mips[1].level_data_extent_bytes);
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolution_scale_mips", "true"));
  cache.RequestTextures(1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  REQUIRE(texture->GetKey().scaled_resolve == 1);
  CHECK(cache.GetScaledResolveMipGenerationMask(*texture) == 0);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolution_scale_mips"));
}

REX_TEST_CASE_METHOD(Fixture,
                     "A CPU write into part of a mirrored scaled resolve unmarks all of it",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  const rex::u32 texture_bytes = TextureBytes(cache, registers);
  REQUIRE(texture_bytes > 4096);
  const rex::u32 rest = TextureAddress(0) + 4096;

  cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  cache.MarkScaledResolveMirrored(TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  REQUIRE(cache.BoundTexture(0)->GetKey().scaled_resolve == 1);

  WriteFromCpu(shared, TextureAddress(0), 4096);
  CHECK_FALSE(cache.IsRangeScaledResolved(rest, texture_bytes - 4096));
  cache.RequestTextures(1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetKey().scaled_resolve == 0);
}

REX_TEST_CASE_METHOD(Fixture, "A CPU write into part of a scaled resolve only unmarks its pages",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  const rex::u32 page = HostPage();
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeTextureFetch2D(TextureAddress(0), 128, 128));
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  const rex::u32 texture_bytes = TextureBytes(cache, registers);
  const rex::u32 rest = TextureAddress(0) + page;

  SECTION("Not mirrored") {
    cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  }
  SECTION("Mirrored, then resolved over without a mirror") {
    cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
    cache.MarkScaledResolveMirrored(TextureAddress(0), texture_bytes);
    cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  }
  WriteFromCpu(shared, TextureAddress(0), page);
  CHECK_FALSE(cache.IsRangeScaledResolved(TextureAddress(0), page));
  CHECK(cache.IsRangeScaledResolved(rest, texture_bytes - page));
}

REX_TEST_CASE_METHOD(
    Fixture, "A mirrored resolve over part of an earlier mirrored one keeps the whole extent",
    "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  const rex::u32 page = HostPage();
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared, 2, 2);
  const rex::u32 address = TextureAddress(0);

  // In the order of a resolve with a mirror: marked as resolved, then recorded as mirrored.
  cache.MarkRangeAsResolved(address, 4 * page);
  cache.MarkScaledResolveMirrored(address, 4 * page);
  // A smaller one at the same address, like the next level of a downsampling chain.
  cache.MarkRangeAsResolved(address, page);
  SECTION("Mirrored") {
    cache.MarkScaledResolveMirrored(address, page);
    // An unrelated resolve elsewhere stays marked.
    cache.MarkRangeAsResolved(address + 8 * page, page);

    WriteFromCpu(shared, address + 3 * page, 16);
    CHECK_FALSE(cache.IsRangeScaledResolved(address, 4 * page));
    CHECK(cache.IsRangeScaledResolved(address + 8 * page, page));
    // The record is gone: a new partial write does not reach further.
    cache.MarkRangeAsResolved(address, 4 * page);
    WriteFromCpu(shared, address, 16);
    CHECK(cache.IsRangeScaledResolved(address + page, 3 * page));
  }
  SECTION("Not mirrored") {
    // Shared memory lacks the smaller one, so a write into the rest only unmarks its page.
    WriteFromCpu(shared, address + 3 * page, 16);
    CHECK(cache.IsRangeScaledResolved(address, 3 * page));
    CHECK_FALSE(cache.IsRangeScaledResolved(address + 3 * page, page));
    // The dropped record is not restored by a later mirrored resolve elsewhere.
    cache.MarkRangeAsResolved(address + 8 * page, page);
    cache.MarkScaledResolveMirrored(address + 8 * page, page);
    WriteFromCpu(shared, address + 8 * page, 16);
    CHECK(cache.IsRangeScaledResolved(address, 3 * page));
  }
}

REX_TEST_CASE_METHOD(Fixture, "Mirrored resolves next to each other stay separate",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  const rex::u32 page = HostPage();
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared, 2, 2);
  const rex::u32 address = TextureAddress(0);

  cache.MarkRangeAsResolved(address, 2 * page);
  cache.MarkScaledResolveMirrored(address, 2 * page);
  cache.MarkRangeAsResolved(address + 2 * page, 2 * page);
  cache.MarkScaledResolveMirrored(address + 2 * page, 2 * page);
  WriteFromCpu(shared, address + 3 * page, 16);
  CHECK_FALSE(cache.IsRangeScaledResolved(address + 2 * page, 2 * page));
  CHECK(cache.IsRangeScaledResolved(address, page));
  CHECK(cache.IsRangeScaledResolved(address + page, page));
}

REX_TEST_CASE("Scaled mip generation and resolve mirroring are off unless set",
              "[gpu][texture_cache][resolution_scale][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.resolution_scale_mips.Get());
  CHECK(settings.resolution_scale_mips.GetDefaultText() == "false");
  CHECK_FALSE(settings.readback_resolve_mirror.Get());
  CHECK(settings.readback_resolve_mirror.GetDefaultText() == "false");
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.readback_resolve_mirror", "true"));
  CHECK(settings.readback_resolve_mirror.Get());
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.readback_resolve_mirror"));
  CHECK_FALSE(settings.readback_resolve_mirror.Get());
}

REX_TEST_CASE_METHOD(Fixture, "Two bindings of one texture load it once", "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  SetTextureFetch(registers, 1, MakeTextureFetch2D(TextureAddress(0), 64, 64));
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b11);
  CHECK(cache.loads == 1);
  CHECK(cache.creates == 1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(1) == cache.BoundTexture(0));

  WriteFromCpu(shared, TextureAddress(0), TextureBytes(cache, registers));
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 2);
  CHECK(cache.creates == 1);
  CHECK(cache.BoundTexture(1) == cache.BoundTexture(0));
}

REX_TEST_CASE_METHOD(Fixture,
                     "A texture that failed to be created is retried at the next outdated texture",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 2);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b01);
  REQUIRE(cache.loads == 1);
  cache.fail_creation = true;
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 2);
  CHECK(cache.BoundTexture(1) == nullptr);
  cache.fail_creation = false;

  // Failed creation is retried only once some texture becomes outdated.
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 2);
  CHECK(cache.BoundTexture(1) == nullptr);

  WriteFromCpu(shared, TextureAddress(0), TextureBytes(cache, registers));
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 3);
  CHECK(cache.BoundTexture(1) != nullptr);
  CHECK(cache.loads == 3);
}

REX_TEST_CASE_METHOD(Fixture, "A write to one of 8 bound textures updates no host texture bindings",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const rex::u64 binding_slots = cache.binding_slots;

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.RequestTextures(0xFF);
  CHECK(cache.binding_slots == binding_slots);
  CHECK(cache.loads == 9);
}

REX_TEST_CASE_METHOD(Fixture, "A texture outside the cache reloads through its own watch",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
  REQUIRE(key.is_valid);
  // Like the 3D as 2D wrapper: a copy of the bound texture's data the cache does not own.
  std::unique_ptr<TestTextureCache::Texture> wrapper = cache.CreateUntrackedTexture(key);
  REQUIRE(cache.LoadTextureData(*wrapper));
  CHECK(cache.loads == 2);

  // Up to date: reloading on the cached path loads nothing.
  REQUIRE(cache.LoadTextureData(*wrapper));
  CHECK(cache.loads == 2);

  // A write outdates the bound texture and the wrapper separately.
  WriteFromCpu(shared, TextureAddress(0), TextureBytes(cache, registers));
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
  REQUIRE(cache.LoadTextureData(*wrapper));
  CHECK(cache.loads == 4);
  REQUIRE(cache.LoadTextureData(*wrapper));
  CHECK(cache.loads == 4);
}

REX_TEST_CASE_METHOD(Fixture, "The host extent of a texture is scaled only for a scaled resolve",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared, 3, 2);

  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(MakeTextureFetch2D(kFirstAddress, 64, 32), key, nullptr);
  REQUIRE(key.is_valid);
  auto unscaled = cache.GetHostExtent(key);
  CHECK(unscaled.width == 64);
  CHECK(unscaled.height == 32);
  CHECK(unscaled.depth_or_array_size == 1);

  key.scaled_resolve = 1;
  auto scaled = cache.GetHostExtent(key);
  CHECK(scaled.width == 192);
  CHECK(scaled.height == 64);
  CHECK(scaled.depth_or_array_size == 1);
}

REX_TEST_CASE_METHOD(Fixture, "An 8-bit alias format shares the texture of the format it aliases",
                     "[gpu][texture_cache][texture_format]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  auto rgba = MakeTextureFetch2D(TextureAddress(0), 64, 64);
  auto rgba_alias = rgba;
  rgba_alias.format = rex::xenos::TextureFormat::k_8_8_8_8_A;
  auto r8 = MakeTextureFetch2D(TextureAddress(1), 64, 64);
  r8.format = rex::xenos::TextureFormat::k_8;
  r8.endianness = rex::xenos::Endian::kNone;
  r8.swizzle = rex::xenos::REXGPU_SWIZZLE_RRRR;
  auto r8_a = r8;
  r8_a.format = rex::xenos::TextureFormat::k_8_A;
  auto r8_b = r8;
  r8_b.format = rex::xenos::TextureFormat::k_8_B;
  SetTextureFetch(registers, 0, rgba);
  SetTextureFetch(registers, 1, rgba_alias);
  SetTextureFetch(registers, 2, r8);
  SetTextureFetch(registers, 3, r8_a);
  SetTextureFetch(registers, 4, r8_b);
  TestTextureCache cache(registers, settings, shared);

  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(r8_b, key, nullptr);
  REQUIRE(key.is_valid);
  CHECK(key.format == rex::xenos::TextureFormat::k_8);

  cache.RequestTextures(0b11111);
  CHECK(cache.creates == 2);
  CHECK(cache.loads == 2);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  REQUIRE(cache.BoundTexture(2) != nullptr);
  CHECK(cache.BoundTexture(1) == cache.BoundTexture(0));
  CHECK(cache.BoundTexture(3) == cache.BoundTexture(2));
  CHECK(cache.BoundTexture(4) == cache.BoundTexture(2));
}

REX_TEST_CASE_METHOD(Fixture,
                     "Integer fetches take the width of each component from the guest format",
                     "[gpu]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  // k_6_5_5 stores 5, 5 and 6 bits in R, G and B.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = rex::xenos::TextureFormat::k_6_5_5;
  fetch.num_format = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  // A host format holding the guest components in reverse order.
  cache.host_format_swizzle = REXGPU_SWIZZLE(B, G, R, A);

  cache.RequestTextures(1);
  // W reads R. Point sampled, the filters of MakeTextureFetch2D being point.
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (5u | (5u << 6) | (6u << 12) | (5u << 18) | (1u << 26)));
}

REX_TEST_CASE_METHOD(Fixture, "Integer fetches of one-component formats convert every component",
                     "[gpu]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = rex::xenos::TextureFormat::k_16;
  fetch.num_format = 1;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.host_format_swizzle = rex::xenos::REXGPU_SWIZZLE_RRRR;

  cache.RequestTextures(1);
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (16u | (16u << 6) | (16u << 12) | (16u << 18) | (1u << 26)));
}

REX_TEST_CASE_METHOD(Fixture, "Texel comparison is off unless set and every write then loads",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CHECK_FALSE(settings.texture_compare_texels.Get());
  CHECK(settings.texture_compare_texels.GetDefaultText() == "false");
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  SetTextureFetch(registers, 0, MakeTextureFetch2D(address, 64, 64));
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  for (rex::u32 i = 2; i <= 4; ++i) {
    WriteFromCpu(shared, address, 16);
    cache.RequestTextures(1);
    CHECK(cache.loads == i);
  }
}

REX_TEST_CASE_METHOD(Fixture, "A write that leaves the texels as loaded keeps the texture",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  FakeTitleContext title(rex::test::GetTestMemory());
  // A non-recursive lock, as the kernel's.
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  SetTextureFetch(registers, 0, MakeTextureFetch2D(address, 64, 64));
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  // The second load is the first to hash the texels.
  WriteFromCpu(shared, address, 16);
  cache.RequestTextures(1);
  REQUIRE(cache.loads == 2);

  WriteFromCpu(shared, address, 16);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetOutdatedMask() == 0);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);

  ChangeFromCpu(shared, address + 5);
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
  // The hash is of the texels loaded last.
  WriteFromCpu(shared, address, 16);
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
  ChangeFromCpu(shared, address + 5);
  cache.RequestTextures(1);
  CHECK(cache.loads == 4);
}

REX_TEST_CASE_METHOD(Fixture, "A write to row padding keeps the base and the mips apart",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x20000);
  const rex::u32 mip_address = address + 0x10000;
  // Linear rows of 64 texels with 32 in use, and 64 texel aligned mip rows.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(address, 32, 32);
  fetch.tiled = 0;
  fetch.pitch = 64 >> 5;
  fetch.mip_address = mip_address >> 12;
  fetch.mip_max_level = 5;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  REQUIRE(key.mip_max_level == 5);
  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  REQUIRE(layout.base.x_extent_blocks * 4 < layout.base.row_pitch_bytes);
  REQUIRE(layout.mips[2].x_extent_blocks * 4 < layout.mips[2].row_pitch_bytes);
  const rex::u32 base_padding = address + 3 * layout.base.row_pitch_bytes + 32 * 4 + 1;
  const rex::u32 mip_texel =
      mip_address + layout.mip_offsets_bytes[2] + layout.mips[2].row_pitch_bytes + 2;
  const rex::u32 mip_padding = mip_texel + layout.mips[2].x_extent_blocks * 4;

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  WriteFromCpu(shared, address, 16);
  WriteFromCpu(shared, mip_address, 16);
  cache.RequestTextures(1);
  REQUIRE(cache.loads == 2);

  ChangeFromCpu(shared, base_padding);
  ChangeFromCpu(shared, mip_padding);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);

  rex::u64 load_bytes = cache.load_bytes;
  ChangeFromCpu(shared, address + 4);
  ChangeFromCpu(shared, mip_padding);
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
  CHECK(cache.load_bytes - load_bytes == layout.base.level_data_extent_bytes);

  load_bytes = cache.load_bytes;
  ChangeFromCpu(shared, base_padding);
  ChangeFromCpu(shared, mip_texel);
  cache.RequestTextures(1);
  CHECK(cache.loads == 4);
  CHECK(cache.load_bytes - load_bytes == layout.mips_total_extent_bytes);
}

REX_TEST_CASE_METHOD(Fixture, "A tiled texture compares only the bytes of its blocks",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  // 40x40 blocks: one whole 32x32 tile and partial ones.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(address, 40, 40);
  fetch.pitch = 64 >> 5;
  rex::u32 bytes_per_block_log2 = 2;
  SECTION("32 bits per block") {}
  SECTION("8 bits per block") {
    fetch.format = rex::xenos::TextureFormat::k_8;
    fetch.endianness = rex::xenos::Endian::kNone;
    fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RRRR;
    bytes_per_block_log2 = 0;
  }
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  const rex::u32 extent = layout.base.level_data_extent_bytes;
  REQUIRE(extent <= 0x10000);
  const std::vector<bool> block_bytes = TiledBlockBytes(
      extent, 40, 40, layout.base.row_pitch_bytes >> bytes_per_block_log2, bytes_per_block_log2);
  const auto padding = std::find(block_bytes.begin(), block_bytes.end(), false);
  REQUIRE(padding != block_bytes.end());
  const rex::u32 padding_offset = static_cast<rex::u32>(padding - block_bytes.begin());
  const rex::u32 pitch_blocks = layout.base.row_pitch_bytes >> bytes_per_block_log2;
  // A block of the whole tile and one of the partial tile in the corner.
  const rex::u32 tile_offset =
      static_cast<rex::u32>(rex::xenos::GetTiledOffset2D(5, 3, pitch_blocks, bytes_per_block_log2));
  const rex::u32 corner_offset = static_cast<rex::u32>(
      rex::xenos::GetTiledOffset2D(39, 39, pitch_blocks, bytes_per_block_log2));

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  WriteFromCpu(shared, address, 16);
  cache.RequestTextures(1);
  REQUIRE(cache.loads == 2);

  ChangeFromCpu(shared, address + padding_offset);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  ChangeFromCpu(shared, address + corner_offset);
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
  ChangeFromCpu(shared, address + tile_offset);
  cache.RequestTextures(1);
  CHECK(cache.loads == 4);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture compares the texels of every row",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  constexpr rex::u32 kRowBytes = rex::xenos::kTexture2DCubeMaxWidthHeight * 4;
  const rex::u32 address = AllocateTexels(3 * kRowBytes);
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.endianness = rex::xenos::Endian::k8in32;
  fetch.base_address = address >> 12;
  fetch.size_1d.width = 20000 - 1;
  fetch.dimension = rex::xenos::DataDimension::k1D;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  REQUIRE(cache.BoundTexture(0)->GetKey().GetHeight() == 3);
  WriteFromCpu(shared, address, 16);
  cache.RequestTextures(1);
  REQUIRE(cache.loads == 2);
  WriteFromCpu(shared, address + 2 * kRowBytes, 16);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  ChangeFromCpu(shared, address + 2 * kRowBytes + 100);
  cache.RequestTextures(1);
  CHECK(cache.loads == 3);
}

REX_TEST_CASE_METHOD(Fixture, "A texture over memory the GPU wrote always loads",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  const rex::u32 page = HostPage();
  FakeTitleContext title(rex::test::GetTestMemory());
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  SetTextureFetch(registers, 0, MakeTextureFetch2D(address, 128, 128));
  TestTextureCache cache(registers, settings, shared);
  const rex::u32 texture_bytes = TextureBytes(cache, registers);
  REQUIRE(texture_bytes >= 2 * page);
  const rex::u32 last_page = address + texture_bytes - page;

  SECTION("Written since the last load") {
    cache.RequestTextures(1);
    WriteFromCpu(shared, address, 16);
    cache.RequestTextures(1);
    REQUIRE(cache.loads == 2);
    shared.RangeWrittenByGPU(address, page);
    // The CPU write leaves no page holding GPU data.
    WriteFromCpu(shared, address, page);
    cache.RequestTextures(1);
    CHECK(cache.loads == 3);
  }
  SECTION("Still holding GPU data from before the last load") {
    shared.RangeWrittenByGPU(address, page);
    cache.RequestTextures(1);
    REQUIRE(cache.loads == 1);
    WriteFromCpu(shared, last_page, 16);
    cache.RequestTextures(1);
    REQUIRE(cache.loads == 2);
    WriteFromCpu(shared, last_page, 16);
    cache.RequestTextures(1);
    CHECK(cache.loads == 3);
    // The pages now hold guest data, but the texture was loaded with the GPU data.
    WriteFromCpu(shared, address, page);
    cache.RequestTextures(1);
    CHECK(cache.loads == 4);
  }
}

REX_TEST_CASE_METHOD(Fixture, "A texture over a scaled resolve always loads",
                     "[gpu][texture_cache][texture_compare_texels][resolution_scale]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  const rex::u32 page = HostPage();
  FakeTitleContext title(rex::test::GetTestMemory());
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  SetTextureFetch(registers, 0, MakeTextureFetch2D(address, 128, 128));
  TestTextureCache cache(registers, settings, shared, 2, 2);
  const rex::u32 texture_bytes = TextureBytes(cache, registers);
  REQUIRE(texture_bytes >= 2 * page);
  const rex::u32 last_page = address + texture_bytes - page;
  bool scaled = false;
  SECTION("Unscaled") {}
  SECTION("Scaled") {
    cache.scaled_resolve_supported = true;
    scaled = true;
  }

  cache.MarkRangeAsResolved(address, page);
  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  REQUIRE(cache.BoundTexture(0)->GetKey().scaled_resolve == (scaled ? 1u : 0u));
  // No page holds GPU data any more, while the first one stays a scaled resolve.
  shared.InvalidateAllPages();
  REQUIRE(cache.IsRangeScaledResolved(address, page));
  for (rex::u32 i = 2; i <= 3; ++i) {
    WriteFromCpu(shared, last_page, 16);
    cache.RequestTextures(1);
    CHECK(cache.loads == i);
  }
  CHECK(cache.BoundTexture(0)->GetKey().scaled_resolve == (scaled ? 1u : 0u));
}

REX_TEST_CASE_METHOD(Fixture, "Texel comparison is off with zero copy shared memory",
                     "[gpu][texture_cache][texture_compare_texels]") {
  XenosOwner settings;
  CompareTexels compare_texels;
  struct ZeroCopy {
    ZeroCopy() { REQUIRE(REX_SETTINGS().SetText("gpu.xenos.zero_copy_shared_memory", "true")); }
    ~ZeroCopy() {
      if (!REX_SETTINGS().Reset("gpu.xenos.zero_copy_shared_memory")) {
        std::fprintf(stderr, "zero_copy_shared_memory reset failed\n");
      }
    }
  } zero_copy;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::u32 address = AllocateTexels(0x10000);
  SetTextureFetch(registers, 0, MakeTextureFetch2D(address, 64, 64));
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  for (rex::u32 i = 2; i <= 4; ++i) {
    WriteFromCpu(shared, address, 16);
    cache.RequestTextures(1);
    CHECK(cache.loads == i);
  }
}

REX_TEST_CASE_METHOD(Fixture, "Bindings tell point sampled fetch constants apart",
                     "[gpu][texture]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  // The point filters of MakeTextureFetch2D, and a linear one.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = rex::xenos::TextureFormat::k_6_5_5;
  fetch.num_format = 1;
  SetTextureFetch(registers, 0, fetch);
  fetch.base_address = 0x00200000 >> 12;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  SetTextureFetch(registers, 1, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.RequestTextures(0b11);
  constexpr rex::u32 kFields = 5u | (5u << 6) | (6u << 12) | (5u << 18);
  CHECK(cache.GetActiveTextureConversionBits(0) == (kFields | (1u << 26)));
  CHECK(cache.GetActiveTextureConversionBits(1) == kFields);
}

REX_TEST_CASE_METHOD(Fixture, "Gamma components load as linear before they are filtered",
                     "[gpu][texture]") {
  using rex::xenos::TextureFilter;
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
  CHECK_FALSE(settings.texture_gamma_before_filter.Get());
  CHECK_FALSE(settings.texture_exact_blocks.Get());
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.sign_x = TextureSign::kGamma;
  fetch.sign_y = TextureSign::kGamma;
  fetch.sign_z = TextureSign::kUnsignedBiased;
  // W, Z, Y, X.
  fetch.swizzle = 3 | (2 << 3) | (1 << 6) | (0 << 9);
  constexpr rex::u8 kSigns = (2 << 2) | (3 << 4) | (3 << 6);

  TestTextureCache::TextureKey key;
  rex::u8 signs;
  const auto check = [&](TextureFormat format, TextureFilter filter, bool is_converted) {
    CAPTURE(static_cast<int>(format), static_cast<int>(filter));
    fetch.format = format;
    fetch.mag_filter = filter;
    cache.GetTextureKeyFromFetchConstant(fetch, key, &signs);
    CHECK(key.linear_components == (is_converted ? 0b0011 : 0));
    CHECK(signs == (is_converted ? rex::u8(2 << 2) : kSigns));
  };
  check(TextureFormat::k_8_8_8_8, TextureFilter::kLinear, true);
  check(TextureFormat::k_4_4_4_4, TextureFilter::kLinear, true);
  // Front buffers have no signs.
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  CHECK(key.linear_components == 0);
  // Blocks stay compressed, and the shader converts them, without the settings.
  check(TextureFormat::k_DXT1, TextureFilter::kLinear, false);
  cache.SetBlockGammaBeforeFilter(true);
  check(TextureFormat::k_DXT1, TextureFilter::kLinear, true);
  // Point sampled, the shader converts the same values.
  check(TextureFormat::k_DXT1, TextureFilter::kPoint, false);
  cache.SetExactBlocks(true);
  check(TextureFormat::k_DXT1, TextureFilter::kPoint, true);
}

REX_TEST_CASE_METHOD(Fixture, "A stored component read with several signs is not loaded as linear",
                     "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  fetch.sign_x = TextureSign::kGamma;
  fetch.sign_w = TextureSign::kGamma;
  TestTextureCache::TextureKey key;
  rex::u8 signs;
  const auto check = [&](TextureFormat format, rex::u32 swizzle, rex::u32 linear_components,
                         rex::u8 expected_signs) {
    CAPTURE(static_cast<int>(format), swizzle);
    fetch.format = format;
    fetch.swizzle = swizzle;
    cache.GetTextureKeyFromFetchConstant(fetch, key, &signs);
    CHECK(key.linear_components == linear_components);
    CHECK(signs == expected_signs);
  };
  constexpr rex::u32 kXYZW = 0 | (1 << 3) | (2 << 6) | (3 << 9);
  constexpr rex::u32 kXXXX = 0;
  constexpr rex::u32 kWWWW = 3 | (3 << 3) | (3 << 6) | (3 << 9);
  constexpr rex::u8 kGammaXW = 3 | (3 << 6);
  check(TextureFormat::k_8, kXYZW, 0, kGammaXW);
  check(TextureFormat::k_8, kXXXX, 0b0001, 0);
  check(TextureFormat::k_8, kWWWW, 0b0001, 0);
  check(TextureFormat::k_8_8, kXYZW, 0, kGammaXW);
  check(TextureFormat::k_8_8, kWWWW, 0b0011, 0);
  check(TextureFormat::k_5_6_5, kXYZW, 0b0001, 0);
  check(TextureFormat::k_8_8_8_8, kXYZW, 0b1001, 0);
  // Signed components are loaded apart.
  fetch.sign_y = TextureSign::kSigned;
  fetch.sign_z = TextureSign::kSigned;
  check(TextureFormat::k_8, kXYZW, 0b0001, (1 << 2) | (1 << 4));
}

REX_TEST_CASE_METHOD(Fixture, "The formats filtered with 16 bits differ only in gamma components",
                     "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = TextureFormat::k_2_10_10_10_AS_16_16_16_16;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  TestTextureCache::TextureKey key;
  rex::u8 signs;
  cache.GetTextureKeyFromFetchConstant(fetch, key, &signs);
  CHECK(key.format == TextureFormat::k_2_10_10_10);
  fetch.sign_x = rex::xenos::TextureSign::kGamma;
  cache.GetTextureKeyFromFetchConstant(fetch, key, &signs);
  CHECK(key.format == TextureFormat::k_2_10_10_10_AS_16_16_16_16);
  CHECK(key.linear_components == 0b0001);
}

REX_TEST_CASE_METHOD(Fixture, "Signed components next to linear ones have their own texture",
                     "[gpu][texture]") {
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.sign_x = TextureSign::kGamma;
  fetch.sign_w = TextureSign::kSigned;
  fetch.min_filter = rex::xenos::TextureFilter::kLinear;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  REQUIRE(cache.BoundSignedTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetKey().linear_components == 0b0001);
  CHECK(cache.BoundSignedTexture(0)->GetKey().linear_components == 0);
  // The signed version of the format is not separate in this cache.
  CHECK(cache.BoundSignedTexture(0)->GetKey().signed_separate == 0);

  // Without the signed component, only the linear texture stays bound.
  fetch.sign_w = TextureSign::kUnsigned;
  SetTextureFetch(registers, 0, fetch);
  cache.TextureFetchConstantWritten(0);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  CHECK(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundSignedTexture(0) == nullptr);
}
