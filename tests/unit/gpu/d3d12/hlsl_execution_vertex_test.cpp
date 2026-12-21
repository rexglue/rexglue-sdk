/**
 * @file        tests/unit/gpu/d3d12/hlsl_execution_vertex_test.cpp
 * @brief       The vertex fetches and the alpha test of emitted HLSL against console results, on
 *              the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <compare>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dxgiformat.h>
#include <vulkan/vulkan_core.h>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/console_records.h"
#include "gpu/hlsl_execution.h"
#include "shadergen/shader_binding_layout.h"

namespace {

using rex::i32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::MakeMove;
using rex::xenos::Endian128;
using rex::xenos::ShaderUsage;
using rex::xenos::VertexFormat;
using rex::xenos::VertexInputBinding;
using shader_test::Alu;
using shader_test::FetchSwizzle;
using shader_test::Program;
using shader_test::VtxFetchFields;

/** Matched and total records, with the first misses as text. */
struct Score {
  u32 matched = 0;
  u32 total = 0;
  std::string misses;

  void Add(bool is_match, const std::string& text) {
    ++total;
    if (is_match) {
      ++matched;
    } else if (total - matched <= kMissLimit) {
      misses += text + "\n";
    }
  }

 private:
  static constexpr u32 kMissLimit = 16;
};

/** One vertex fetch instruction and the layout entry of the element it reads. */
struct VertexFetch {
  /** The format of the layout entry. */
  VertexFormat format = VertexFormat::k_32_32_32_32_FLOAT;
  /** The sign and integer flags of the instruction, and of the layout entry of a fixed format. */
  bool is_signed = false;
  bool is_integer = false;
  /** The byte order of the layout entry. */
  Endian128 endian = Endian128::k8in32;
  /** The format number in the instruction. Number 0 takes the format of the layout entry. */
  u32 format_number = 0;
  i32 exp_adjust = 0;
  u32 signed_rf_mode = 0;
  u32 destination_swizzle = FetchSwizzle(0, 1, 2, 3);

  auto operator<=>(const VertexFetch&) const = default;
};

/**
 * Builds the layout entry of the element of a fetch. A float format is neither signed nor integer.
 *
 * @param fetch The fetch.
 * @return The entry, with the components of the format in place.
 */
VertexInputBinding MakeLayoutEntry(const VertexFetch& fetch) {
  VertexInputBinding entry;
  entry.usage = ShaderUsage::kPosition;
  entry.usage_index = 0;
  entry.format = fetch.format;
  entry.endian = fetch.endian;
  entry.swizzle = "xyzw";
  const u32 count = rex::xenos::GetVertexInputComponentCount(entry);
  entry.swizzle = std::string("xyzw").substr(0, count) + std::string(4 - count, '0');
  const bool is_float =
      rex::xenos::GetVertexInputClass(entry) == rex::xenos::VertexInputClass::kFloat;
  entry.is_signed = !is_float && fetch.is_signed;
  entry.is_integer = !is_float && fetch.is_integer;
  return entry;
}

/**
 * Builds a fetch with a layout entry of the format its format number reads as.
 *
 * @param format_number The format number of the instruction.
 * @param is_signed The sign flag of the instruction.
 * @param is_integer The integer flag of the instruction.
 * @return The fetch, with no exponent adjust.
 */
VertexFetch MakeNamedFetch(u32 format_number, bool is_signed, bool is_integer) {
  VertexFetch fetch;
  fetch.format = rex::xenos::GetVertexFormatReadAs(static_cast<VertexFormat>(format_number));
  fetch.is_signed = is_signed;
  fetch.is_integer = is_integer;
  fetch.format_number = format_number;
  return fetch;
}

/**
 * @param format A vertex format.
 * @return The number of dwords of a vertex element of the format.
 */
u32 GetElementDwordCount(VertexFormat format) {
  switch (format) {
    case VertexFormat::k_16_16_16_16:
    case VertexFormat::k_16_16_16_16_FLOAT:
    case VertexFormat::k_32_32:
    case VertexFormat::k_32_32_FLOAT:
      return 2;
    case VertexFormat::k_32_32_32_FLOAT:
      return 3;
    case VertexFormat::k_32_32_32_32:
    case VertexFormat::k_32_32_32_32_FLOAT:
      return 4;
    default:
      return 1;
  }
}

