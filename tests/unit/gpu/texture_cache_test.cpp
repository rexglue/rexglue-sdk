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

#include <array>
#include <cfloat>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rex/logging/logger.h>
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

/** Keeps the lines about textures that a draw binds to instructions of another dimension. */
struct DimensionSink final : rex::log::ILogSink {
  void Write(const rex::log::Message& message) override {
    if (message.text.find("the dimension of the fetch constant") != std::string_view::npos) {
      lines.emplace_back(message.text);
    }
  }
  void Flush() override {}
  std::vector<std::string> lines;
};

/** The sampler filters of a shader instruction. */
struct TestSamplerBinding {
  rex::u32 fetch_constant = 0;
  rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter min_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::TextureFilter mip_filter = rex::xenos::TextureFilter::kUseFetchConst;
  rex::xenos::AnisoFilter aniso_filter = rex::xenos::AnisoFilter::kUseFetchConst;
};

/** A 64x64 texture with 7 levels and linear filters in the fetch constant. */
rex::xenos::TextureFetch MakeMipmappedLinearFetch() {
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 64, 64);
  fetch.mip_address = TextureAddress(1) >> 12;
  fetch.mip_max_level = 6;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  fetch.min_filter = rex::xenos::TextureFilter::kLinear;
  fetch.mip_filter = rex::xenos::TextureFilter::kPoint;
  return fetch;
}

/** Keeps the lines of the unsupported format report. */
struct UnsupportedFormatSink final : rex::log::ILogSink {
  void Write(const rex::log::Message& message) override {
    if (message.text.find("Unsupported texture formats") != std::string_view::npos ||
        message.text.find("* ") != std::string_view::npos) {
      lines.emplace_back(message.text);
    }
  }
  void Flush() override {}
  std::vector<std::string> lines;
};

}  // namespace

static_assert(TestTextureCache::AreDimensionsCompatible(rex::xenos::FetchOpDimension::k1D,
                                                        rex::xenos::DataDimension::k3D));
static_assert(!TestTextureCache::AreDimensionsCompatible(rex::xenos::FetchOpDimension::kCube,
                                                         rex::xenos::DataDimension::k2DOrStacked));

REX_TEST_CASE_METHOD(Fixture, "The formats without host support are logged at the end of a frame",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  const auto format = static_cast<rex::u32>(rex::xenos::TextureFormat::k_DXT1);
  UnsupportedFormatSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);

  cache.unsupported_format_features_used_[format] = TestTextureCache::kUnsupportedSnormBit;
  cache.BeginFrame();
  cache.EndFrame();
  CHECK(sink.lines.empty());

  cache.unsupported_format_features_used_[format] =
      TestTextureCache::kUnsupportedResourceBit | TestTextureCache::kUnsupportedSnormBit;
  cache.EndFrame();
  cache.EndFrame();
  REQUIRE(sink.lines.size() == 2);
  CHECK(sink.lines[1].find("resource signed") != std::string::npos);
  sink_guard.Reset();
}

