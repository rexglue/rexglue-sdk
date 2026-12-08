/**
 * @file        tests/unit/gpu/vulkan_texture_descriptor_reuse_test.cpp
 * @brief       Reuse of Vulkan texture descriptor sets whose views and samplers match.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>

#include "gpu/xenos/vulkan/texture_descriptor_reuse.h"

using rex::u32;
using rex::gpu::vulkan::KeptTextureDescriptors;

namespace {

/** Stands in for VkDescriptorImageInfo. */
struct FakeImageInfo {
  const void* sampler;
  // NOLINTNEXTLINE(readability-identifier-naming): the VkDescriptorImageInfo field name
  const void* imageView;
  // NOLINTNEXTLINE(readability-identifier-naming): the VkDescriptorImageInfo field name
  int imageLayout;
};

int objects[8];

/** 2 textures, then 2 samplers. */
std::array<FakeImageInfo, 4> MakeInfos() {
  return {{
      {nullptr, &objects[0], 1},
      {nullptr, &objects[1], 1},
      {&objects[2], nullptr, 0},
      {&objects[3], nullptr, 0},
  }};
}

}  // namespace

REX_TEST_CASE("An empty kept texture set never matches", "[gpu][vulkan]") {
  KeptTextureDescriptors<FakeImageInfo> kept;
  const auto infos = MakeInfos();
  CHECK_FALSE(kept.Matches(2, 2, infos.data()));
  CHECK_FALSE(kept.Matches(0, 0, infos.data()));
}

REX_TEST_CASE("A kept texture set matches identical infos", "[gpu][vulkan]") {
  KeptTextureDescriptors<FakeImageInfo> kept;
  auto infos = MakeInfos();
  kept.Keep(2, 2, infos.data());
  const auto same = MakeInfos();
  CHECK(kept.Matches(2, 2, same.data()));
  // The kept infos are a copy.
  infos[0].imageView = &objects[7];
  CHECK(kept.Matches(2, 2, same.data()));
}

REX_TEST_CASE("A kept texture set misses on any changed info or count", "[gpu][vulkan]") {
  KeptTextureDescriptors<FakeImageInfo> kept;
  const auto infos = MakeInfos();
  kept.Keep(2, 2, infos.data());

  auto changed_view = MakeInfos();
  changed_view[1].imageView = &objects[4];
  CHECK_FALSE(kept.Matches(2, 2, changed_view.data()));

  auto changed_sampler = MakeInfos();
  changed_sampler[3].sampler = &objects[5];
  CHECK_FALSE(kept.Matches(2, 2, changed_sampler.data()));

  auto changed_layout = MakeInfos();
  changed_layout[0].imageLayout = 0;
  CHECK_FALSE(kept.Matches(2, 2, changed_layout.data()));

  CHECK_FALSE(kept.Matches(3, 1, infos.data()));
  CHECK_FALSE(kept.Matches(1, 3, infos.data()));
  CHECK_FALSE(kept.Matches(2, 1, infos.data()));
  CHECK_FALSE(kept.Matches(1, 2, infos.data()));
}

REX_TEST_CASE("Invalidate makes a kept texture set miss", "[gpu][vulkan]") {
  KeptTextureDescriptors<FakeImageInfo> kept;
  const auto infos = MakeInfos();
  kept.Keep(2, 2, infos.data());
  REQUIRE(kept.Matches(2, 2, infos.data()));
  kept.Invalidate();
  CHECK_FALSE(kept.Matches(2, 2, infos.data()));
  kept.Keep(2, 2, infos.data());
  CHECK(kept.Matches(2, 2, infos.data()));
}

REX_TEST_CASE("A shorter kept texture set matches on its own counts", "[gpu][vulkan]") {
  KeptTextureDescriptors<FakeImageInfo> kept;
  const auto infos = MakeInfos();
  kept.Keep(2, 2, infos.data());
  // One texture and one sampler.
  const std::array<FakeImageInfo, 2> shorter{
      {{nullptr, &objects[6], 1}, {&objects[2], nullptr, 0}}};
  kept.Keep(1, 1, shorter.data());
  CHECK(kept.Matches(1, 1, shorter.data()));
  CHECK_FALSE(kept.Matches(2, 2, infos.data()));
}
