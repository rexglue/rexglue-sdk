/**
 * @file        tests/unit/gpu/draw_range_gather_test.cpp
 * @brief       Tests of the gatherer of the vertex fetch ranges of a draw.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/physical_memory.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::GatherVertexFetchRanges;
using rex::gpu::VertexFetchGatherError;
using rex::xenos::FetchConstantType;
using rex::xenos::VertexFetch;
using Ranges = std::vector<std::pair<u32, u32>>;

/** Vertex fetch constants by index, each of the vertex type with its index in the address. */
struct Constants {
  std::array<VertexFetch, rex::xenos::kVertexFetchConstantCount> fetches{};

  Constants() {
    for (u32 i = 0; i < fetches.size(); ++i) {
      fetches[i].type = FetchConstantType::kVertex;
      fetches[i].address = 0x1000 + i * 0x100;
      fetches[i].size = 0x40 + i;
    }
  }

  auto Getter() const {
    return [this](u32 index) { return fetches[index]; };
  }
};

std::pair<u32, u32> RangeOf(const VertexFetch& fetch) {
  return {static_cast<u32>(fetch.address) << 2, static_cast<u32>(fetch.size) << 2};
}

}  // namespace

REX_TEST_CASE("The vertex fetch gatherer skips constants in sync", "[gpu][xenos]") {
  const Constants constants;
  const u32 bitmap[3] = {0b1011, 0, 0};
  const u64 in_sync[2] = {0b0010, 0};
  Ranges ranges;
  u64 gathered[2] = {~u64{0}, ~u64{0}};
  const auto result =
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[0]), RangeOf(constants.fetches[3])});
  CHECK(gathered[0] == 0b1001);
  CHECK(gathered[1] == 0);
}

REX_TEST_CASE("The vertex fetch gatherer gives no range for an empty bitmap", "[gpu][xenos]") {
  const Constants constants;
  const u32 bitmap[3] = {};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {1, 1};
  const auto result =
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges.empty());
  CHECK(gathered[0] == 0);
  CHECK(gathered[1] == 0);
}

REX_TEST_CASE("The vertex fetch gatherer fails on the invalid vertex type unless it is allowed",
              "[gpu][xenos]") {
  Constants constants;
  constants.fetches[5].type = FetchConstantType::kInvalidVertex;
  const u32 bitmap[3] = {(1u << 2) | (1u << 5) | (1u << 7), 0, 0};
  const u64 in_sync[2] = {};

  Ranges ranges;
  u64 gathered[2] = {};
  auto result =
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kInvalidType);
  CHECK(result.index == 5);
  CHECK(result.fetch.dword_0 == constants.fetches[5].dword_0);
  CHECK(result.fetch.dword_1 == constants.fetches[5].dword_1);

  ranges.clear();
  result = GatherVertexFetchRanges(bitmap, in_sync, true, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[2]), RangeOf(constants.fetches[5]),
                         RangeOf(constants.fetches[7])});
  CHECK(gathered[0] == ((1u << 2) | (1u << 5) | (1u << 7)));
}

REX_TEST_CASE("The vertex fetch gatherer fails on a texture fetch constant", "[gpu][xenos]") {
  Constants constants;
  constants.fetches[40].type = FetchConstantType::kTexture;
  const u32 bitmap[3] = {0, 1u << (40 - 32), 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const auto result =
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNotVertex);
  CHECK(result.index == 40);
  CHECK(ranges.empty());
}

REX_TEST_CASE("The vertex fetch gatherer reads a texture constant as a vertex one when allowed",
              "[gpu][xenos]") {
  Constants constants;
  constants.fetches[40].type = FetchConstantType::kTexture;
  const u32 bitmap[3] = {0, 1u << (40 - 32), 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const auto result =
      GatherVertexFetchRanges(bitmap, in_sync, true, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[40])});
}

REX_TEST_CASE("The vertex fetch gatherer shifts the address and size from dwords to bytes",
              "[gpu][xenos]") {
  Constants constants;
  constants.fetches[0].address = 0x1FFFFFFF >> 2;
  constants.fetches[0].size = 0xFFFFFF;
  const u32 bitmap[3] = {1, 0, 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  REQUIRE(
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered).error ==
      VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{{(0x1FFFFFFFu >> 2) << 2, 0xFFFFFFu << 2}});
}