REX_TEST_CASE_METHOD(Fixture,
                     "A texture bound to an instruction of another dimension is logged once",
                     "[gpu]") {
  using rex::xenos::DataDimension;
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 4);
  // 2D, stacked, 3D and 2D.
  rex::xenos::TextureFetch stacked = MakeTextureFetch2D(TextureAddress(1), 64, 64);
  stacked.stacked = 1;
  stacked.size_2d.stack_depth = 1;
  SetTextureFetch(registers, 1, stacked);
  rex::xenos::TextureFetch volume = MakeTextureFetch2D(TextureAddress(2), 64, 64);
  volume.dimension = DataDimension::k3D;
  volume.size_3d.width = 31;
  volume.size_3d.height = 31;
  volume.size_3d.depth = 1;
  SetTextureFetch(registers, 2, volume);
  TestTextureCache cache(registers, settings, shared);
  DimensionSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  // The masks of the 1D, 2D, 3D or stacked and cube instructions.
  using Masks = std::array<rex::u32, 4>;
  const auto draw = [&](rex::u32 used, const Masks& masks) {
    cache.RequestTextures(used);
    cache.LogDimensionMismatches(used, masks);
    REX_LOGGER().Flush();
    return sink.lines.size();
  };

  CHECK(draw(0b1111, Masks{0, 0b1001, 0b0110, 0}) == 0);
  // A constant that no texture fetch of the draw binds.
  CHECK(draw(0b1110, Masks{0, 0b1000, 0b0110, 0b0001}) == 0);

  // Two 2D textures fetched as cube maps give one line.
  CHECK(draw(0b1111, Masks{0, 0, 0b0110, 0b1001}) == 1);
  CHECK(sink.lines[0].find("a 2D texture (fetch constant 0) to a cube fetch") != std::string::npos);
  CHECK(draw(0b1111, Masks{0, 0, 0b0110, 0b1001}) == 1);
  // The same dimensions again after the fetch constants are written.
  cache.TextureFetchConstantsWritten(0, 3);
  CHECK(draw(0b1111, Masks{0, 0, 0b0110, 0b1001}) == 1);

  // The stacked and the 3D texture to 2D instructions.
  CHECK(draw(0b1111, Masks{0, 0b1111, 0, 0}) == 2);
  CHECK(sink.lines[1].find("a 3D or stacked texture (fetch constant 1) to a 2D fetch") !=
        std::string::npos);

  // One constant with instructions of two dimensions, then a new texture in the constant.
  CHECK(draw(0b1111, Masks{0b1000, 0b1001, 0b0110, 0}) == 3);
  SetTextureFetch(registers, 0, stacked);
  cache.TextureFetchConstantWritten(0);
  CHECK(draw(0b0001, Masks{0b0001, 0, 0, 0}) == 4);
  sink_guard.Reset();
}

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

