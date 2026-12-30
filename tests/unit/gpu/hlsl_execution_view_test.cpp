/**
 * @file        tests/unit/gpu/hlsl_execution_view_test.cpp
 * @brief       Translated texture fetches from views that are built from console memory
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
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/console_records.h"
#include "gpu/console_view.h"
#include "gpu/hlsl_execution.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleLevel;
using rex::test::ConsoleRecords;
using rex::test::ConsoleTexture;
using rex::test::Float4;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::HLSLTexture;
using rex::xenos::Endian;
using rex::xenos::TextureFormat;
using rex::xenos::ucode::FetchOpcode;
using shader_test::Exec;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::TexFetchFields;

/** Point fetches of single texels from textures in console memory, for one translated shader. */
class TexelFetches {
 public:
  /**
   * Adds a texture.
   *
   * @return The index of the texture.
   */
  u32 AddTexture(const ConsoleTexture& texture, std::span<const u8> base,
                 std::span<const u8> mips) {
    const u32 index = static_cast<u32>(textures_.size());
    textures_.push_back(texture);
    views_.push_back(rex::test::MakeConsoleView(index, texture, base, mips));
    return index;
  }

  /** Adds the fetch of a texel, with the four components as unsigned numbers. */
  void Add(u32 index, u32 level, u32 x, u32 y, bool is_integer) {
    constexpr u32 kIdentitySwizzle = 0xD10;
    const ConsoleTexture& texture = textures_[index];
    const auto get_coordinate = [level](u32 texel, u32 size) {
      return (static_cast<f32>(texel) + 0.5f) / static_cast<f32>(std::max(size >> level, u32{1}));
    };
    HLSLStageDraw& draw = draws_.emplace_back();
    draw.constants = {
        Float4{get_coordinate(x, texture.width), get_coordinate(y, texture.height), 0.0f, 0.0f},
        Float4{static_cast<f32>(level), 0.0f, 0.0f, 0.0f}};
    // Pages 1 and 2 stand for the addresses, clamp mode 2 for both axes.
    draw.fetch_constant = {
        2 << 10 | 2 << 13 | (texture.pitch / 32) << 22 | static_cast<u32>(texture.is_tiled) << 31,
        static_cast<u32>(texture.format) | static_cast<u32>(texture.endian) << 6 | 1 << 12,
        (texture.width - 1) | (texture.height - 1) << 13,
        kIdentitySwizzle | static_cast<u32>(is_integer),
        texture.highest_level << 6,
        1 << 9 | static_cast<u32>(texture.has_packed_levels) << 11 | 2 << 12};
    draw.texture = index;
  }

  /** Runs the fetches in a pixel shader that reads the mip level from the LOD register. */
  std::vector<Bits4> Run() {
    Program program;
    program.AddBody(rex::test::MakeMove(0, false, 0, false));
    program.AddBody(rex::test::MakeMove(1, false, 1, false));
    TexFetchFields set_lod;
    set_lod.opcode = static_cast<u32>(FetchOpcode::kSetTextureLOD);
    set_lod.source = 1;
    program.AddBody(set_lod);
    TexFetchFields fetch;
    fetch.destination = 2;
    fetch.computed_lod = false;
    fetch.register_lod = true;
    program.AddBody(fetch);
    program.AddBody(rex::test::MakeMove(0, true, 2, true));
    program.Add(Exec(0, 5, Sequence({false, false, true, true, false}), true));
    HLSLStageRunner runner(true);
    runner.SetTextures(std::move(views_));
    return runner.RunPixel(program, draws_);
  }

 private:
  std::vector<ConsoleTexture> textures_;
  std::vector<HLSLTexture> views_;
  std::vector<HLSLStageDraw> draws_;
};

/** Memory whose dword n holds the float `first` + n. */
std::vector<u8> MakeCountingMemory(size_t size, u32 first) {
  std::vector<f32> values(size / sizeof(f32));
  for (size_t i = 0; i < values.size(); ++i) {
    values[i] = static_cast<f32>(first + i);
  }
  std::vector<u8> memory(values.size() * sizeof(f32));
  std::memcpy(memory.data(), values.data(), memory.size());
  return memory;
}

