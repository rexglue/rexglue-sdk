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
#include <cstddef>
#include <vector>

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
  // Row 8 is stored first in odd layer groups, at the start of the slab.
  CHECK(first == 0);
  CHECK(next == kSlabBytes);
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
              "[gpu][texture]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(16, 16, 0x10, 0, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_min_level == 0);
  CHECK(sub.mip_max_level == 4);
}

REX_TEST_CASE("A packed level 0 takes its mips from the base address over a mip address",
              "[gpu][texture]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(32, 8, 0x10, 0x20, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_max_level == 5);
}

REX_TEST_CASE("Mips of a texture without a packed level 0 stay at the mip address",
              "[gpu][texture]") {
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

REX_TEST_CASE("Linear mip rows align to 256 bytes or 32 texels, whichever holds more blocks",
              "[gpu][texture]") {
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(1) == 256);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(2) == 128);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(4) == 64);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(8) == 32);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(12) == 32);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(16) == 32);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(8, 4) == 32);
  CHECK(rex::xenos::GetTextureLinearRowAlignmentBlocks(16, 4) == 16);
}

REX_TEST_CASE("Linear 96 bpp mip rows are whole blocks", "[gpu][texture]") {
  const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
      rex::xenos::DataDimension::k2DOrStacked, 2, 64, 64, 1, false,
      rex::xenos::TextureFormat::k_32_32_32_FLOAT, false, true, 2);
  CHECK(layout.mips[1].row_pitch_bytes == 32 * 12);
  CHECK(layout.mips[2].row_pitch_bytes == 32 * 12);
  CHECK(layout.mips[1].row_pitch_bytes % 12 == 0);
}

REX_TEST_CASE("Linear compressed mip rows align to 32 blocks", "[gpu][texture]") {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k2DOrStacked, 1, 32, 32, 1,
                                        false, rex::xenos::TextureFormat::k_DXT4_5, false, true, 2);
  CHECK(layout.base.row_pitch_bytes == 16 * 16);
  CHECK(layout.mips[1].row_pitch_bytes == 32 * 16);
  CHECK(layout.mips[2].row_pitch_bytes == 32 * 16);
}

REX_TEST_CASE("Linear 8 bpp mip rows still align to 256 bytes", "[gpu][texture]") {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k2DOrStacked, 8, 256, 64, 1,
                                        false, rex::xenos::TextureFormat::k_8, false, true, 3);
  CHECK(layout.mips[1].row_pitch_bytes == 256);
  CHECK(layout.mips[3].row_pitch_bytes == 256);
}

namespace {

// Byte offset of a block in a tiled volume, written from XGAddress3DTiledOffset in the XDK's
// xgraphics.h, independent of GetTiledOffset3D.
rex::u64 ReferenceTiledOffset3DBytes(rex::u32 x, rex::u32 y, rex::u32 z, rex::u32 pitch,
                                     rex::u32 height, rex::u32 bytes_per_block_log2) {
  const rex::u64 pitch_tiles = ((pitch + 31) & ~31u) >> 5;
  const rex::u64 height_tiles_x2 = ((height + 31) & ~31u) >> 4;
  const rex::u64 macro = ((z >> 2) * height_tiles_x2 + (y >> 4)) * pitch_tiles + (x >> 5);
  const rex::u64 micro = static_cast<rex::u64>(((y & 6) << 2) + (x & 7)) << bytes_per_block_log2;
  const rex::u64 inner =
      (macro << (8 + bytes_per_block_log2)) + ((micro & ~rex::u64(15)) << 1) + (micro & 15) +
      (static_cast<rex::u64>(z & 3) << (6 + bytes_per_block_log2)) + ((y & 1) << 4);
  const rex::u64 bank = ((z >> 2) + (y >> 3)) & 1;
  return ((inner & ~rex::u64(511)) << 3) + ((inner & 448) << 2) + (inner & 63) + (bank << 11) +
         ((((bank << 1) + (x >> 3)) & 3) << 6);
}

}  // namespace

