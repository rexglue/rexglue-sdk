/**
 * @file        tests/unit/gpu/texture_layout_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/fetch.h>

namespace {

constexpr rex::u32 kPitch = 64;
constexpr rex::u32 kHeight = 64;
constexpr rex::u32 kBytesPerBlockLog2 = 2;

}  // namespace

REX_TEST_CASE("The 3D lower bound of every layer in a tile is the first layer of the tile",
              "[gpu][texture]") {
  const rex::u32 first =
      rex::xenos::GetTiledAddressLowerBound3D(0, 0, 0, kPitch, kHeight, kBytesPerBlockLog2);
  for (rex::u32 front = 1; front < rex::xenos::kTextureTileDepth; ++front) {
    CHECK(rex::xenos::GetTiledAddressLowerBound3D(0, 0, front, kPitch, kHeight,
                                                  kBytesPerBlockLog2) == first);
  }
}

REX_TEST_CASE("The 3D lower bound moves to the next tile at the tile depth", "[gpu][texture]") {
  const rex::u32 first =
      rex::xenos::GetTiledAddressLowerBound3D(0, 0, 0, kPitch, kHeight, kBytesPerBlockLog2);
  const rex::u32 next = rex::xenos::GetTiledAddressLowerBound3D(
      0, 0, rex::xenos::kTextureTileDepth, kPitch, kHeight, kBytesPerBlockLog2);
  constexpr rex::u32 kTileBlocks = rex::xenos::kTextureTileWidthHeight *
                                   rex::xenos::kTextureTileWidthHeight *
                                   rex::xenos::kTextureTileDepth;
  constexpr rex::u32 kTilesPerSlab = (kPitch / rex::xenos::kTextureTileWidthHeight) *
                                     (kHeight / rex::xenos::kTextureTileWidthHeight);
  constexpr rex::u32 kSlabBytes = kTilesPerSlab * (kTileBlocks << kBytesPerBlockLog2);
  constexpr rex::u32 kBankSwizzleBytes = 0x880;
  CHECK(first == 0);
  CHECK(next == kSlabBytes + kBankSwizzleBytes);
}

namespace {

// 2D tiled fetch, D3D packs level 0 when the shorter side is 16 or less.
rex::xenos::TextureFetch MakePackedFetch(rex::u32 width, rex::u32 height, rex::u32 base_page,
                                         rex::u32 mip_page, bool packed_mips) {
  rex::xenos::TextureFetch fetch = {};
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.tiled = 1;
  fetch.pitch = (width + 31) >> 5;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.base_address = base_page;
  fetch.mip_address = mip_page;
  fetch.packed_mips = packed_mips ? 1 : 0;
  fetch.mip_min_level = 0;
  fetch.mip_max_level = 15;
  return fetch;
}

struct FetchSubresources {
  rex::u32 base_page;
  rex::u32 mip_page;
  rex::u32 mip_min_level;
  rex::u32 mip_max_level;
};

FetchSubresources GetFetchSubresources(const rex::xenos::TextureFetch& fetch) {
  FetchSubresources result;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &result.base_page,
                                               &result.mip_page, &result.mip_min_level,
                                               &result.mip_max_level);
  return result;
}

}  // namespace

REX_TEST_CASE("A packed level 0 takes its mips from the base address without a mip address",
              "[gpu]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(16, 16, 0x10, 0, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_min_level == 0);
  CHECK(sub.mip_max_level == 4);
}

REX_TEST_CASE("A packed level 0 takes its mips from the base address over a mip address", "[gpu]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(32, 8, 0x10, 0x20, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_max_level == 5);
}

REX_TEST_CASE("The tail of a packed level 0 has the pitch and layer stride of the base", "[gpu]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  // A 64 texel pitch, wider than the 32 texel pitch of a 16 texel wide mip.
  for (bool tiled : {true, false}) {
    CAPTURE(tiled);
    const rex::xenos::GuestTextureLayout layout =
        rex::xenos::GetGuestTextureLayout(DataDimension::k2DOrStacked, 2, 16, 72, 2, true, tiled,
                                          TextureFormat::k_8_8_8_8, true, true, 4);
    REQUIRE(layout.packed_level == 0);
    CHECK(layout.base.row_pitch_bytes == 64 * 4);
    CHECK(layout.mips[0].row_pitch_bytes == layout.base.row_pitch_bytes);
    // 72 rows padded to 96, not to the power of two 128.
    CHECK(layout.base.z_layer_stride_block_rows == 96);
    CHECK(layout.mips[0].z_layer_stride_block_rows == layout.base.z_layer_stride_block_rows);
    CHECK(layout.mips[0].array_layer_stride_bytes == layout.base.array_layer_stride_bytes);
  }
  // A fetch from level 1 up reads the tail at the base address with the same strides.
  const rex::xenos::GuestTextureLayout no_base =
      rex::xenos::GetGuestTextureLayout(DataDimension::k2DOrStacked, 2, 16, 72, 2, true, true,
                                        TextureFormat::k_8_8_8_8, true, false, 4);
  CHECK(no_base.mips[0].row_pitch_bytes == 64 * 4);
  CHECK(no_base.mips[0].z_layer_stride_block_rows == 96);
}

REX_TEST_CASE("Mips of a texture without a packed level 0 stay at the mip address", "[gpu]") {
  const FetchSubresources packed_later =
      GetFetchSubresources(MakePackedFetch(64, 64, 0x10, 0x20, true));
  CHECK(packed_later.mip_page == 0x20);
  const FetchSubresources unpacked = GetFetchSubresources(MakePackedFetch(16, 16, 0x10, 0, false));
  CHECK(unpacked.mip_page == 0);
  CHECK(unpacked.mip_max_level == 0);
  const FetchSubresources no_base = GetFetchSubresources(MakePackedFetch(16, 16, 0, 0x20, true));
  CHECK(no_base.base_page == 0);
  CHECK(no_base.mip_page == 0x20);
}

namespace {

std::array<rex::u32, 3> GetMipOffsets(rex::xenos::DataDimension dimension,
                                      rex::u32 depth_or_array_size, bool is_stacked = false) {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(dimension, 4, 128, 128, depth_or_array_size, is_stacked,
                                        true, rex::xenos::TextureFormat::k_8_8_8_8, false, true, 3);
  return {layout.mip_offsets_bytes[1], layout.mip_offsets_bytes[2], layout.mip_offsets_bytes[3]};
}

}  // namespace

REX_TEST_CASE("A stored mip level of a stack holds a multiple of four layers", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 7, true) ==
        std::array<rex::u32, 3>{0, 131072, 163840});
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 4, true) ==
        std::array<rex::u32, 3>{0, 65536, 81920});
}

REX_TEST_CASE("A stored mip level of a 3D texture holds a multiple of four slices of its own depth",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k3D, 6) == std::array<rex::u32, 3>{0, 65536, 81920});
  CHECK(GetMipOffsets(DataDimension::k3D, 16) == std::array<rex::u32, 3>{0, 131072, 147456});
}

REX_TEST_CASE("A stored mip level of a 2D texture or a cube map holds its layers only",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 1) == std::array<rex::u32, 3>{0, 16384, 20480});
  CHECK(GetMipOffsets(DataDimension::kCube, 6) == std::array<rex::u32, 3>{0, 98304, 122880});
}

REX_TEST_CASE("A stacked texture of one layer holds four layers in a mip level", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using Offsets = std::array<rex::u32, 2>;
  struct Case {
    rex::u32 size, max_level;
    bool tiled, packed;
    Offsets stack, plain;
  };
  for (const Case& c : {Case{32, 5, true, false, {0, 16384}, {0, 4096}},
                        Case{32, 5, false, false, {0, 32768}, {0, 8192}},
                        Case{64, 6, true, true, {0, 16384}, {0, 4096}},
                        Case{64, 6, false, true, {0, 32768}, {0, 8192}}}) {
    CAPTURE(c.size, c.tiled);
    for (bool stacked : {true, false}) {
      CAPTURE(stacked);
      const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
          DataDimension::k2DOrStacked, c.size / 32, c.size, c.size, 1, stacked, c.tiled,
          rex::xenos::TextureFormat::k_8_8_8_8, c.packed, true, c.max_level);
      CHECK(Offsets{layout.mip_offsets_bytes[1], layout.mip_offsets_bytes[2]} ==
            (stacked ? c.stack : c.plain));
    }
  }
}

REX_TEST_CASE("The tail levels of a 2x1 texture go along X", "[gpu]") {
  using rex::xenos::TextureFormat;
  rex::u32 x = 0;
  rex::u32 y = 0;
  rex::u32 z = 0;
  REQUIRE(rex::xenos::GetPackedMipOffset(2, 1, 1, TextureFormat::k_8_8_8_8, 0, x, y, z));
  CHECK(x == 16);
  CHECK(y == 0);
  REQUIRE(rex::xenos::GetPackedMipOffset(2, 1, 1, TextureFormat::k_8_8_8_8, 1, x, y, z));
  CHECK(x == 8);
  CHECK(y == 0);
  // Other wide textures, the one whose level 1 is 2x1 included, have it along Y.
  REQUIRE(rex::xenos::GetPackedMipOffset(4, 1, 1, TextureFormat::k_8_8_8_8, 1, x, y, z));
  CHECK(x == 0);
  CHECK(y == 8);
}

REX_TEST_CASE("The levels of a volume past 1x1 are at a Z offset from the depth and the level",
              "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Case {
    rex::u32 width, height, depth, level, z;
  };
  for (const Case& c : {Case{4, 4, 256, 3, 128}, Case{4, 4, 256, 8, 4}, Case{8, 8, 65, 4, 32},
                        Case{5, 5, 128, 4, 32}, Case{16, 32, 256, 6, 16}, Case{32, 32, 256, 6, 16},
                        Case{64, 32, 256, 7, 8}}) {
    CAPTURE(c.width, c.height, c.depth, c.level);
    rex::u32 x = 0;
    rex::u32 y = 0;
    rex::u32 z = 0;
    REQUIRE(rex::xenos::GetPackedMipOffset(c.width, c.height, c.depth, TextureFormat::k_8_8_8_8,
                                           c.level, x, y, z));
    CHECK(x == 0);
    CHECK(y == 0);
    CHECK(z == c.z);
  }
}

REX_TEST_CASE("The levels of a packed tail up to 1x1 are along X or Y", "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Case {
    rex::u32 width, height, depth, level, x, y;
  };
  for (const Case& c : {Case{32, 32, 256, 4, 0, 8}, Case{32, 32, 256, 5, 0, 4},
                        Case{16, 16, 1, 4, 0, 4}, Case{64, 16, 1, 3, 32, 0}}) {
    CAPTURE(c.width, c.height, c.depth, c.level);
    rex::u32 x = 0;
    rex::u32 y = 0;
    rex::u32 z = 0;
    REQUIRE(rex::xenos::GetPackedMipOffset(c.width, c.height, c.depth, TextureFormat::k_8_8_8_8,
                                           c.level, x, y, z));
    CHECK(x == c.x);
    CHECK(y == c.y);
    CHECK(z == 0);
  }
}

REX_TEST_CASE("The extent of the packed tail of a volume reaches the levels past 1x1",
              "[gpu][texture]") {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k3D, 1, 4, 4, 65, false, true,
                                        rex::xenos::TextureFormat::k_8_8_8_8, true, true, 6);
  REQUIRE(layout.packed_level == 0);
  CHECK(layout.base.z_extent == 65);
  CHECK(layout.mips[0].z_extent == 72);
}

REX_TEST_CASE("CopySwapBlock writes only the block in every endian mode", "[gpu]") {
  using rex::xenos::Endian;
  // Eight bytes of input, then guard bytes the copy must not change.
  const std::array<rex::u8, 8> input = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
  for (const auto& [endian, expected] :
       {std::pair{Endian::kNone,
                  std::array<rex::u8, 8>{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77}},
        std::pair{Endian::k8in16,
                  std::array<rex::u8, 8>{0x11, 0x00, 0x33, 0x22, 0x55, 0x44, 0x77, 0x66}},
        std::pair{Endian::k8in32,
                  std::array<rex::u8, 8>{0x33, 0x22, 0x11, 0x00, 0x77, 0x66, 0x55, 0x44}},
        std::pair{Endian::k16in32,
                  std::array<rex::u8, 8>{0x22, 0x33, 0x00, 0x11, 0x66, 0x77, 0x44, 0x55}}}) {
    CAPTURE(std::to_underlying(endian));
    std::array<rex::u8, 32> output;
    output.fill(0xCD);
    rex::xenos::CopySwapBlock(endian, output.data(), input.data(), input.size());
    CHECK(std::equal(expected.begin(), expected.end(), output.begin()));
    CHECK(std::all_of(output.begin() + 8, output.end(), [](rex::u8 byte) { return byte == 0xCD; }));
  }
}
