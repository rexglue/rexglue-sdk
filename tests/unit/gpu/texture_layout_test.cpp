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
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <rex/math.h>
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

REX_TEST_CASE("Only a base map keeps the base level below the first mip level", "[gpu][texture]") {
  rex::xenos::TextureFetch fetch = MakePackedFetch(64, 64, 0x10, 0x20, false);
  fetch.mip_min_level = 2;
  for (const rex::xenos::TextureFilter filter :
       {rex::xenos::TextureFilter::kPoint, rex::xenos::TextureFilter::kLinear,
        rex::xenos::TextureFilter::kBaseMap}) {
    CAPTURE(static_cast<rex::u32>(filter));
    fetch.mip_filter = filter;
    const FetchSubresources sub = GetFetchSubresources(fetch);
    CHECK(sub.base_page == (filter == rex::xenos::TextureFilter::kBaseMap ? 0x10u : 0u));
    CHECK(sub.mip_page == 0x20);
    CHECK(sub.mip_min_level == 2);
  }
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

namespace {

/** The end of the highest block of a region of a tiled 3D level, from its address. */
rex::u32 GetTiledEnd3D(rex::u32 width, rex::u32 height, rex::u32 depth, rex::u32 pitch,
                       rex::u32 stored_height, rex::u32 bytes_per_block_log2) {
  rex::u32 end = 0;
  for (rex::u32 z = 0; z < depth; ++z) {
    for (rex::u32 y = 0; y < height; ++y) {
      for (rex::u32 x = 0; x < width; ++x) {
        const rex::i32 offset = rex::xenos::GetTiledOffset3D(
            static_cast<rex::i32>(x), static_cast<rex::i32>(y), static_cast<rex::i32>(z), pitch,
            stored_height, bytes_per_block_log2);
        end = std::max(end, static_cast<rex::u32>(offset) + (1u << bytes_per_block_log2));
      }
    }
  }
  return end;
}

}  // namespace

REX_TEST_CASE("The extent of a tiled volume level reaches its highest block at the stored height",
              "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Size {
    rex::u32 width, height, depth, max_level;
  };
  /** The bytes that the bound of a region can be past its last tile. */
  constexpr rex::u32 kBankSwizzleBytes = 0x880;
  size_t levels = 0;
  // Levels whose stored height holds more rows than the level, in more than one tile of depth.
  size_t padded_levels = 0;
  for (const Size& size :
       {Size{40, 300, 64, 8}, Size{129, 129, 32, 7}, Size{65, 33, 9, 6}, Size{4, 4, 65, 6}}) {
    for (const TextureFormat format :
         {TextureFormat::k_8, TextureFormat::k_8_8_8_8, TextureFormat::k_16_16_16_16,
          TextureFormat::k_DXT1, TextureFormat::k_DXT4_5}) {
      for (const bool is_packed : {false, true}) {
        CAPTURE(size.width, size.height, size.depth, std::to_underlying(format), is_packed);
        const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
            rex::xenos::DataDimension::k3D, (size.width + 31) >> 5, size.width, size.height,
            size.depth, false, true, format, is_packed, true, size.max_level);
        const rex::u32 bytes_per_block = rex::xenos::FormatInfo::Get(format)->GetBytesPerBlock();
        const rex::u32 bytes_per_block_log2 =
            static_cast<rex::u32>(std::countr_zero(bytes_per_block));
        // Iteration 0 is the base, then the mip levels. A tail packed from level 0 is mip 0.
        const rex::u32 last_level =
            layout.packed_level == 0 ? 1 : std::min(layout.max_level, layout.packed_level);
        for (rex::u32 i = 0; i <= last_level; ++i) {
          const bool is_base = i == 0;
          const rex::u32 level = layout.packed_level == 0 ? 0 : i;
          CAPTURE(is_base, level);
          const rex::xenos::GuestTextureLayout::Level& stored =
              is_base ? layout.base : layout.mips[level];
          const rex::u32 pitch = stored.row_pitch_bytes / bytes_per_block;
          const rex::u32 end =
              GetTiledEnd3D(stored.x_extent_blocks, stored.y_extent_blocks, stored.z_extent, pitch,
                            stored.z_layer_stride_block_rows, bytes_per_block_log2);
          const rex::u32 tiles_end = GetTiledEnd3D(
              rex::AlignUp(stored.x_extent_blocks, rex::xenos::kTextureTileWidthHeight),
              rex::AlignUp(stored.y_extent_blocks, rex::xenos::kTextureTileWidthHeight),
              rex::AlignUp(stored.z_extent, rex::xenos::kTextureTileDepth), pitch,
              stored.z_layer_stride_block_rows, bytes_per_block_log2);
          CHECK(stored.array_layer_data_extent_bytes >= end);
          CHECK(stored.array_layer_data_extent_bytes <= tiles_end + kBankSwizzleBytes);
          ++levels;
          padded_levels +=
              stored.z_extent > rex::xenos::kTextureTileDepth &&
              stored.z_layer_stride_block_rows >
                  rex::AlignUp(stored.y_extent_blocks, rex::xenos::kTextureTileWidthHeight);
        }
      }
    }
  }
  CHECK(levels > 100);
  CHECK(padded_levels != 0);
}