REX_TEST_CASE("Tiled 3D offsets match the XDK volume addressing", "[gpu][texture]") {
  rex::u32 mismatches = 0;
  for (rex::u32 bpb_log2 = 0; bpb_log2 <= 4; ++bpb_log2) {
    for (rex::u32 pitch : {32u, 64u, 96u}) {
      for (rex::u32 height : {32u, 64u}) {
        for (rex::u32 z = 0; z < 9; ++z) {
          for (rex::u32 y = 0; y < height; y += 3) {
            for (rex::u32 x = 0; x < pitch; x += 5) {
              if (static_cast<rex::u64>(rex::xenos::GetTiledOffset3D(
                      static_cast<rex::i32>(x), static_cast<rex::i32>(y), static_cast<rex::i32>(z),
                      pitch, height, bpb_log2)) !=
                  ReferenceTiledOffset3DBytes(x, y, z, pitch, height, bpb_log2)) {
                ++mismatches;
              }
            }
          }
        }
      }
    }
  }
  CHECK(mismatches == 0);
}

REX_TEST_CASE("Tiled 3D address bounds enclose exactly the blocks of a region", "[gpu][texture]") {
  constexpr rex::u32 kMaxBack = 9;
  rex::u32 checked = 0;
  rex::u32 mismatches = 0;
  for (rex::u32 bpb_log2 = 0; bpb_log2 <= 4; ++bpb_log2) {
    for (rex::u32 pitch : {32u, 64u, 96u, 160u}) {
      for (rex::u32 height : {32u, 64u}) {
        // Running maximum of the block ends over every box from the origin.
        std::vector<rex::u64> box_end(size_t(kMaxBack) * height * pitch);
        auto at = [&](rex::u32 x, rex::u32 y, rex::u32 z) -> rex::u64& {
          return box_end[(size_t(z) * height + y) * pitch + x];
        };
        for (rex::u32 z = 0; z < kMaxBack; ++z) {
          for (rex::u32 y = 0; y < height; ++y) {
            for (rex::u32 x = 0; x < pitch; ++x) {
              rex::u64 end = ReferenceTiledOffset3DBytes(x, y, z, pitch, height, bpb_log2) +
                             (rex::u64(1) << bpb_log2);
              if (x) {
                end = std::max(end, at(x - 1, y, z));
              }
              if (y) {
                end = std::max(end, at(x, y - 1, z));
              }
              if (z) {
                end = std::max(end, at(x, y, z - 1));
              }
              at(x, y, z) = end;
            }
          }
        }
        for (rex::u32 right = 1; right <= pitch; ++right) {
          for (rex::u32 bottom = 1; bottom <= height; bottom += 3) {
            for (rex::u32 back = 1; back <= kMaxBack; ++back) {
              const rex::u64 bound = rex::xenos::GetTiledAddressUpperBound3D(
                  right, bottom, back, pitch, height, bpb_log2);
              const rex::u64 expected = at(right - 1, bottom - 1, back - 1);
              if (bound != expected) {
                if (!mismatches) {
                  UNSCOPED_INFO("first mismatch: bpb_log2 "
                                << bpb_log2 << " pitch " << pitch << " height " << height
                                << " right " << right << " bottom " << bottom << " back " << back
                                << " bound " << bound << " expected " << expected);
                }
                ++mismatches;
              }
              ++checked;
            }
          }
        }
      }
    }
  }
  CHECK(checked > 0);
  CHECK(mismatches == 0);
}