/** One vertex of a fetch and the console result for it. */
struct FetchRecord {
  VertexFetch fetch;
  /**
   * The dwords of the element as the fetch sees them with the endian 8in32, which is the order the
   * host gives them to the input assembler.
   */
  std::array<u32, 4> element = {};
  /** The destination register before the fetch. */
  Bits4 preload = {};
  /** Bit i is set when the console result of component i is compared. */
  u32 mask = 0b1111;
  Bits4 expected = {};
};

/**
 * Runs vertex fetches as emitted HLSL. A shader moves float constant 0 into a register, fetches
 * into that register and writes it to texture coordinate 0, which stream output captures.
 */
class VertexFetchRunner {
 public:
  VertexFetchRunner() : layout_(MakeLayout()), device_(layout_), compiler_(layout_) {}

  /**
   * Runs one fetch on one vertex for each element.
   *
   * @param fetch The instruction and its layout entry.
   * @param elements The dwords of each element.
   * @param preload The register before the fetch.
   * @return The bits of the register after the fetch, for each vertex.
   */
  std::vector<Bits4> Run(const VertexFetch& fetch, std::span<const std::array<u32, 4>> elements,
                         const Bits4& preload) {
    layout_.vertex_inputs = {MakeLayoutEntry(fetch)};
    auto shader = shaders_.find(fetch);
    if (shader == shaders_.end()) {
      shader_test::Fixture fixture;
      // The fetch is the second instruction of the body, which starts at address 1.
      fixture.elements = {{ShaderUsage::kPosition, 0, 2}};
      fixture.interpolators.push_back({ShaderUsage::kTexCoord, 0, 0});
      VtxFetchFields fields;
      fields.destination = 1;
      fields.format = fetch.format_number;
      fields.is_signed = fetch.is_signed;
      fields.is_integer = fetch.is_integer;
      fields.exp_adjust = fetch.exp_adjust;
      fields.signed_rf_mode = fetch.signed_rf_mode;
      fields.destination_swizzle = fetch.destination_swizzle;
      Program program;
      program.Add(shader_test::Exec(0, 3, shader_test::Sequence({false, true, false}), true));
      program.AddBody(MakeMove(1, false, 0, false));
      program.AddBody(fields);
      program.AddBody(MakeMove(0, true, 1, true));
      shader =
          shaders_
              .emplace(fetch, compiler_.Compile(rex::test::TranslateHLSL(program, fixture, layout_),
                                                rex::xenos::ShaderContainerType::kVertex))
              .first;
    }

    const u32 dword_count = GetElementDwordCount(fetch.format);
    rex::test::HLSLVertexInput input;
    input.usage = ShaderUsage::kPosition;
    input.usage_index = 0;
    input.stride = 4 * dword_count;
    input.bytes.resize(size_t{input.stride} * elements.size());
    for (size_t i = 0; i < elements.size(); ++i) {
      std::memcpy(input.bytes.data() + size_t{input.stride} * i, elements[i].data(), input.stride);
    }
    rex::test::HLSLSharedConstants shared(layout_);
    shared.Set("g_AlphaTestFunction", u32{7});
    shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
    rex::test::HLSLRun run;
    run.vertex_shader = shader->second;
    run.vertex_inputs.push_back(std::move(input));
    rex::test::HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_constants = {FromBits(preload)};
    draw.shared_constants = shared.GetBytes();
    draw.vertex_count = static_cast<u32>(elements.size());
    const std::vector<std::vector<Float4>> vertices = device_.RunVertices(run);
    REQUIRE(vertices.size() == elements.size());
    std::vector<Bits4> outputs(elements.size());
    for (size_t i = 0; i < elements.size(); ++i) {
      // Entry 0 of a captured vertex is the position.
      outputs[i] = GetBits(vertices[i][1]);
    }
    return outputs;
  }