REX_TEST_CASE_METHOD(Fixture,
                     "Fetch constants with impossible dimension fields or a footprint past 512 MB "
                     "give no texture",
                     "[gpu]") {
  using rex::xenos::DataDimension;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  const auto is_valid = [&](const rex::xenos::TextureFetch& fetch) {
    TestTextureCache::TextureKey key;
    cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
    return key.is_valid != 0;
  };

  const rex::xenos::TextureFetch texture_2d = MakeTextureFetch2D(kFirstAddress, 128, 128);
  REQUIRE(is_valid(texture_2d));
  rex::xenos::TextureFetch cube = texture_2d;
  cube.dimension = DataDimension::kCube;
  cube.size_2d.stack_depth = 5;
  CHECK(is_valid(cube));
  rex::xenos::TextureFetch volume = texture_2d;
  volume.dimension = DataDimension::k3D;
  volume.size_3d.width = 15;
  volume.size_3d.height = 15;
  volume.size_3d.depth = 15;
  CHECK(is_valid(volume));

  rex::xenos::TextureFetch fetch = cube;
  fetch.size_2d.stack_depth = 3;
  CHECK_FALSE(is_valid(fetch));
  fetch = cube;
  fetch.stacked = 1;
  CHECK_FALSE(is_valid(fetch));
  fetch = volume;
  fetch.stacked = 1;
  CHECK_FALSE(is_valid(fetch));
  fetch = texture_2d;
  fetch.dimension = DataDimension::k1D;
  fetch.tiled = 0;
  fetch.stacked = 1;
  fetch.size_1d.width = 63;
  CHECK_FALSE(is_valid(fetch));

  // 8192 x 8192 x 64 texels of 16 bytes.
  fetch = texture_2d;
  fetch.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  fetch.stacked = 1;
  fetch.size_2d.width = 8191;
  fetch.size_2d.height = 8191;
  fetch.size_2d.stack_depth = 63;
  fetch.pitch = 511;
  CHECK_FALSE(is_valid(fetch));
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

REX_TEST_CASE_METHOD(Fixture, "Integer fetches flag the gamma components that are loaded as linear",
                     "[gpu]") {
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.num_format = 1;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  fetch.sign_x = TextureSign::kGamma;
  fetch.sign_y = TextureSign::kGamma;
  fetch.format = TextureFormat::k_2_10_10_10;
  SetTextureFetch(registers, 0, fetch);
  // W reads the first channel of the 3 channel format with the sign of X.
  fetch.format = TextureFormat::k_10_11_11;
  fetch.base_address = 0x00200000 >> 12;
  fetch.sign_w = TextureSign::kUnsigned;
  fetch.sign_z = TextureSign::kGamma;
  SetTextureFetch(registers, 1, fetch);
  TestTextureCache cache(registers, settings, shared);
  cache.RequestTextures(0b11);
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (10u | (10u << 6) | (10u << 12) | (2u << 18) | (1u << 25) | (0b0011u << 28)));
  CHECK(cache.GetActiveTextureConversionBits(1) ==
        (11u | (11u << 6) | (10u << 12) | (11u << 18) | (1u << 25) | (0b1111u << 28)));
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
  // Z and W of the 2 channel format take the signs of X and Y.
  check(TextureFormat::k_DXN, kXYZW, 0b0001, (1 << 2) | (1 << 6));
  check(TextureFormat::k_DXN, kWWWW, 0b0001, 0b01010101);
  check(TextureFormat::k_16_16_FLOAT, kXYZW, 0b0001, 0);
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

REX_TEST_CASE_METHOD(Fixture, "Point sampled integer fetches read signed components as unsigned",
                     "[gpu]") {
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.num_format = 1;
  fetch.sign_x = TextureSign::kSigned;
  fetch.sign_y = TextureSign::kSigned;
  fetch.sign_z = TextureSign::kSigned;
  fetch.sign_w = TextureSign::kSigned;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);
  constexpr rex::u32 kFlags = 0b1111u << 28;
  cache.RequestTextures(1);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 0);
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (8u | (8u << 6) | (8u << 12) | (8u << 18) | (1u << 26) | kFlags));
  CHECK(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundSignedTexture(0) == nullptr);

  // A format with a separate signed texture loads only the unsigned one.
  cache.signed_separate = true;
  fetch.format = TextureFormat::k_5_6_5;
  SetTextureFetch(registers, 0, fetch);
  cache.TextureFetchConstantWritten(0);
  cache.RequestTextures(1);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 0);
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (5u | (6u << 6) | (5u << 12) | (5u << 18) | (1u << 26) | kFlags));
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetKey().format == TextureFormat::k_5_6_5);
  CHECK(cache.BoundSignedTexture(0) == nullptr);

  // Components that are not signed or have more than 16 bits stay as they are.
  fetch.sign_y = TextureSign::kUnsigned;
  fetch.sign_w = TextureSign::kUnsignedBiased;
  SetTextureFetch(registers, 0, fetch);
  cache.TextureFetchConstantWritten(0);
  cache.RequestTextures(1);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == (2 << 6));
  CHECK(cache.GetActiveTextureConversionBits(0) ==
        (5u | (6u << 6) | (5u << 12) | (4u << 18) | (1u << 26) | (0b0101u << 28)));
  fetch.format = TextureFormat::k_32_32;
  fetch.sign_y = TextureSign::kSigned;
  fetch.sign_w = TextureSign::kSigned;
  SetTextureFetch(registers, 0, fetch);
  cache.TextureFetchConstantWritten(0);
  cache.RequestTextures(1);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 0b01010101);
  CHECK((cache.GetActiveTextureConversionBits(0) >> 28) == 0);
}