REX_TEST_CASE("The tiled 3D lower bound is at or below every block from the region start",
              "[gpu][texture]") {
  constexpr rex::u32 kRegionPitch = 64;
  constexpr rex::u32 kRegionHeight = 64;
  rex::u32 violations = 0;
  for (rex::u32 bpb_log2 = 0; bpb_log2 <= 4; ++bpb_log2) {
    for (rex::u32 front = 0; front < 12; ++front) {
      for (rex::u32 top : {0u, 5u, 8u, 9u, 16u, 31u, 32u, 40u}) {
        for (rex::u32 left : {0u, 3u, 8u, 32u, 37u}) {
          rex::u64 min_start = UINT64_MAX;
          for (rex::u32 z = front; z < (front | 3) + 1; ++z) {
            for (rex::u32 y = top; y < kRegionHeight; ++y) {
              for (rex::u32 x = left; x < kRegionPitch; ++x) {
                min_start = std::min(
                    min_start,
                    ReferenceTiledOffset3DBytes(x, y, z, kRegionPitch, kRegionHeight, bpb_log2));
              }
            }
          }
          if (rex::xenos::GetTiledAddressLowerBound3D(left, top, front, kRegionPitch, kRegionHeight,
                                                      bpb_log2) > min_start) {
            if (!violations) {
              UNSCOPED_INFO("first violation: bpb_log2 " << bpb_log2 << " front " << front
                                                         << " top " << top << " left " << left);
            }
            ++violations;
          }
        }
      }
    }
  }
  CHECK(violations == 0);
}

REX_TEST_CASE("Mips of a 2D array advance by a multiple of 4 layers", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  constexpr rex::u32 kLevel1LayerBytes = 32 * 32 * 4;
  const rex::xenos::GuestTextureLayout array3 = rex::xenos::GetGuestTextureLayout(
      DataDimension::k2DOrStacked, 2, 64, 64, 3, true, TextureFormat::k_8_8_8_8, false, true, 2);
  CHECK(array3.mips[1].array_layer_stride_bytes == kLevel1LayerBytes);
  CHECK(array3.mip_offsets_bytes[1] == 0);
  CHECK(array3.mip_offsets_bytes[2] == 4 * kLevel1LayerBytes);
  const rex::xenos::GuestTextureLayout single = rex::xenos::GetGuestTextureLayout(
      DataDimension::k2DOrStacked, 2, 64, 64, 1, true, TextureFormat::k_8_8_8_8, false, true, 2);
  CHECK(single.mip_offsets_bytes[2] == kLevel1LayerBytes);
  const rex::xenos::GuestTextureLayout cube = rex::xenos::GetGuestTextureLayout(
      DataDimension::kCube, 2, 64, 64, 6, true, TextureFormat::k_8_8_8_8, false, true, 2);
  CHECK(cube.mip_offsets_bytes[2] == 6 * kLevel1LayerBytes);
}

REX_TEST_CASE("Volume mips halve the power of two depth", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  constexpr rex::u32 kLevel1SliceBytes = 32 * 32 * 4;
  const rex::xenos::GuestTextureLayout deep = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 2, 64, 64, 16, true, TextureFormat::k_8_8_8_8, false, true, 2);
  CHECK(deep.mips[1].array_layer_stride_bytes == 8 * kLevel1SliceBytes);
  CHECK(deep.mip_offsets_bytes[2] == 8 * kLevel1SliceBytes);
  const rex::xenos::GuestTextureLayout odd = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 2, 64, 64, 5, true, TextureFormat::k_8_8_8_8, false, true, 2);
  CHECK(odd.base.array_layer_stride_bytes == 8 * 64 * 64 * 4);
  CHECK(odd.mips[1].array_layer_stride_bytes == 4 * kLevel1SliceBytes);
}

REX_TEST_CASE("Packed volume levels below the tail base step along Z by their own level",
              "[gpu][texture]") {
  rex::u32 x = 0;
  rex::u32 y = 0;
  rex::u32 z = 0;
  // Tail base 1: the tail is 16x16x128, so level 6 is tail level 5 at Z 8.
  REQUIRE(rex::xenos::GetPackedMipOffset(32, 32, 256, rex::xenos::TextureFormat::k_8_8_8_8, 6, x, y,
                                         z));
  CHECK(x == 0);
  CHECK(y == 2);
  CHECK(z == 8);
  REQUIRE(rex::xenos::GetPackedMipOffset(32, 32, 256, rex::xenos::TextureFormat::k_8_8_8_8, 7, x, y,
                                         z));
  CHECK(y == 1);
  CHECK(z == 4);
}