/** Checks the result columns of the records, the last four of each. */
void CheckRecords(const ConsoleRecords& records, std::span<const Bits4> results) {
  REQUIRE(results.size() == records.count);
  size_t matched = 0;
  std::string report;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const bool is_equal = std::ranges::equal(record.last(4), results[i]);
    matched += is_equal;
    if (!is_equal && report.size() < 2048) {
      report += std::format("record {}:", i);
      for (const u32 word : record) {
        report += std::format(" {:08X}", word);
      }
      report += std::format(" shader {:08X} {:08X} {:08X} {:08X}\n", results[i][0], results[i][1],
                            results[i][2], results[i][3]);
    }
  }
  INFO(report);
  CHECK(records.count != 0);
  CHECK(matched == records.count);
}

}  // namespace

REX_TEST_CASE("T-ENDIAN a translated fetch reads each texel size in each endian mode",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("T-ENDIAN.txt");
  REQUIRE(records.columns == "format,endian,texel_x,texel_y,x,y,z,w");
  constexpr u32 kRowAlignment = 256;
  std::map<std::array<u32, 2>, u32> textures;
  TexelFetches fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const auto format = static_cast<TextureFormat>(record[0]);
    const auto [entry, is_new] = textures.try_emplace({record[0], record[1]});
    if (is_new) {
      ConsoleTexture texture;
      texture.format = format;
      texture.endian = static_cast<Endian>(record[1]);
      texture.width = 32;
      texture.height = 4;
      texture.pitch = std::max(
          u32{32}, kRowAlignment * 8 / rex::xenos::FormatInfo::Get(format)->bits_per_pixel);
      std::vector<u8> memory(texture.GetLayout().base.array_layer_stride_bytes);
      for (size_t byte = 0; byte < memory.size(); ++byte) {
        memory[byte] = static_cast<u8>(byte);
      }
      entry->second = fetches.AddTexture(texture, memory, {});
    }
    const bool is_integer =
        format != TextureFormat::k_32_FLOAT && format != TextureFormat::k_32_AS_8;
    fetches.Add(entry->second, 0, record[2], record[3], is_integer);
  }
  CheckRecords(records, fetches.Run());
}

REX_TEST_CASE(
    "T-TAIL2X1 and T-TAILBASE a translated fetch reads the packed mip levels of tiled and linear "
    "textures",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("T-TAIL2X1.txt");
  REQUIRE(records.columns == "bytes,tiled,width,height,level,texel_x,texel_y,x,y,z,w");
  constexpr u32 kFirstBaseValue = 8388608;
  std::map<std::array<u32, 4>, u32> textures;
  TexelFetches fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const auto [entry, is_new] = textures.try_emplace({record[0], record[1], record[2], record[3]});
    if (is_new) {
      ConsoleTexture texture;
      texture.format =
          record[0] == 4 ? TextureFormat::k_32_FLOAT : TextureFormat::k_32_32_32_32_FLOAT;
      texture.is_tiled = record[1] != 0;
      texture.width = record[2];
      texture.height = record[3];
      const u32 pitch_alignment = record[1] != 0 || record[0] == 16 ? 32 : 64;
      texture.pitch = (texture.width + pitch_alignment - 1) / pitch_alignment * pitch_alignment;
      texture.highest_level =
          static_cast<u32>(std::bit_width(std::max(texture.width, texture.height))) - 1;
      texture.has_packed_levels = true;
      const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
      // The tail of a tiled texture takes a whole tile of 32 by 32 texels.
      const size_t mip_size = size_t{layout.mips_total_extent_bytes} + size_t{32} * 32 * record[0];
      entry->second = fetches.AddTexture(
          texture, MakeCountingMemory(layout.base.array_layer_stride_bytes, kFirstBaseValue),
          MakeCountingMemory(mip_size, 0));
    }
    fetches.Add(entry->second, record[4], record[5], record[6], false);
  }
  CheckRecords(records, fetches.Run());
}