REX_TEST_CASE_METHOD(Fixture, "Signed components stay signed where a fetch may filter", "[gpu]") {
  using rex::xenos::TextureFormat;
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.signed_separate = true;
  rex::xenos::TextureFetch point_fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  point_fetch.num_format = 1;
  point_fetch.sign_x = TextureSign::kSigned;
  point_fetch.sign_y = TextureSign::kSigned;
  const auto signs_after = [&](const rex::xenos::TextureFetch& fetch, rex::u32 forced_filtering) {
    SetTextureFetch(registers, 0, fetch);
    cache.TextureFetchConstantWritten(0);
    cache.RequestTextures(1, forced_filtering);
    return cache.GetActiveTextureSwizzledSigns(0);
  };
  constexpr rex::u8 kSigned = 1 | (1 << 2);
  CHECK(signs_after(point_fetch, 0) == 0);
  rex::xenos::TextureFetch fetch = point_fetch;
  fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
  CHECK(signs_after(fetch, 0) == kSigned);
  fetch = point_fetch;
  fetch.mip_filter = rex::xenos::TextureFilter::kLinear;
  CHECK(signs_after(fetch, 0) == kSigned);
  fetch = point_fetch;
  fetch.num_format = 0;
  CHECK(signs_after(fetch, 0) == kSigned);
  // A fetch instruction of the shader filters.
  CHECK(signs_after(point_fetch, 1) == kSigned);
  CHECK(signs_after(point_fetch, 0b10) == 0);
  // A stack or a volume that the constant or an instruction blends.
  fetch = point_fetch;
  fetch.stacked = 1;
  CHECK(signs_after(fetch, 0) == 0);
  fetch.vol_mag_filter = 1;
  CHECK(signs_after(fetch, 0) == kSigned);
  fetch.vol_mag_filter = 0;
  fetch.vol_min_filter = 1;
  CHECK(signs_after(fetch, 0) == kSigned);
  // A texture with linear gamma components has its own signed texture.
  fetch = point_fetch;
  fetch.format = TextureFormat::k_2_10_10_10;
  fetch.sign_x = TextureSign::kGamma;
  CHECK(signs_after(fetch, 0) == (1 << 2));
  // A format whose unsigned texture does not hold the code. Z and W take the signs of X and Y.
  fetch = point_fetch;
  fetch.format = TextureFormat::k_32_32;
  CHECK(signs_after(fetch, 0) == 0b01010101);
  fetch.format = TextureFormat::k_8_8;
  CHECK(signs_after(fetch, 0) == 0);
}

REX_TEST_CASE_METHOD(
    Fixture, "A binding is rebuilt when its forced filtering changes only if it reads codes",
    "[gpu]") {
  using rex::xenos::TextureSign;
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.num_format = 1;
  fetch.sign_x = TextureSign::kSigned;
  SetTextureFetch(registers, 0, fetch);
  // Filtered by its constant, so no forced filtering matters.
  rex::xenos::TextureFetch ordinary = MakeTextureFetch2D(0x00200000, 64, 64);
  ordinary.num_format = 1;
  ordinary.mag_filter = rex::xenos::TextureFilter::kLinear;
  ordinary.sign_x = TextureSign::kSigned;
  SetTextureFetch(registers, 1, ordinary);
  TestTextureCache cache(registers, settings, shared);
  cache.RequestTextures(0b11, 0);
  REQUIRE(cache.binding_masks.size() == 1);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 0);
  CHECK(cache.GetActiveTextureSwizzledSigns(1) == 1);

  cache.RequestTextures(0b11, 0);
  CHECK(cache.binding_masks.size() == 1);
  cache.RequestTextures(0b11, 0b01);
  REQUIRE(cache.binding_masks.size() == 2);
  CHECK(cache.binding_masks[1] == 0b01);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 1);
  cache.RequestTextures(0b11, 0b01);
  CHECK(cache.binding_masks.size() == 2);
  cache.RequestTextures(0b11, 0b11);
  CHECK(cache.binding_masks.size() == 2);
  // A change outside the used textures builds nothing.
  cache.RequestTextures(0b10, 0);
  CHECK(cache.binding_masks.size() == 2);
  cache.RequestTextures(0b11, 0);
  REQUIRE(cache.binding_masks.size() == 3);
  CHECK(cache.binding_masks[2] == 0b01);
  CHECK(cache.GetActiveTextureSwizzledSigns(0) == 0);
  CHECK(cache.loads == 2);
}