REX_TEST_CASE("A packed level 0 strides layers by its power of two height and depth",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  const rex::xenos::GuestTextureLayout array = rex::xenos::GetGuestTextureLayout(
      DataDimension::k2DOrStacked, 1, 16, 72, 2, true, TextureFormat::k_8_8_8_8, true, true, 0);
  REQUIRE(array.packed_level == 0);
  CHECK(array.base.z_layer_stride_block_rows == 128);
  const rex::xenos::GuestTextureLayout volume = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 1, 16, 16, 9, true, TextureFormat::k_8_8_8_8, true, true, 0);
  REQUIRE(volume.packed_level == 0);
  CHECK(volume.base.array_layer_stride_bytes == 32 * 32 * 4 * 16);
}

REX_TEST_CASE("An unpacked level 0 strides layers by its own height and depth", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  const rex::xenos::GuestTextureLayout array = rex::xenos::GetGuestTextureLayout(
      DataDimension::k2DOrStacked, 1, 16, 72, 2, true, TextureFormat::k_8_8_8_8, false, true, 0);
  CHECK(array.base.z_layer_stride_block_rows == 96);
  const rex::xenos::GuestTextureLayout volume = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 1, 16, 16, 9, true, TextureFormat::k_8_8_8_8, false, true, 0);
  CHECK(volume.base.array_layer_stride_bytes == 32 * 32 * 4 * 12);
}

namespace {

// Brute force end of the tiled 3D blocks of a level, addressed as the loaders do.
rex::u64 TiledLevelDataEnd3D(const rex::xenos::GuestTextureLayout::Level& level,
                             rex::u32 bytes_per_block_log2) {
  const rex::u32 pitch = level.row_pitch_bytes >> bytes_per_block_log2;
  rex::u64 end = 0;
  for (rex::u32 z = 0; z < level.z_extent; ++z) {
    for (rex::u32 y = 0; y < level.y_extent_blocks; ++y) {
      for (rex::u32 x = 0; x < level.x_extent_blocks; ++x) {
        end = std::max(
            end, static_cast<rex::u64>(rex::xenos::GetTiledOffset3D(
                     static_cast<rex::i32>(x), static_cast<rex::i32>(y), static_cast<rex::i32>(z),
                     pitch, level.z_layer_stride_block_rows, bytes_per_block_log2)) +
                     (rex::u64(1) << bytes_per_block_log2));
      }
    }
  }
  return end;
}

}  // namespace

REX_TEST_CASE("Tiled 3D level extents cover the layer groups spaced by the stored height",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  // A tall packed level 0 strides by its power of two height.
  const rex::xenos::GuestTextureLayout tall = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 1, 8, 600, 8, true, TextureFormat::k_8_8_8_8, true, true, 0);
  REQUIRE(tall.packed_level == 0);
  REQUIRE(tall.base.z_layer_stride_block_rows == 1024);
  CHECK(tall.base.array_layer_data_extent_bytes == TiledLevelDataEnd3D(tall.base, 2));
  CHECK(tall.base.level_data_extent_bytes >= TiledLevelDataEnd3D(tall.base, 2));
  // A mip of a non-power-of-two height strides by the halved power of two height.
  const rex::xenos::GuestTextureLayout odd = rex::xenos::GetGuestTextureLayout(
      DataDimension::k3D, 2, 64, 65, 16, true, TextureFormat::k_8_8_8_8, false, true, 1);
  REQUIRE(odd.mips[1].z_layer_stride_block_rows == 64);
  CHECK(odd.base.array_layer_data_extent_bytes == TiledLevelDataEnd3D(odd.base, 2));
  CHECK(odd.mips[1].array_layer_data_extent_bytes == TiledLevelDataEnd3D(odd.mips[1], 2));
  CHECK(odd.mips_total_extent_bytes >= TiledLevelDataEnd3D(odd.mips[1], 2));
}

REX_TEST_CASE("The tail levels of a 2x1 texture go along X", "[gpu][texture]") {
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
