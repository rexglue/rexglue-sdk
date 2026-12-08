/**
 * @file        tests/unit/gpu/vulkan_binding_benchmark_test.cpp
 * @brief       Cost of the Vulkan draw binding checks on the CPU.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <array>
#include <unordered_map>
#include <utility>

#include "gpu/xenos/vulkan/constant_buffer_binding.h"
#include "gpu/xenos/vulkan/sampler_memo.h"
#include "gpu/xenos/vulkan/texture_descriptor_reuse.h"

using rex::u32;
using rex::u64;
using rex::gpu::vulkan::CanReuseSampler;
using rex::gpu::vulkan::DynamicConstantBindings;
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

constexpr u32 kInfoCount = 16;
constexpr u32 kTextureCount = 12;
constexpr u32 kSamplerCount = kInfoCount - kTextureCount;

std::array<int, kInfoCount + 1> objects;

std::array<FakeImageInfo, kInfoCount> MakeInfos() {
  std::array<FakeImageInfo, kInfoCount> infos{};
  for (u32 i = 0; i < kInfoCount; ++i) {
    if (i < kTextureCount) {
      infos[i] = {nullptr, &objects[i], 1};
    } else {
      infos[i] = {&objects[i], nullptr, 0};
    }
  }
  return infos;
}

}  // namespace

REX_TEST_CASE("Vulkan texture descriptor reuse check", "[gpu][vulkan][benchmark]") {
  const std::array<FakeImageInfo, kInfoCount> infos = MakeInfos();
  std::array<FakeImageInfo, kInfoCount> last_differs = MakeInfos();
  last_differs[kInfoCount - 1].sampler = &objects[kInfoCount];
  KeptTextureDescriptors<FakeImageInfo> kept;
  kept.Keep(kTextureCount, kSamplerCount, infos.data());
  u32 matches = 0;
  u32 misses = 0;
  BENCHMARK("baseline: an empty call") {
    return 0;
  };
  BENCHMARK("16 matching infos") {
    const bool matched = kept.Matches(kTextureCount, kSamplerCount, infos.data());
    matches += matched ? 1 : 0;
    return matched;
  };
  BENCHMARK("16 infos, last differs") {
    const bool matched = kept.Matches(kTextureCount, kSamplerCount, last_differs.data());
    misses += matched ? 0 : 1;
    return matched;
  };
  KeptTextureDescriptors<FakeImageInfo> kept_again;
  BENCHMARK("Keep of 16 infos") {
    kept_again.Keep(kTextureCount, kSamplerCount, infos.data());
    return kept_again.Matches(0, 0, infos.data());
  };
  CHECK(matches > 0);
  CHECK(misses > 0);
  CHECK(kept_again.Matches(kTextureCount, kSamplerCount, infos.data()));
}

REX_TEST_CASE("Vulkan constant buffer binding update", "[gpu][vulkan][benchmark]") {
  constexpr u32 kBufferCount = 5;
  DynamicConstantBindings<u64, kBufferCount> bindings;
  for (u32 i = 0; i < kBufferCount; ++i) {
    bindings.Update(i, 1, 64, 0);
  }
  bindings.MarkWritten();
  u32 offset = 0;
  u64 page = 1;
  u32 rewrites = 0;
  u32 offset_changes = 0;
  BENCHMARK("baseline: an empty call") {
    return 0;
  };
  BENCHMARK("5 updates, new offsets only") {
    offset += 256;
    bool rewrite = false;
    for (u32 i = 0; i < kBufferCount; ++i) {
      const auto result = bindings.Update(i, page, 64, offset);
      rewrite |= result.rewrite;
      offset_changes += result.offset_changed ? 1 : 0;
    }
    return rewrite;
  };
  BENCHMARK("5 updates, new page") {
    ++page;
    bool rewrite = false;
    for (u32 i = 0; i < kBufferCount; ++i) {
      rewrite |= bindings.Update(i, page, 64, offset).rewrite;
    }
    rewrites += rewrite ? 1 : 0;
    bindings.MarkWritten();
    return rewrite;
  };
  CHECK(offset_changes > 0);
  CHECK(rewrites > 0);
}

REX_TEST_CASE("Vulkan sampler reuse check", "[gpu][vulkan][benchmark]") {
  constexpr u32 kSlotCount = 4;
  constexpr u64 kSubmission = 3;
  // Parameters and sampler of each slot, as the draw keeps them.
  std::array<std::pair<u32, const void*>, kSlotCount> slots{};
  // The model of the sampler map that UseSampler searches on a hit.
  std::unordered_map<u32, const void*> samplers;
  for (u32 i = 0; i < 64; ++i) {
    samplers.emplace(i * 0x9E3779B1u, &objects[i % kInfoCount]);
  }
  for (u32 i = 0; i < kSlotCount; ++i) {
    const u32 parameters = (i * 7) * 0x9E3779B1u;
    slots[i] = {parameters, samplers.at(parameters)};
  }
  u32 hits = 0;
  u32 finds = 0;
  BENCHMARK("baseline: an empty call") {
    return 0;
  };
  BENCHMARK("4 memo hits") {
    u32 reused = 0;
    for (const auto& slot : slots) {
      reused +=
          CanReuseSampler(slot.first, slot.second, kSubmission, slot.first, kSubmission, 0) ? 1 : 0;
    }
    hits += reused;
    return reused;
  };
  BENCHMARK("4 unordered_map<u32> finds") {
    u32 found = 0;
    for (const auto& slot : slots) {
      auto it = samplers.find(slot.first);
      found += (it != samplers.end() && it->second == slot.second) ? 1 : 0;
    }
    finds += found;
    return found;
  };
  CHECK(hits > 0);
  CHECK(finds > 0);
}
