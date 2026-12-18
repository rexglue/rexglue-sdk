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

#include <memory>
#include <vector>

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
                     "[gpu]") {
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
                     "[gpu]") {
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
                     "[gpu]") {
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
                     "[gpu]") {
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
                     "[gpu]") {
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

REX_TEST_CASE_METHOD(Fixture, "Integer fetch scales take each lane's width from the guest format",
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
  // Bits 0:3 of each 5-bit lane are the width minus 1. W reads B, the last stored component.
  CHECK(cache.GetActiveIntegerScaleBits(0) == (4u | (4u << 5) | (5u << 10) | (5u << 15)));
}

REX_TEST_CASE_METHOD(Fixture, "Integer fetch scales of one-component formats cover every lane",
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
  CHECK(cache.GetActiveIntegerScaleBits(0) == (15u | (15u << 5) | (15u << 10) | (15u << 15)));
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

REX_TEST_CASE_METHOD(Fixture, "Bindings pack the fixed-point conversion with fixed guest values",
                     "[gpu][texture]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  // Point sampled, the filters of MakeTextureFetch2D being point.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = rex::xenos::TextureFormat::k_5_6_5;
  SetTextureFetch(registers, 0, fetch);
  {
    TestTextureCache cache(registers, settings, shared);
    cache.RequestTextures(1);
    CHECK(cache.GetActiveIntegerScaleBits(0) == 0);
  }
  TestTextureCache cache(registers, settings, shared);
  cache.SetFixedGuestValues(true);
  cache.RequestTextures(1);
  // 5, 6 and 5 bits, W reading B, normalized and point sampled.
  CHECK(cache.GetActiveIntegerScaleBits(0) ==
        (4u | (5u << 6) | (4u << 12) | (4u << 18) | (1u << 24) | (1u << 26)));
}

REX_TEST_CASE_METHOD(Fixture, "Point snap marks the point sampled fetch constants of bindings",
                     "[gpu][texture]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  // An integer 6_5_5 texture with the point filters of MakeTextureFetch2D, and a linear one.
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.format = rex::xenos::TextureFormat::k_6_5_5;
  fetch.num_format = 1;
  SetTextureFetch(registers, 0, fetch);
  fetch.base_address = 0x00200000 >> 12;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  SetTextureFetch(registers, 1, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.SetPointSnap(true);
  cache.RequestTextures(0b11);
  constexpr rex::u32 kScale = 4u | (4u << 5) | (5u << 10) | (5u << 15);
  CHECK(cache.GetActiveIntegerScaleBits(0) == (kScale | (1u << 26)));
  CHECK(cache.GetActiveIntegerScaleBits(1) == kScale);
}
