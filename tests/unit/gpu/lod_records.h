/**
 * @file        tests/unit/gpu/lod_records.h
 * @brief       Reads the T-LOD console fixtures, fetches of textures with mip levels, and the
 *              T-CUBEOFFSETZ and T-CUBEREGGRAD fixtures, fetches of cube maps.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "console_records.h"
#include "xenos/shader/texture_format_row.h"

namespace rex::test {

/** One 2D texture of the T-LOD fixtures. */
struct LODTexture {
  u32 format = 0;
  u32 width = 0;
  u32 height = 0;
  /** The 32 bit words of a texel, 1, 2 or 4. */
  u32 texel_words = 0;
  /** The stored words of each mip level, row by row. */
  std::vector<std::vector<u32>> levels;

  u32 GetWidth(u32 level) const { return std::max(width >> level, u32{1}); }
  u32 GetHeight(u32 level) const { return std::max(height >> level, u32{1}); }
};

/** One getWeights, tfetch or getCompTexLOD. */
struct LODFetch {
  /** The index of the texture in ReadLODTextures. */
  u32 texture = 0;
  std::array<u32, 6> constant = {};
  /** True for getWeights. */
  bool is_weights = false;
  /** True for getCompTexLOD, with the level in component x of the result. */
  bool is_computed_level = false;
  /** True for the instructions that read three coordinates. */
  bool is_3d = false;
  bool is_unnormalized = false;
  bool has_computed_lod = false;
  bool has_register_lod = false;
  /** The magnification, the minification, the mip and the anisotropy filter. */
  std::array<u32, 4> filters = {};
  /** The magnification and the minification filter across layers. */
  std::array<u32, 2> volume_filters = {};
  /** The offsets of x to z in halves of a texel, in two's complement. */
  std::array<u32, 3> offset = {};
  /** The LOD bias in 16ths, in two's complement. */
  u32 lod_bias = 0;
  /** The float32 bits of the coordinates. */
  std::array<u32, 3> coordinate = {};
  /** The float32 bits of the value of setTexLOD. */
  u32 register_lod = 0;
  /** The float32 bits of the register gradients. */
  std::array<u32, 3> horizontal = {};
  std::array<u32, 3> vertical = {};
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};
};

/**
 * Reads the textures of the fixtures of an issue.
 *
 * @param issue T-LOD or T-LODCHAIN.
 */
inline std::vector<LODTexture> ReadLODTextures(std::string_view issue) {
  const ConsoleRecords records = ReadConsoleRecords(std::string(issue) + ".textures.txt");
  REQUIRE(records.columns == "texture,format,width,height,level,kind,word");
  const ConsoleRecords texels = ReadConsoleRecords(std::string(issue) + ".texels.txt");
  std::vector<LODTexture> textures;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[4] == 0) {
      REQUIRE(record[0] == textures.size());
      LODTexture& texture = textures.emplace_back();
      texture.format = record[1];
      texture.width = record[2];
      texture.height = record[3];
      for (const auto& channel : gpu::fetch::kTextureFormatRows[texture.format].components) {
        texture.texel_words = std::max<u32>(texture.texel_words, channel.word + 1);
      }
    }
    LODTexture& texture = textures.back();
    REQUIRE(record[4] == texture.levels.size());
    const u32 width = texture.GetWidth(record[4]);
    const size_t count = size_t{width} * texture.GetHeight(record[4]) * texture.texel_words;
    std::vector<u32>& words = texture.levels.emplace_back(count, record[6]);
    if (record[5] == 0) {
      REQUIRE(record[6] + count <= texels.words.size());
      std::copy_n(texels.words.begin() + record[6], count, words.begin());
    } else if (record[5] == 2) {
      const u32 column = record[6] & 0xFFFF;
      const u32 row = record[6] >> 16;
      const bool has_row = row != 0xFFFF;
      for (size_t texel = 0; texel < count; ++texel) {
        words[texel] = texel % width == column ? (has_row ? 0x00FF00FF : 0xFFFFFFFF) : 0;
        if (has_row && texel / width == row) {
          words[texel] |= 0xFF00FF00;
        }
      }
    }
  }
  return textures;
}