REX_TEST_CASE("A base map sampler reads only level 0 with any filter", "[gpu]") {
  using rex::gpu::TextureCache;
  // With anisotropy the mip filter of the host sampler is linear, so the range has no width.
  CHECK(TextureCache::GetSamplerMaxLOD(true, true) == 0.0f);
  CHECK(TextureCache::GetSamplerMaxLOD(true, false) == 0.25f);
  CHECK(TextureCache::GetSamplerMaxLOD(false, false) == FLT_MAX);
  CHECK(TextureCache::GetSamplerMaxLOD(false, true) == FLT_MAX);
}

REX_TEST_CASE_METHOD(Fixture,
                     "A base map fetch of an instruction keeps the base level of a texture",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 64, 64);
  fetch.mip_address = TextureAddress(1) >> 12;
  fetch.mip_min_level = 1;
  fetch.mip_max_level = 6;
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(1);
  const TestTextureCache::Texture* mips_only = cache.BoundTexture(0);
  REQUIRE(mips_only != nullptr);
  CHECK(mips_only->GetKey().base_page == 0);

  cache.RequestTextures(1, 0, 1);
  const TestTextureCache::Texture* with_base = cache.BoundTexture(0);
  REQUIRE(with_base != nullptr);
  CHECK(with_base->GetKey().base_page == TextureAddress(0) >> 12);
  CHECK(with_base->GetKey().mip_page == TextureAddress(1) >> 12);
  CHECK(cache.loads == 2);

  cache.RequestTextures(1);
  CHECK(cache.BoundTexture(0) == mips_only);
  cache.RequestTextures(1, 0, 1);
  CHECK(cache.BoundTexture(0) == with_base);
  CHECK(cache.loads == 2);
}

REX_TEST_CASE_METHOD(Fixture, "Sampler filters come from the instruction and anisotropy",
                     "[gpu][texture_cache]") {
  using rex::xenos::AnisoFilter;
  using rex::xenos::TextureFilter;
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeMipmappedLinearFetch());
  TestTextureCache cache(registers, settings, shared);
  const auto make = [&](const TestSamplerBinding& binding, rex::i32 anisotropy,
                        const TestTextureCache::SamplerHostLimits& limits = {}) {
    return cache.MakeSamplerParameters(binding, false, anisotropy, limits,
                                       [](const rex::xenos::TextureFetch&) { return true; });
  };

  const auto from_fetch = make({}, 0);
  CHECK(from_fetch.mag_linear == 1);
  CHECK(from_fetch.min_linear == 1);
  CHECK(from_fetch.mip_linear == 0);
  CHECK(from_fetch.aniso_filter == AnisoFilter::kDisabled);

  TestSamplerBinding binding;
  binding.mag_filter = TextureFilter::kPoint;
  binding.mip_filter = TextureFilter::kLinear;
  const auto from_instruction = make(binding, 0);
  CHECK(from_instruction.mag_linear == 0);
  CHECK(from_instruction.min_linear == 1);
  CHECK(from_instruction.mip_linear == 1);

  binding.aniso_filter = AnisoFilter::kMax41;
  const auto anisotropic = make(binding, 0);
  CHECK(anisotropic.aniso_filter == AnisoFilter::kMax41);
  CHECK(anisotropic.mag_linear == 1);
  CHECK(anisotropic.min_linear == 1);
  CHECK(anisotropic.mip_linear == 1);
  CHECK(make(binding, 0, {AnisoFilter::kMax21, true}).aniso_filter == AnisoFilter::kMax21);

  TestSamplerBinding requested;
  requested.aniso_filter = AnisoFilter::kMax41;
  CHECK(make(requested, 1).aniso_filter == AnisoFilter::kDisabled);
  CHECK(make({}, 2).aniso_filter == AnisoFilter::kMax21);
  CHECK(make({}, 16).aniso_filter == AnisoFilter::kMax161);
  CHECK(make({}, 8).aniso_filter == AnisoFilter::kMax81);
  CHECK(make({}, 8, {AnisoFilter::kMax41, true}).aniso_filter == AnisoFilter::kMax41);
  TestSamplerBinding point_magnification;
  point_magnification.mag_filter = TextureFilter::kPoint;
  CHECK(make(point_magnification, 8).aniso_filter == AnisoFilter::kDisabled);
  TestSamplerBinding base_map;
  base_map.mip_filter = TextureFilter::kBaseMap;
  const auto base_level = make(base_map, 8);
  CHECK(base_level.aniso_filter == AnisoFilter::kDisabled);
  CHECK(base_level.mip_base_map == 1);
  CHECK(base_level.mip_min_level == 0);

  rex::xenos::TextureFetch one_level = MakeMipmappedLinearFetch();
  one_level.mip_max_level = 0;
  SetTextureFetch(registers, 0, one_level);
  CHECK(make({}, 8).aniso_filter == AnisoFilter::kDisabled);
}