  /**
   * Runs every record and compares the components of its mask with the console words.
   *
   * @param records The vertices, in any order of fetches.
   * @return The matched and the total records.
   */
  Score ScoreRecords(std::span<const FetchRecord> records) {
    std::map<std::pair<VertexFetch, Bits4>, std::vector<size_t>> draws;
    for (size_t i = 0; i < records.size(); ++i) {
      draws[{records[i].fetch, records[i].preload}].push_back(i);
    }
    Score score;
    for (const auto& [key, indexes] : draws) {
      std::vector<std::array<u32, 4>> elements;
      elements.reserve(indexes.size());
      for (const size_t index : indexes) {
        elements.push_back(records[index].element);
      }
      const std::vector<Bits4> outputs = Run(key.first, elements, key.second);
      for (size_t i = 0; i < indexes.size(); ++i) {
        const FetchRecord& record = records[indexes[i]];
        bool is_match = true;
        for (u32 component = 0; component < 4; ++component) {
          if (record.mask & (1u << component)) {
            is_match &= outputs[i][component] == record.expected[component];
          }
        }
        score.Add(is_match,
                  std::format("format number {} layout format {} signed {} integer {} endian {} "
                              "exp {} rf {} swizzle {:03X} element {:08X} {:08X} {:08X} {:08X} "
                              "mask {:X} console {:08X} {:08X} {:08X} {:08X} emitted {:08X} {:08X} "
                              "{:08X} {:08X}",
                              record.fetch.format_number,
                              rex::xenos::GetVertexFormatName(record.fetch.format),
                              record.fetch.is_signed, record.fetch.is_integer,
                              static_cast<u32>(record.fetch.endian), record.fetch.exp_adjust,
                              record.fetch.signed_rf_mode, record.fetch.destination_swizzle,
                              record.element[0], record.element[1], record.element[2],
                              record.element[3], record.mask, record.expected[0],
                              record.expected[1], record.expected[2], record.expected[3],
                              outputs[i][0], outputs[i][1], outputs[i][2], outputs[i][3]));
      }
    }
    return score;
  }

 private:
  /** @return The reference layout with the bit keeping moves of the console arithmetic. */
  static rex::xenos::ShaderBindingLayout MakeLayout() {
    rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
    layout.exact_arithmetic = true;
    layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
    return layout;
  }

  rex::xenos::ShaderBindingLayout layout_;
  rex::test::HLSLWARPDevice device_;
  rex::test::HLSLCompiler compiler_;
  std::map<VertexFetch, std::vector<u8>> shaders_;
};

/**
 * @param bits The bits of a float.
 * @return True when the float is a denormal.
 */
bool IsDenormal(u32 bits) {
  return (bits & 0x7F800000) == 0 && (bits & 0x007FFFFF) != 0;
}

/**
 * Builds the fetches of 16 bit floats. Each vertex holds the halves of as many records as the
 * format has components.
 *
 * @param format The 16 bit float format of the fetch.
 * @param halves The 16 bit float and the console float bits of each record.
 * @return One record for each vertex.
 */
std::vector<FetchRecord> MakeHalfRecords(VertexFormat format,
                                         std::span<const std::pair<u32, u32>> halves) {
  const VertexFetch fetch = MakeNamedFetch(static_cast<u32>(format), false, false);
  const u32 count = 2 * GetElementDwordCount(format);
  std::vector<FetchRecord> records;
  for (size_t first = 0; first < halves.size(); first += count) {
    FetchRecord& record = records.emplace_back();
    record.fetch = fetch;
    record.mask = 0;
    for (u32 component = 0; component < count && first + component < halves.size(); ++component) {
      const auto& [half, expected] = halves[first + component];
      record.element[component / 2] |= (half & 0xFFFF) << (16 * (component % 2));
      record.mask |= 1u << component;
      record.expected[component] = expected;
    }
  }
  return records;
}

/** Counts the 16 bit floats with exponent 0 and a mantissa, and those with exponent 31. */
struct HalfClasses {
  u32 denormal = 0;
  u32 exponent_31 = 0;