/** Reads the fetches of a fixture of T-LOD or of T-LODCHAIN. */
inline std::vector<LODFetch> ReadLODFetches(std::string_view name) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns ==
          "texture,fetch0,fetch3,fetch4,fetch5,instruction,u,v,lod,h_x,h_y,v_x,v_y,x,y,z,w");
  const std::vector<LODTexture> textures = ReadLODTextures(records.issue);
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[0] < textures.size());
    const LODTexture& texture = textures[record[0]];
    const u32 instruction = record[5];
    const auto get_signed = [instruction](u32 offset, u32 width) {
      return static_cast<u32>(static_cast<i32>(instruction << (32 - offset - width)) >>
                              (32 - width));
    };
    LODFetch& fetch = fetches.emplace_back();
    fetch.texture = record[0];
    // Any base address, which makes mip level 0 readable.
    fetch.constant = {record[1],
                      texture.format | 1 << 12,
                      (texture.width - 1) | (texture.height - 1) << 13,
                      record[2],
                      record[3],
                      record[4]};
    fetch.is_weights = (instruction & 1) != 0;
    fetch.is_unnormalized = ((instruction >> 2) & 1) != 0;
    fetch.has_computed_lod = ((instruction >> 3) & 1) != 0;
    fetch.has_register_lod = ((instruction >> 4) & 1) != 0;
    fetch.filters = {(instruction >> 5) & 3, (instruction >> 7) & 3, (instruction >> 9) & 3,
                     (instruction >> 11) & 7};
    fetch.offset = {get_signed(14, 5), get_signed(19, 5)};
    fetch.lod_bias = get_signed(24, 7);
    fetch.coordinate = {record[6], record[7]};
    fetch.register_lod = record[8];
    fetch.horizontal = {record[9], record[10]};
    fetch.vertical = {record[11], record[12]};
    std::copy_n(record.begin() + 13, 4, fetch.result.begin());
  }
  return fetches;
}

/**
 * Reads the textures of T-BASEMAP, a 16 x 16 one of 8_8_8_8 and a 256 x 256 one of 16_16 whose
 * level l holds 4096 l in x and 16 l in y in every texel.
 */
inline std::vector<LODTexture> ReadBaseMapTextures() {
  const ConsoleRecords texels = ReadConsoleRecords("T-BASEMAP.texels.txt");
  REQUIRE(texels.columns == "word");
  std::vector<LODTexture> textures(2);
  textures[0] = {static_cast<u32>(xenos::TextureFormat::k_8_8_8_8), 16, 16, 1, {}};
  size_t first = 0;
  for (u32 level = 0; level < 5; ++level) {
    const size_t count = size_t{textures[0].GetWidth(level)} * textures[0].GetHeight(level);
    REQUIRE(first + count <= texels.words.size());
    const auto begin = texels.words.begin() + static_cast<std::ptrdiff_t>(first);
    textures[0].levels.emplace_back(begin, begin + static_cast<std::ptrdiff_t>(count));
    first += count;
  }
  REQUIRE(first == texels.words.size());
  textures[1] = {static_cast<u32>(xenos::TextureFormat::k_16_16), 256, 256, 1, {}};
  for (u32 level = 0; level < 9; ++level) {
    const size_t count = size_t{textures[1].GetWidth(level)} * textures[1].GetHeight(level);
    textures[1].levels.emplace_back(count, 4096 * level | 16 * level << 16);
  }
  return textures;
}

/** Reads the fetches of T-BASEMAP, whose textures are those of ReadBaseMapTextures. */
inline std::vector<LODFetch> ReadBaseMapFetches() {
  const ConsoleRecords records = ReadConsoleRecords("T-BASEMAP.txt");
  REQUIRE(records.columns == "texture,mag,min,mip,lowest,highest,u,v,lod,x,y,z,w");
  const std::vector<LODTexture> textures = ReadBaseMapTextures();
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[0] < textures.size());
    const LODTexture& texture = textures[record[0]];
    LODFetch& fetch = fetches.emplace_back();
    fetch.texture = record[0];
    // Clamp to the edge, the identity swizzle and any base and mip address.
    fetch.constant = {2 << 10 | 2 << 13,
                      texture.format | 1 << 12,
                      (texture.width - 1) | (texture.height - 1) << 13,
                      0xD10,
                      record[4] << 2 | record[5] << 6,
                      1 << 9 | 2 << 12};
    fetch.has_register_lod = true;
    fetch.filters = {record[1], record[2], record[3], 0};
    fetch.coordinate = {record[6], record[7]};
    fetch.register_lod = record[8];
    std::copy_n(record.begin() + 9, 4, fetch.result.begin());
  }
  return fetches;
}

/** The faces of a cube map. */
inline constexpr u32 kCubeFaceCount = 6;
/** The face size of the cube map of T-CUBEOFFSETZ in texels, and the offset of its values. */
inline constexpr u32 kCubeZOffsetSize = 8;
inline constexpr u32 kCubeZOffsetValue = 16;
/** The face size and the level count of the cube map of T-CUBEREGGRAD. */
inline constexpr u32 kCubeGradientSize = 64;
inline constexpr u32 kCubeGradientLevelCount = 7;