REX_TEST_CASE("The row copy of a tiled texture reads the block at each tiled offset",
              "[gpu][texture]") {
  constexpr rex::u32 kRows = 40;
  constexpr rex::u32 kRowHeight = 64;
  for (rex::u32 log2 = 0; log2 <= 4; ++log2) {
    const rex::u32 block_bytes = 1u << log2;
    for (const rex::u32 pitch : {32u, 96u, 128u}) {
      for (const rex::i32 z : {-1, 0, 1, 3, 4, 7}) {
        const auto get_offset = [&](rex::u32 x, rex::i32 y) -> rex::i64 {
          const auto block = static_cast<rex::i32>(x);
          return z < 0 ? rex::xenos::GetTiledOffset2D(block, y, pitch, log2)
                       : rex::xenos::GetTiledOffset3D(block, y, z, pitch, kRowHeight, log2);
        };
        rex::i64 last = 0;
        for (rex::i32 y = 0; y < static_cast<rex::i32>(kRows); ++y) {
          for (rex::u32 x = 0; x < pitch; ++x) {
            last = std::max(last, get_offset(x, y));
          }
        }
        std::vector<std::byte> memory(static_cast<size_t>(last) + block_bytes);
        for (size_t i = 0; i < memory.size(); ++i) {
          memory[i] = static_cast<std::byte>(i * 31 + i / 251);
        }
        // The second size ends inside a run of blocks.
        for (const size_t size : {memory.size(), memory.size() / 2 + block_bytes}) {
          const std::span<const std::byte> readable = std::span(memory).first(size);
          size_t wrong_rows = 0;
          for (rex::i32 y = 0; y < static_cast<rex::i32>(kRows); ++y) {
            for (const rex::u32 first : {0u, 1u, 5u, 13u, 31u}) {
              for (const rex::u32 count : {1u, 7u, pitch - first}) {
                std::vector<rex::u8> expected(size_t{count} * block_bytes, 0xCD);
                std::vector<rex::u8> actual = expected;
                for (rex::u32 x = 0; x < count; ++x) {
                  const rex::i64 offset = get_offset(first + x, y);
                  if (static_cast<size_t>(offset) + block_bytes <= readable.size()) {
                    std::memcpy(&expected[size_t{x} * block_bytes],
                                &readable[static_cast<size_t>(offset)], block_bytes);
                  }
                }
                rex::xenos::CopyTiledRow(readable, first, count, log2, actual.data(),
                                         [&](rex::u32 x) { return get_offset(x, y); });
                wrong_rows += actual != expected;
              }
            }
          }
          CAPTURE(block_bytes, pitch, z, size);
          CHECK(wrong_rows == 0);
        }
      }
    }
  }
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