  void Add(u32 half) {
    const u32 magnitude = half & 0x7FFF;
    denormal += magnitude != 0 && magnitude < 0x0400;
    exponent_31 += magnitude >= 0x7C00;
  }
};

}  // namespace

REX_TEST_CASE("V-HALF: an emitted 16_16_FLOAT fetch gives the console bits",
              "[gpu][hlsl][console]") {
  VertexFetchRunner runner;
  const ConsoleRecords records = rex::test::ReadConsoleRecords("V-HALF.txt");
  REQUIRE(records.columns == "half,x,y");
  std::vector<std::pair<u32, u32>> halves;
  HalfClasses classes;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    halves.emplace_back(record[0], record[1]);
    halves.emplace_back(record[0], record[2]);
    classes.Add(record[0]);
  }
  CHECK(classes.denormal == 2046);
  CHECK(classes.exponent_31 == 2048);
  const Score score = runner.ScoreRecords(MakeHalfRecords(VertexFormat::k_16_16_FLOAT, halves));
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE(
    "T-HALF and T-SIGNFLOAT: the emitted 16 bit float decode gives the console texture bits",
    "[gpu][hlsl][console]") {
  VertexFetchRunner runner;
  struct Fixture {
    const char* file;
    const char* columns;
    size_t half_column;
    size_t value_column;
  };
  const Fixture fixtures[] = {
      {"T-HALF.txt", "format,component,h,value", 2, 3},
      {"T-SIGNFLOAT.txt", "format,sign,number,component,h,value", 4, 5},
  };
  for (const Fixture& fixture : fixtures) {
    CAPTURE(fixture.file);
    const ConsoleRecords records = rex::test::ReadConsoleRecords(fixture.file);
    REQUIRE(records.columns == fixture.columns);
    std::vector<std::pair<u32, u32>> halves;
    HalfClasses classes;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      halves.emplace_back(record[fixture.half_column], record[fixture.value_column]);
      classes.Add(record[fixture.half_column]);
    }
    CHECK(classes.denormal != 0);
    CHECK(classes.exponent_31 != 0);
    // Four records in each vertex, through the function of four components.
    const Score score =
        runner.ScoreRecords(MakeHalfRecords(VertexFormat::k_16_16_16_16_FLOAT, halves));
    INFO(score.misses);
    CHECK(score.total == (records.count + 3) / 4);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("O-ALPHATEST: the emitted alpha test passes the pixels the console passes",
              "[gpu][hlsl][console]") {
  constexpr u32 kWithDenormal = 744;
  constexpr u32 kWithBothSigns = 1264;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("O-ALPHATEST.txt");
  REQUIRE(records.columns == "function,reference,alpha,pass");
  std::vector<HLSLStageDraw> draws(records.count);
  u32 with_denormal = 0;
  u32 with_both_signs = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[0] < 8);
    draws[i].constants = {FromBits({0x3F800000, 0x3F800000, 0x3F800000, record[2]})};
    draws[i].alpha_test_function = record[0];
    draws[i].alpha_test_reference = record[1];
    with_denormal += IsDenormal(record[1]) || IsDenormal(record[2]);
    with_both_signs += (record[1] & record[2]) >> 31;
  }
  CHECK(with_denormal == kWithDenormal);
  CHECK(with_both_signs == kWithBothSigns);

  // The shader moves constant 0 to color 0, so the alpha is component w of the constant.
  const Alu move[] = {MakeMove(0, true, 0, false)};
  Program program;
  rex::test::AddEndingExecs(program, move);
  std::vector<u8> is_written;
  const std::vector<Bits4> colors = runner.RunPixel(program, draws, &is_written);
  REQUIRE(is_written.size() == records.count);
  Score score;
  std::array<u32, 8> passed = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    passed[record[0]] += is_written[i];
    score.Add(is_written[i] == record[3] && (!is_written[i] || colors[i][3] == record[2]),
              std::format("function {} reference {:08X} alpha {:08X} console {} emitted {}",
                          record[0], record[1], record[2], record[3], is_written[i]));
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
  CHECK(passed[0] == 0);
  CHECK(passed[1] != 0);
  CHECK(passed[4] != 0);
}