REX_TEST_CASE("Guest GPU addresses mirror physical memory every 512 MB", "[gpu][xenos]") {
  using rex::gpu::ToPhysicalAddress;
  using rex::gpu::ToPhysicalAddressDwords;
  CHECK(ToPhysicalAddress(0x00001000) == 0x00001000);
  CHECK(ToPhysicalAddress(0x1FFFFFFF) == 0x1FFFFFFF);
  CHECK(ToPhysicalAddress(0x20000000) == 0);
  CHECK(ToPhysicalAddress(0xA0001000) == 0x00001000);
  // The tail writeback and XPS locked L2 ranges of the GPU, which the CPU reaches at 0x7F000000.
  CHECK(ToPhysicalAddress(0xC0000000) == 0);
  CHECK(ToPhysicalAddress(0xC0100000) == 0x00100000);
  CHECK(ToPhysicalAddress(0xFFFFFFFF) == 0x1FFFFFFF);
  CHECK(ToPhysicalAddressDwords(0xC0100000 >> 2) == 0x00100000 >> 2);
  CHECK(ToPhysicalAddressDwords(0x3FFFFFFF) == 0x07FFFFFF);
  CHECK(ToPhysicalAddressDwords(0x07FFFFFF) == 0x07FFFFFF);
  for (const u32 address : {0x00000000u, 0x0ABCDEF0u, 0x1FFFFFFCu, 0xC0100000u, 0xFFFFFFFCu}) {
    INFO("address " << address);
    CHECK(ToPhysicalAddressDwords(address >> 2) << 2 == ToPhysicalAddress(address));
  }
}

REX_TEST_CASE("The vertex fetch gatherer masks the address to physical memory", "[gpu][xenos]") {
  Constants constants;
  // 0xC0101000, in the XPS range, and 0xA0002000.
  constants.fetches[0].address = 0xC0101000u >> 2;
  constants.fetches[1].address = 0xA0002000u >> 2;
  const u32 bitmap[3] = {0b11, 0, 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  REQUIRE(
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered).error ==
      VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{{0x00101000, static_cast<u32>(constants.fetches[0].size) << 2},
                         {0x00002000, static_cast<u32>(constants.fetches[1].size) << 2}});
  CHECK(gathered[0] == 0b11);
}

REX_TEST_CASE("The vertex fetch gatherer appends to the ranges and marks indices 63, 64 and 95",
              "[gpu][xenos]") {
  const Constants constants;
  const u32 bitmap[3] = {0, 1u << 31, (1u << 0) | (1u << 31)};
  const u64 in_sync[2] = {};
  Ranges ranges = {{0x10, 0x20}};
  u64 gathered[2] = {};
  REQUIRE(
      GatherVertexFetchRanges(bitmap, in_sync, false, constants.Getter(), ranges, gathered).error ==
      VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{{0x10, 0x20},
                         RangeOf(constants.fetches[63]),
                         RangeOf(constants.fetches[64]),
                         RangeOf(constants.fetches[95])});
  CHECK(gathered[0] == u64{1} << 63);
  CHECK(gathered[1] == ((u64{1} << 0) | (u64{1} << 31)));

  // With 64 in sync, only 63 and 95 are gathered.
  const u64 in_sync_64[2] = {0, 1};
  ranges.clear();
  REQUIRE(GatherVertexFetchRanges(bitmap, in_sync_64, false, constants.Getter(), ranges, gathered)
              .error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[63]), RangeOf(constants.fetches[95])});
  CHECK(gathered[0] == u64{1} << 63);
  CHECK(gathered[1] == u64{1} << 31);
}

REX_TEST_CASE("The vertex fetch gatherer also gathers the constants the pixel shader fetches",
              "[gpu][xenos]") {
  const Constants constants;
  const u32 vertex_bitmap[3] = {1u << 3, 0, 0};
  const u32 pixel_bitmap[3] = {(1u << 3) | (1u << 9), 0, 1u << (70 - 64)};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const auto result = GatherVertexFetchRanges(vertex_bitmap, pixel_bitmap, in_sync, false,
                                              constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[3]), RangeOf(constants.fetches[9]),
                         RangeOf(constants.fetches[70])});
  CHECK(gathered[0] == ((1u << 3) | (1u << 9)));
  CHECK(gathered[1] == (u64{1} << (70 - 64)));
}

REX_TEST_CASE("The vertex fetch gatherer skips a pixel shader constant that is not a vertex one",
              "[gpu][xenos]") {
  Constants constants;
  constants.fetches[9].type = FetchConstantType::kTexture;
  constants.fetches[12].type = FetchConstantType::kInvalidVertex;
  const u32 vertex_bitmap[3] = {1u << 3, 0, 0};
  const u32 pixel_bitmap[3] = {(1u << 9) | (1u << 12), 0, 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const auto result = GatherVertexFetchRanges(vertex_bitmap, pixel_bitmap, in_sync, false,
                                              constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNone);
  CHECK(ranges == Ranges{RangeOf(constants.fetches[3])});
  CHECK(gathered[0] == (1u << 3));
}

REX_TEST_CASE("The vertex fetch gatherer fails on a texture constant both shaders fetch",
              "[gpu][xenos]") {
  Constants constants;
  constants.fetches[9].type = FetchConstantType::kTexture;
  const u32 bitmap[3] = {1u << 9, 0, 0};
  const u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const auto result =
      GatherVertexFetchRanges(bitmap, bitmap, in_sync, false, constants.Getter(), ranges, gathered);
  CHECK(result.error == VertexFetchGatherError::kNotVertex);
  CHECK(result.index == 9);
}
