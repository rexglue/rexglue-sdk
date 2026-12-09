/**
 * @file        tests/gdfx_image.h
 * @brief       Builds a small GDFX disc image in memory
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>

namespace rex::test {

/** A file of a disc image, in the root folder. */
using GDFXFile = std::pair<std::string, std::vector<u8>>;

/**
 * Builds a GDFX image that holds files in its root folder.
 *
 * @param files The files, named without a folder.
 * @return The image bytes, with the volume descriptor at the first game offset.
 */
inline std::vector<u8> BuildGDFXImage(const std::vector<GDFXFile>& files) {
  constexpr u32 kSector = 0x800;
  constexpr u32 kVolumeSector = 32;
  constexpr u32 kRootSector = kVolumeSector + 1;
  constexpr std::string_view kMagic = "MICROSOFT*XBOX*MEDIA";
  constexpr u32 kEntryHeader = 14;

  std::vector<u32> offsets;
  u32 table_size = 0;
  for (const GDFXFile& file : files) {
    offsets.push_back(table_size);
    table_size += (kEntryHeader + static_cast<u32>(file.first.size()) + 3) & ~3u;
  }
  const u32 table_sectors = std::max<u32>(1, (table_size + kSector - 1) / kSector);
  u32 next_sector = kRootSector + table_sectors;

  std::vector<u8> image(static_cast<size_t>(next_sector) * kSector, 0);
  auto put32 = [&](size_t offset, u32 value) { std::memcpy(image.data() + offset, &value, 4); };
  auto put16 = [&](size_t offset, u16 value) { std::memcpy(image.data() + offset, &value, 2); };

  std::memcpy(image.data() + static_cast<size_t>(kVolumeSector) * kSector, kMagic.data(),
              kMagic.size());
  put32(static_cast<size_t>(kVolumeSector) * kSector + 20, kRootSector);
  put32(static_cast<size_t>(kVolumeSector) * kSector + 24, table_sectors * kSector);

  const size_t table = static_cast<size_t>(kRootSector) * kSector;
  for (size_t i = 0; i < files.size(); ++i) {
    const GDFXFile& file = files[i];
    const size_t entry = table + offsets[i];
    const u16 right = i + 1 < files.size() ? static_cast<u16>(offsets[i + 1] / 4) : u16{0};
    put16(entry, 0);
    put16(entry + 2, right);
    put32(entry + 4, next_sector);
    put32(entry + 8, static_cast<u32>(file.second.size()));
    image[entry + 12] = 0x80;
    image[entry + 13] = static_cast<u8>(file.first.size());
    std::memcpy(image.data() + entry + kEntryHeader, file.first.data(), file.first.size());

    const u32 sectors =
        std::max<u32>(1, (static_cast<u32>(file.second.size()) + kSector - 1) / kSector);
    image.resize(image.size() + static_cast<size_t>(sectors) * kSector, 0);
    std::memcpy(image.data() + static_cast<size_t>(next_sector) * kSector, file.second.data(),
                file.second.size());
    next_sector += sectors;
  }
  return image;
}

}  // namespace rex::test