REX_TEST_CASE_METHOD(Fixture, "A sampler of a format without linear filtering reads points",
                     "[gpu][texture_cache]") {
  using rex::xenos::AnisoFilter;
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeMipmappedLinearFetch());
  TestTextureCache cache(registers, settings, shared);
  rex::u32 asked = 0;
  const auto make = [&](const TestSamplerBinding& binding) {
    return cache.MakeSamplerParameters(binding, false, 8, {}, [&](const rex::xenos::TextureFetch&) {
      ++asked;
      return false;
    });
  };

  TestSamplerBinding binding;
  binding.aniso_filter = AnisoFilter::kMax41;
  const auto unfiltered = make(binding);
  CHECK(asked == 1);
  CHECK(unfiltered.mag_linear == 0);
  CHECK(unfiltered.min_linear == 0);
  CHECK(unfiltered.mip_linear == 0);
  CHECK(unfiltered.aniso_filter == AnisoFilter::kDisabled);

  binding.mag_filter = rex::xenos::TextureFilter::kPoint;
  binding.min_filter = rex::xenos::TextureFilter::kPoint;
  binding.mip_filter = rex::xenos::TextureFilter::kPoint;
  binding.aniso_filter = AnisoFilter::kDisabled;
  make(binding);
  CHECK(asked == 1);
}

REX_TEST_CASE_METHOD(Fixture, "Sampler clamp modes and border values follow the host",
                     "[gpu][texture_cache]") {
  using rex::xenos::ClampMode;
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(TextureAddress(0), 64, 64);
  fetch.clamp_x = ClampMode::kMirrorClampToEdge;
  fetch.clamp_y = ClampMode::kClampToHalfway;
  SetTextureFetch(registers, 0, fetch);
  fetch.clamp_x = ClampMode::kMirrorClampToHalfway;
  fetch.clamp_y = ClampMode::kMirrorClampToBorder;
  SetTextureFetch(registers, 1, fetch);
  fetch.num_format = 1;
  fetch.sign_x = rex::xenos::TextureSign::kSigned;
  fetch.border_color = rex::xenos::BorderColor::k_ABGR_White;
  SetTextureFetch(registers, 2, fetch);
  TestTextureCache cache(registers, settings, shared);
  const auto make = [&](rex::u32 fetch_constant, bool forced_filtering,
                        bool mirror_clamp_to_edge = true) {
    TestSamplerBinding binding;
    binding.fetch_constant = fetch_constant;
    return cache.MakeSamplerParameters(binding, forced_filtering, 0,
                                       {rex::xenos::AnisoFilter::kMax161, mirror_clamp_to_edge},
                                       [](const rex::xenos::TextureFetch&) { return true; });
  };

  CHECK(make(0, false).clamp_x == ClampMode::kMirrorClampToEdge);
  CHECK(make(0, false, false).clamp_x == ClampMode::kMirroredRepeat);
  CHECK(make(0, false).clamp_y == ClampMode::kClampToBorder);
  CHECK(make(1, false).clamp_x == ClampMode::kClampToBorder);
  CHECK(make(1, false).clamp_y == ClampMode::kClampToBorder);
  CHECK(make(2, false).border_values != make(2, true).border_values);
}