/**
 * The 8_8_8_8 word of a texel of the cube maps of T-CUBEEDGE, x in the lowest byte.
 *
 * @param size The face size in texels.
 * @param offset The value of column and row 0.
 */
inline u32 GetCubeEdgeTexel(u32 face, u32 column, u32 row, u32 size, u32 offset) {
  return (40 * face + 20) | (256 / size * column + offset) << 8 |
         (256 / size * row + offset) << 16 | u32{255} << 24;
}

/** One point fetch of T-CUBEOFFSETZ. */
struct CubeZOffsetRecord {
  /** The z offset field of the instruction, a signed number. */
  u32 offset_z = 0;
  /** The float32 bits of the face coordinates s, t and face. */
  std::array<u32, 3> coordinate = {};
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};
};

/** One record of T-CUBEREGGRAD, a fetch or a getCompTexLOD with register gradients. */
struct CubeGradientRecord {
  /** True for getCompTexLOD, whose level the console returns in every component. */
  bool is_computed_level = false;
  /** True for the linear filter in a level. */
  bool is_linear = false;
  /** True for the linear filter between levels. */
  bool is_mip_linear = false;
  /** The clamp mode of x and y. */
  u32 clamp_mode = 0;
  /** The float32 bits of the face coordinates s, t and face. */
  std::array<u32, 3> coordinate = {};
  /** The float32 bits of the register gradients. */
  std::array<u32, 3> horizontal = {};
  std::array<u32, 3> vertical = {};
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};
};

/** Reads T-CUBEOFFSETZ, in file order. */
inline std::vector<CubeZOffsetRecord> ReadCubeZOffsetRecords() {
  const ConsoleRecords file = ReadConsoleRecords("T-CUBEOFFSETZ.txt");
  REQUIRE(file.columns == "offset_z,s,t,face,x,y,z,w");
  std::vector<CubeZOffsetRecord> records(file.count);
  for (size_t i = 0; i < file.count; ++i) {
    const std::span<const u32> words = file.GetRecord(i);
    records[i].offset_z = words[0];
    std::copy_n(words.begin() + 1, 3, records[i].coordinate.begin());
    std::copy_n(words.begin() + 4, 4, records[i].result.begin());
  }
  return records;
}

/** Reads T-CUBEREGGRAD, in file order. */
inline std::vector<CubeGradientRecord> ReadCubeGradientRecords() {
  const ConsoleRecords file = ReadConsoleRecords("T-CUBEREGGRAD.txt");
  REQUIRE(file.columns == "op,linear,mip_linear,mode,s,t,face,h_x,h_y,h_z,v_x,v_y,v_z,x,y,z,w");
  std::vector<CubeGradientRecord> records(file.count);
  for (size_t i = 0; i < file.count; ++i) {
    const std::span<const u32> words = file.GetRecord(i);
    CubeGradientRecord& record = records[i];
    REQUIRE(words[0] < 2);
    record.is_computed_level = words[0] != 0;
    record.is_linear = words[1] != 0;
    record.is_mip_linear = words[2] != 0;
    record.clamp_mode = words[3];
    std::copy_n(words.begin() + 4, 3, record.coordinate.begin());
    std::copy_n(words.begin() + 7, 3, record.horizontal.begin());
    std::copy_n(words.begin() + 10, 3, record.vertical.begin());
    std::copy_n(words.begin() + 13, 4, record.result.begin());
  }
  return records;
}

/**
 * Reads the 8_8_8_8 texels of the cube map of T-CUBEREGGRAD.
 *
 * @return The words of each level, face by face and row by row. The file holds no texel of levels 0
 *     and 1, which no record reads, so they are 0.
 */
inline std::vector<std::vector<u32>> ReadCubeGradientLevels() {
  constexpr u32 kFirstLevel = 2;
  const ConsoleRecords file = ReadConsoleRecords("T-CUBEREGGRAD.texels.txt");
  REQUIRE(file.columns == "word");
  std::vector<std::vector<u32>> levels(kCubeGradientLevelCount);
  size_t first = 0;
  for (u32 level = 0; level < kCubeGradientLevelCount; ++level) {
    const size_t size = kCubeGradientSize >> level;
    const size_t count = size * size * kCubeFaceCount;
    if (level < kFirstLevel) {
      levels[level].assign(count, 0);
      continue;
    }
    REQUIRE(first + count <= file.words.size());
    const auto start = file.words.begin() + static_cast<std::ptrdiff_t>(first);
    levels[level].assign(start, start + static_cast<std::ptrdiff_t>(count));
    first += count;
  }
  REQUIRE(first == file.words.size());
  return levels;
}

}  // namespace rex::test