REX_TEST_CASE("A translated fetch reads every second row of a linear interlaced texture",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  // Each byte holds the number of its row of 256 bytes.
  constexpr u32 kSize = 8;
  constexpr u32 kRowBytes = 256;
  TexelFetches fetches;
  for (const TextureFormat format :
       {TextureFormat::k_8_INTERLACED, TextureFormat::k_32_AS_8_INTERLACED}) {
    ConsoleTexture texture;
    texture.format = format;
    texture.width = kSize;
    texture.height = kSize;
    texture.pitch = kRowBytes;
    std::vector<u8> memory(texture.GetLayout().base.array_layer_stride_bytes);
    for (size_t byte = 0; byte < memory.size(); ++byte) {
      memory[byte] = static_cast<u8>(byte / kRowBytes);
    }
    const u32 index = fetches.AddTexture(texture, memory, {});
    for (u32 y = 0; y < kSize; ++y) {
      fetches.Add(index, 0, y, y, true);
    }
  }
  const std::vector<Bits4> results = fetches.Run();
  REQUIRE(results.size() == size_t{2} * kSize);
  for (u32 i = 0; i < results.size(); ++i) {
    CAPTURE(i);
    CHECK(results[i][0] == std::bit_cast<u32>(static_cast<f32>(i % kSize * 2)));
  }
}

REX_TEST_CASE("A translated fetch reads each block of a mip chain that is no power of two",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  // Every block holds one alpha, which is the number of the block.
  constexpr u32 kBlockBytes = 8;
  constexpr u32 kBlockBytesLog2 = 3;
  constexpr u32 kBlockTexels = 4;
  TexelFetches fetches;
  std::vector<u32> expected;
  for (u32 form = 0; form < 4; ++form) {
    ConsoleTexture texture;
    texture.format = TextureFormat::k_DXT5A;
    texture.endian = Endian::k8in16;
    texture.width = 20;
    texture.height = 12;
    texture.pitch = 128;
    texture.highest_level = 4;
    texture.is_tiled = (form & 1) != 0;
    texture.has_packed_levels = (form & 2) != 0;
    const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
    constexpr size_t kTileBytes = size_t{32} * 32 * kBlockBytes;
    std::vector<u8> base(layout.base.array_layer_stride_bytes);
    std::vector<u8> mips(layout.mips_total_extent_bytes + kTileBytes);
    std::vector<std::array<u32, 3>> texels;
    u32 number = 0;
    for (u32 level = 0; level <= texture.highest_level; ++level) {
      const ConsoleLevel place = rex::test::FindConsoleLevel(texture, layout, level);
      std::vector<u8>& memory = place.is_in_base ? base : mips;
      const u32 width = std::max(texture.width >> level, u32{1});
      const u32 height = std::max(texture.height >> level, u32{1});
      for (u32 y = 0; y < height; y += kBlockTexels) {
        for (u32 x = 0; x < width; x += kBlockTexels) {
          const u32 block_x = place.x + x / kBlockTexels;
          const u32 block_y = place.y + y / kBlockTexels;
          const size_t offset =
              texture.is_tiled
                  ? static_cast<size_t>(rex::xenos::GetTiledOffset2D(
                        static_cast<rex::i32>(block_x), static_cast<rex::i32>(block_y),
                        place.row_pitch_bytes / kBlockBytes, kBlockBytesLog2))
                  : size_t{block_y} * place.row_pitch_bytes + size_t{block_x} * kBlockBytes;
          // Alpha 0 is the first byte of the block after the swap.
          memory[place.offset + offset + 1] = static_cast<u8>(++number);
          expected.push_back(number);
          texels.push_back({level, x, y});
        }
      }
    }
    const u32 index = fetches.AddTexture(texture, base, mips);
    for (const auto& [level, x, y] : texels) {
      fetches.Add(index, level, x, y, false);
    }
  }
  const std::vector<Bits4> results = fetches.Run();
  REQUIRE(results.size() == expected.size());
  for (size_t i = 0; i < results.size(); ++i) {
    CAPTURE(i);
    CHECK(static_cast<u32>(std::lround(std::bit_cast<f32>(results[i][0]) * 255.0f)) == expected[i]);
  }
}
