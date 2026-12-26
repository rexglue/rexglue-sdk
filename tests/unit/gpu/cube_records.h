/**
 * @file        tests/unit/gpu/cube_records.h
 * @brief       Reads the T-CUBEOFFSETZ and T-CUBEREGGRAD console fixtures, fetches of cube maps.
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
#include <vector>

#include <rex/types.h>

#include "console_records.h"

namespace rex::test {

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
