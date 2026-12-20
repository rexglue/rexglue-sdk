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

REX_TEST_CASE_METHOD(Fixture, "A texture fetch constant of every type gives the same texture",
                     "[gpu]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);

  const rex::xenos::TextureFetch texture = MakeTextureFetch2D(kFirstAddress, 64, 32);
  TestTextureCache::TextureKey expected;
  cache.GetTextureKeyFromFetchConstant(texture, expected, nullptr);
  REQUIRE(expected.is_valid);
  for (const auto type :
       {rex::xenos::FetchConstantType::kInvalidTexture,
        rex::xenos::FetchConstantType::kInvalidVertex, rex::xenos::FetchConstantType::kVertex}) {
    INFO("type " << static_cast<rex::u32>(type));
    rex::xenos::TextureFetch fetch = texture;
    fetch.type = type;
    TestTextureCache::TextureKey key;
    cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
    CHECK(key == expected);
  }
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

REX_TEST_CASE_METHOD(Fixture, "Bindings tell point sampled fetch constants apart", "[gpu]") {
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

REX_TEST_CASE_METHOD(Fixture, "Gamma components load as linear before they are filtered", "[gpu]") {
  using rex::xenos::TextureFilter;
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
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
  // Blocks are decompressed and converted when loading, filtered or point sampled.
  check(TextureFormat::k_DXT1, TextureFilter::kLinear, true);
  check(TextureFormat::k_DXT1, TextureFilter::kPoint, true);
}

REX_TEST_CASE_METHOD(Fixture, "A stored component read with several signs is not loaded as linear",
                     "[gpu]") {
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
                     "[gpu]") {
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
                     "[gpu]") {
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

REX_TEST_CASE_METHOD(Fixture, "Texture fetch validation rejects corrupt and out-of-bounds keys",
                     "[gpu]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);

  auto validate = [&cache](const rex::xenos::TextureFetch& fetch) {
    TestTextureCache::TextureKey key;
    cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
    return key.is_valid != 0;
  };

  auto make_valid_2d = []() {
    rex::xenos::TextureFetch fetch = {};
    fetch.type = rex::xenos::FetchConstantType::kTexture;
    fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
    fetch.format = rex::xenos::TextureFormat::k_DXT1;
    fetch.tiled = 1;
    fetch.pitch = 128 >> 5;
    fetch.base_address = 0x01000;
    fetch.size_2d.width = 127;
    fetch.size_2d.height = 127;
    return fetch;
  };

  // Valid 1D, 2D, 3D, Cube, and 1-bit textures pass.
  CHECK(validate(make_valid_2d()));

  auto valid_1d = make_valid_2d();
  valid_1d.dimension = rex::xenos::DataDimension::k1D;
  valid_1d.tiled = 0;
  valid_1d.size_1d.width = 63;
  CHECK(validate(valid_1d));

  auto valid_1bit = make_valid_2d();
  valid_1bit.format = rex::xenos::TextureFormat::k_1;
  CHECK(validate(valid_1bit));

  auto valid_cube = make_valid_2d();
  valid_cube.dimension = rex::xenos::DataDimension::kCube;
  valid_cube.size_2d.stack_depth = 5;
  CHECK(validate(valid_cube));

  auto valid_3d = make_valid_2d();
  valid_3d.dimension = rex::xenos::DataDimension::k3D;
  valid_3d.size_3d.width = 15;
  valid_3d.size_3d.height = 15;
  valid_3d.size_3d.depth = 15;
  CHECK(validate(valid_3d));

  // Unbound / zero-address fetch constants are ignored cleanly without asserting.
  rex::xenos::TextureFetch zero_cube = {};
  zero_cube.dimension = rex::xenos::DataDimension::kCube;
  CHECK_FALSE(validate(zero_cube));

  // Invalid dimension flag combinations must be rejected without tripping assertions.
  auto bad_cube_depth = valid_cube;
  bad_cube_depth.size_2d.stack_depth = 3;
  CHECK_FALSE(validate(bad_cube_depth));

  auto bad_cube_stacked = valid_cube;
  bad_cube_stacked.stacked = 1;
  CHECK_FALSE(validate(bad_cube_stacked));

  auto bad_3d_stacked = valid_3d;
  bad_3d_stacked.stacked = 1;
  CHECK_FALSE(validate(bad_3d_stacked));

  auto bad_1d_stacked = valid_1d;
  bad_1d_stacked.stacked = 1;
  CHECK_FALSE(validate(bad_1d_stacked));

  auto bad_1d_tiled = valid_1d;
  bad_1d_tiled.tiled = 1;
  CHECK_FALSE(validate(bad_1d_tiled));

  auto bad_1d_packed = valid_1d;
  bad_1d_packed.packed_mips = 1;
  CHECK_FALSE(validate(bad_1d_packed));

  auto bad_1d_wide = valid_1d;
  bad_1d_wide.size_1d.width = rex::xenos::kTexture2DCubeMaxWidthHeight;
  CHECK_FALSE(validate(bad_1d_wide));

  // Direct subresource queries (used by backend GetSamplerParameters) must not assert either.
  for (const auto& invalid : {bad_cube_depth, bad_cube_stacked, bad_3d_stacked, bad_1d_stacked,
                              bad_1d_tiled, bad_1d_packed}) {
    rex::u32 mip_min_level = 0, mip_max_level = 0;
    rex::xenos::GetSubresourcesFromFetchConstant(invalid, nullptr, nullptr, nullptr, nullptr,
                                                 nullptr, &mip_min_level, &mip_max_level);
    CHECK(mip_min_level <= mip_max_level);
  }

  // Huge 2D stacked texture whose guest footprint overflows 512 MB and 32-bit stride.
  auto huge_stacked = make_valid_2d();
  huge_stacked.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  huge_stacked.stacked = 1;
  huge_stacked.size_2d.width = 8191;
  huge_stacked.size_2d.height = 8191;
  huge_stacked.size_2d.stack_depth = 63;
  huge_stacked.pitch = 511;
  CHECK_FALSE(validate(huge_stacked));

  // Narrow stacked 2D texture with huge pitch whose padded stride overflows 32-bit even though
  // the unpadded texel footprint is only 256 MB.
  auto huge_pitch_stacked = huge_stacked;
  huge_pitch_stacked.size_2d.width = 31;
  CHECK_FALSE(validate(huge_pitch_stacked));

  // Narrow 3D texture with huge pitch whose padded 3D stride overflows 32-bit.
  auto huge_pitch_3d = valid_3d;
  huge_pitch_3d.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  huge_pitch_3d.size_3d.width = 15;
  huge_pitch_3d.size_3d.height = 2047;
  huge_pitch_3d.size_3d.depth = 1023;
  huge_pitch_3d.pitch = 511;
  CHECK_FALSE(validate(huge_pitch_3d));

  // Mip-only packed-level-0 3D texture whose packed tail uses base strides and overflows 32-bit.
  auto huge_packed_3d_mips = valid_3d;
  huge_packed_3d_mips.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  huge_packed_3d_mips.base_address = 0;
  huge_packed_3d_mips.mip_address = 0x01000;
  huge_packed_3d_mips.mip_min_level = 1;
  huge_packed_3d_mips.mip_max_level = 10;
  huge_packed_3d_mips.packed_mips = 1;
  huge_packed_3d_mips.size_3d.width = 15;
  huge_packed_3d_mips.size_3d.height = 15;
  huge_packed_3d_mips.size_3d.depth = 1023;
  huge_packed_3d_mips.pitch = 511;
  CHECK_FALSE(validate(huge_packed_3d_mips));

  // Base level extending past the 512 MB physical RAM ceiling.
  auto base_oob = make_valid_2d();
  base_oob.format = rex::xenos::TextureFormat::k_8_8_8_8;
  base_oob.base_address = 0x1FFFF;  // last 4 KB page of 512 MB
  base_oob.size_2d.width = 1023;
  base_oob.size_2d.height = 1023;
  base_oob.pitch = 1024 >> 5;
  CHECK_FALSE(validate(base_oob));

  // Mip chain extending past the 512 MB physical RAM ceiling.
  auto mip_oob = make_valid_2d();
  mip_oob.format = rex::xenos::TextureFormat::k_8_8_8_8;
  mip_oob.base_address = 0x01000;
  mip_oob.mip_address = 0x1FFFF;  // last 4 KB page of 512 MB
  mip_oob.mip_max_level = 10;
  mip_oob.size_2d.width = 1023;
  mip_oob.size_2d.height = 1023;
  mip_oob.pitch = 1024 >> 5;
  CHECK_FALSE(validate(mip_oob));
}
