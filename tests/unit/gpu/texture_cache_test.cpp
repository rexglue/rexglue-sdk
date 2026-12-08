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
