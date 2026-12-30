/**
 * @file        tests/unit/gpu/vertex_records.h
 * @brief       Reads the console fixtures of fixed point, packed and biased vertex fetches.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <array>
#include <compare>
#include <cstddef>
#include <span>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "console_records.h"
#include "microcode_builder.h"
#include "shadergen/shader_binding_layout.h"

namespace rex::test {

/** One vertex fetch instruction and the layout entry of the element it reads. */
struct VertexFetch {
  /** The format of the layout entry. */
  xenos::VertexFormat format = xenos::VertexFormat::k_32_32_32_32_FLOAT;
  /** The sign and integer flags of the instruction, and of the layout entry of a fixed format. */
  bool is_signed = false;
  bool is_integer = false;
  /** The byte order of the layout entry. */
  xenos::Endian128 endian = xenos::Endian128::k8in32;
  /** The format number in the instruction. Number 0 takes the format of the layout entry. */
  u32 format_number = 0;
  i32 exp_adjust = 0;
  u32 signed_rf_mode = 0;
  u32 destination_swizzle = shader_test::FetchSwizzle(0, 1, 2, 3);

  auto operator<=>(const VertexFetch&) const = default;
};

/** One vertex of a fetch and the console result for it. */
struct FetchRecord {
  VertexFetch fetch;
  /**
   * The dwords of the element as the fetch sees them with the endian 8in32, which is the order the
   * host gives them to the input assembler.
   */
  std::array<u32, 4> element = {};
  /** The destination register before the fetch. */
  std::array<u32, 4> preload = {};
  /** Bit i is set when the console result of component i is compared. */
  u32 mask = 0b1111;
  std::array<u32, 4> expected = {};
};

/**
 * Builds a fetch with a layout entry of the format its format number reads as.
 *
 * @param format_number The format number of the instruction.
 * @param is_signed The sign flag of the instruction.
 * @param is_integer The integer flag of the instruction.
 * @return The fetch, with no exponent adjust.
 */
inline VertexFetch MakeNamedFetch(u32 format_number, bool is_signed, bool is_integer) {
  VertexFetch fetch;
  fetch.format = xenos::GetFetchedVertexFormat(static_cast<xenos::VertexFormat>(format_number));
  fetch.is_signed = is_signed;
  fetch.is_integer = is_integer;
  fetch.format_number = format_number;
  return fetch;
}

/**
 * @param format A vertex format.
 * @param component The index of a component. W of a format with three components reads x.
 * @return The index of the dword of a vertex element that holds the component.
 */
inline u32 GetComponentDword(xenos::VertexFormat format, u32 component) {
  xenos::VertexInputBinding entry;
  entry.format = format;
  const u32 bits = xenos::GetVertexInputComponentBits(entry);
  return bits ? component * bits / 32 : 0;
}

/**
 * Builds the record of one component of one fetch.
 *
 * @param fetch The fetch.
 * @param component The index of the component.
 * @param dword The dword of the element that holds the component.
 * @param expected The console float bits of the component.
 * @return The record, with the component alone in its mask.
 */
inline FetchRecord MakeComponentRecord(const VertexFetch& fetch, u32 component, u32 dword,
                                       u32 expected) {
  FetchRecord record;
  record.fetch = fetch;
  record.element[GetComponentDword(fetch.format, component)] = dword;
  record.mask = 1u << component;
  record.expected[component] = expected;
  return record;
}

/** The columns of a fixture whose record is one component of one fetch. */
struct ComponentColumns {
  size_t format;
  size_t is_signed;
  size_t is_integer;
  size_t signed_rf_mode;
  size_t component;
  size_t dword;
  size_t value;
};

/**
 * Builds the fetch of a fixture record of one component.
 *
 * @param record The words of the record.
 * @param columns The columns of the fixture.
 * @return The fetch, with no exponent adjust.
 */
inline VertexFetch MakeRecordFetch(std::span<const u32> record, const ComponentColumns& columns) {
  REQUIRE(record[columns.is_signed] < 2);
  REQUIRE(record[columns.is_integer] < 2);
  REQUIRE(record[columns.signed_rf_mode] < 2);
  REQUIRE(record[columns.component] < 4);
  VertexFetch fetch = MakeNamedFetch(record[columns.format], record[columns.is_signed] != 0,
                                     record[columns.is_integer] != 0);
  fetch.signed_rf_mode = record[columns.signed_rf_mode];
  return fetch;
}

/** Reads V-ROUND or V-SIGNED, one component of a fixed point fetch for each record. */
inline std::vector<FetchRecord> ReadFixedPointRecords(const char* file) {
  constexpr ComponentColumns kColumns = {0, 1, 2, 3, 4, 5, 6};
  const ConsoleRecords fixture = ReadConsoleRecords(file);
  REQUIRE(fixture.columns == "format,signed,integer,rf_mode,component,dword,value");
  std::vector<FetchRecord> records;
  records.reserve(fixture.count);
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    records.push_back(
        MakeComponentRecord(MakeRecordFetch(record, kColumns), record[4], record[5], record[6]));
  }
  return records;
}

/**
 * Reads V-PACKED-W, component w of 10_11_11 and 11_11_10. A record with a preset register has its
 * value in component w of `preload`.
 */
inline std::vector<FetchRecord> ReadPackedWRecords() {
  constexpr u32 kNoPreset = 0xFFFFFFFF;
  constexpr ComponentColumns kColumns = {0, 1, 2, 3, 4, 5, 7};
  const ConsoleRecords fixture = ReadConsoleRecords("V-PACKED-W.txt");
  REQUIRE(fixture.columns == "format,signed,integer,rf_mode,component,dword,preset,value");
  std::vector<FetchRecord> records;
  records.reserve(fixture.count);
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    REQUIRE(record[4] == 3);
    FetchRecord& entry = records.emplace_back(
        MakeComponentRecord(MakeRecordFetch(record, kColumns), 3, record[5], record[7]));
    if (record[6] != kNoPreset) {
      // A fetch that left w alone would return the preset.
      entry.preload = {0x40E00000, 0x41000000, 0x41100000, record[6]};
    }
  }
  return records;
}

/** Reads V-EXPBIAS, one component of a fetch with an exponent adjust for each record. */
inline std::vector<FetchRecord> ReadExponentBiasRecords() {
  const ConsoleRecords fixture = ReadConsoleRecords("V-EXPBIAS.txt");
  REQUIRE(fixture.columns == "set,format,signed,integer,exp,component,dword,value");
  std::vector<FetchRecord> records;
  records.reserve(fixture.count);
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    REQUIRE(record[0] < 3);
    VertexFetch fetch = MakeNamedFetch(record[1], record[2] != 0, record[3] != 0);
    fetch.exp_adjust = static_cast<i32>(record[4]);
    REQUIRE(fetch.exp_adjust >= -32);
    REQUIRE(fetch.exp_adjust <= 31);
    records.push_back(MakeComponentRecord(fetch, record[5], record[6], record[7]));
  }
  return records;
}

}  // namespace rex::test
