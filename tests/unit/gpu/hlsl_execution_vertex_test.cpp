/**
 * @file        tests/unit/gpu/hlsl_execution_vertex_test.cpp
 * @brief       The vertex fetches and the alpha test of emitted HLSL against console results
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
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/console_records.h"
#include "gpu/test_layout.h"
#include "gpu/hlsl_execution.h"
#include "gpu/point_size_records.h"
#include "gpu/vertex_records.h"
#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u16;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::FetchRecord;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::MakeComponentRecord;
using rex::test::MakeMove;
using rex::test::MakeNamedFetch;
using rex::test::VertexFetch;
using rex::xenos::Endian128;
using rex::xenos::ShaderUsage;
using rex::xenos::VertexFormat;
using rex::xenos::VertexInputBinding;
using shader_test::ALU;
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

/**
 * Builds the layout entry of the element of a fetch. A float format is neither signed nor integer.
 *
 * @param fetch The fetch.
 * @param usage_index The usage index of the element.
 * @return The entry, with the components of the format in place.
 */
VertexInputBinding MakeLayoutEntry(const VertexFetch& fetch, u8 usage_index = 0) {
  VertexInputBinding entry;
  entry.usage = ShaderUsage::kPosition;
  entry.usage_index = usage_index;
  entry.location = usage_index;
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

/**
 * Runs vertex fetches as emitted HLSL. A shader holds up to kFetchCount fetches. For fetch i it
 * moves float constant i into a register, fetches into that register and writes it to texture
 * coordinate i, which stream output captures.
 */
class VertexFetchRunner {
 public:
  /**
   * @param from_buffer The fetches take their index from a copy of r0.x, so the shader reads the
   *     elements from vertex buffers in place of the host inputs.
   * @param decodes The fetches name no format, and each input is the four words of the element,
   *     which rexDecodeVertexInput of the XD3D header converts.
   * @param formats The formats that rexDecodeVertexInput converts, or empty for every format.
   */
  explicit VertexFetchRunner(bool from_buffer = false, bool decodes = false,
                             const std::vector<VertexFormat>& formats = {})
      : from_buffer_(from_buffer),
        decodes_(decodes),
        layout_(MakeLayout(decodes, formats)),
        device_(layout_),
        compiler_(layout_) {}

  /** Sets the four component selectors of the type words of a decoding runner. */
  void SetSelectors(const std::array<u32, 4>& selectors) { selectors_ = selectors; }

  /** @return The text of the compiled shader with one fetch. */
  std::string DisassembleFetch(const VertexFetch& fetch) {
    const FetchGroup group{fetch, {}};
    return compiler_.Disassemble(TranslateFetches({&group, 1}),
                                 rex::xenos::ShaderContainerType::kVertex);
  }

  /**
   * Runs every record and compares the components of its mask with the console words.
   *
   * @param records The vertices, in any order of fetches.
   * @return The matched and the total records.
   */
  Score ScoreRecords(std::span<const FetchRecord> records) {
    const std::vector<Bits4> outputs = RunRecords(records);
    Score score;
    for (size_t i = 0; i < records.size(); ++i) {
      AddRecord(records[i], outputs[i], score);
    }
    return score;
  }

  /**
   * @param records The vertices, in any order of fetches.
   * @return The destination register of each record after its fetch.
   */
  std::vector<Bits4> RunRecords(std::span<const FetchRecord> records) {
    std::map<VertexFetch, std::map<Bits4, std::vector<size_t>>> by_fetch;
    for (size_t i = 0; i < records.size(); ++i) {
      by_fetch[records[i].fetch][records[i].preload].push_back(i);
    }
    std::vector<FetchGroup> groups;
    groups.reserve(by_fetch.size());
    for (const auto& [fetch, by_preload] : by_fetch) {
      groups.push_back({fetch, {by_preload.begin(), by_preload.end()}});
    }
    std::vector<Bits4> outputs(records.size());
    for (size_t first = 0; first < groups.size(); first += kFetchCount) {
      const size_t count = std::min(kFetchCount, groups.size() - first);
      RunGroups(records, std::span<const FetchGroup>(groups).subspan(first, count), outputs);
    }
    return outputs;
  }

  /** Compares the components of the mask of a record with the console words. */
  static void AddRecord(const FetchRecord& record, const Bits4& output, Score& score) {
    bool is_match = true;
    for (u32 component = 0; component < 4; ++component) {
      if (record.mask & (1u << component)) {
        is_match &= output[component] == record.expected[component];
      }
    }
    score.Add(
        is_match,
        std::format(
            "format number {} layout format {} signed {} integer {} endian {} exp {} rf {} "
            "swizzle {:03X} element {:08X} {:08X} {:08X} {:08X} mask {:X} console {:08X} "
            "{:08X} {:08X} {:08X} emitted {:08X} {:08X} {:08X} {:08X}",
            record.fetch.format_number, rex::xenos::GetVertexFormatName(record.fetch.format),
            record.fetch.is_signed, record.fetch.is_integer, static_cast<u32>(record.fetch.endian),
            record.fetch.exp_adjust, record.fetch.signed_rf_mode, record.fetch.destination_swizzle,
            record.element[0], record.element[1], record.element[2], record.element[3], record.mask,
            record.expected[0], record.expected[1], record.expected[2], record.expected[3],
            output[0], output[1], output[2], output[3]));
  }

 private:
  /** The fetches of one shader. */
  static constexpr size_t kFetchCount = 8;
  /** The register that holds the copy of r0.x for fetches from vertex buffers. */
  static constexpr u32 kIndexRegister = 1 + kFetchCount;

  /** The records of one fetch. */
  struct FetchGroup {
    VertexFetch fetch;
    /** The register before the fetch and the indexes of the records with it, one draw for each. */
    std::vector<std::pair<Bits4, std::vector<size_t>>> draws;
  };

  /** Translates a shader with one fetch for each group. */
  std::string TranslateFetches(std::span<const FetchGroup> groups) {
    constexpr u32 kExecSize = 4;
    const u32 count = static_cast<u32>(groups.size());
    const u32 index_moves = from_buffer_ ? 1 : 0;
    const u32 instruction_count = 3 * count + index_moves;
    const u32 exec_count = (instruction_count + kExecSize - 1) / kExecSize;
    // Two control flow instructions have the size of one instruction of the body.
    const u32 body_address = (exec_count + 1) / 2;
    shader_test::Fixture fixture;
    Program program;
    layout_.vertex_inputs.clear();
    for (u32 i = 0; i < count; ++i) {
      program.AddBody(MakeMove(1 + i, false, i, false));
    }
    if (from_buffer_) {
      program.AddBody(MakeMove(kIndexRegister, false, 0, true));
    }
    for (u32 i = 0; i < count; ++i) {
      const VertexFetch& fetch = groups[i].fetch;
      VertexInputBinding entry = MakeLayoutEntry(fetch, static_cast<u8>(i));
      if (decodes_) {
        entry.format = VertexFormat::k_32_32_32_32;
        entry.is_signed = false;
        entry.is_integer = true;
        entry.swizzle = "xyzw";
        entry.wrapper = std::format("{}(rexVertexInputType({}), {{input}})",
                                    rex::xenos::kVertexInputDecoderName, i);
      }
      layout_.vertex_inputs.push_back(std::move(entry));
      fixture.elements.push_back({ShaderUsage::kPosition, static_cast<u8>(i),
                                  static_cast<u16>(body_address + count + index_moves + i)});
      fixture.interpolators.push_back(
          {ShaderUsage::kTexCoord, static_cast<u8>(i), static_cast<u8>(i)});
      VtxFetchFields fields;
      fields.source = from_buffer_ ? kIndexRegister : 0;
      fields.destination = 1 + i;
      fields.format = decodes_ ? 0 : fetch.format_number;
      fields.is_signed = fetch.is_signed;
      fields.is_integer = fetch.is_integer;
      fields.exp_adjust = fetch.exp_adjust;
      fields.signed_rf_mode = fetch.signed_rf_mode;
      fields.destination_swizzle = fetch.destination_swizzle;
      program.AddBody(fields);
    }
    for (u32 i = 0; i < count; ++i) {
      program.AddBody(MakeMove(i, true, 1 + i, true));
    }
    for (u32 first = 0; first < instruction_count; first += kExecSize) {
      const u32 size = std::min(kExecSize, instruction_count - first);
      u32 sequence = 0;
      for (u32 i = 0; i < size; ++i) {
        const bool is_fetch =
            first + i >= count + index_moves && first + i < 2 * count + index_moves;
        sequence |= static_cast<u32>(is_fetch) << (2 * i);
      }
      program.Add(shader_test::Exec(first, size, sequence, first + size == instruction_count));
    }
    return rex::test::TranslateHLSL(program, fixture, layout_);
  }

  /** Runs the fetches of up to kFetchCount groups and stores the outputs of their records. */
  void RunGroups(std::span<const FetchRecord> records, std::span<const FetchGroup> groups,
                 std::vector<Bits4>& outputs) {
    const std::vector<u8> shader =
        compiler_.Compile(TranslateFetches(groups), rex::xenos::ShaderContainerType::kVertex);
    rex::test::HLSLSharedConstants shared(layout_);
    shared.Set("g_AlphaTestFunction", u32{7});
    shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
    rex::test::HLSLRun run;
    run.vertex_shader = shader;
    if (decodes_) {
      std::array<u32, 4> types[2] = {};
      for (size_t i = 0; i < groups.size(); ++i) {
        types[i / 4][i % 4] = GetTypeWord(groups[i].fetch);
      }
      shared.Set("g_VertexInputTypes", types[0], 0);
      shared.Set("g_VertexInputTypes", types[1], 1);
    }
    size_t draw_count = 0;
    for (const FetchGroup& group : groups) {
      draw_count = std::max(draw_count, group.draws.size());
    }
    u32 vertex_count = 0;
    for (size_t i = 0; i < draw_count; ++i) {
      rex::test::HLSLDraw& draw = run.draws.emplace_back();
      shared.Set("g_VertexIndexOffset", static_cast<i32>(from_buffer_ ? vertex_count : 0));
      draw.shared_constants = shared.GetBytes();
      draw.first_vertex = vertex_count;
      size_t size = 0;
      for (const FetchGroup& group : groups) {
        const bool has_draw = i < group.draws.size();
        draw.vertex_constants.push_back(FromBits(has_draw ? group.draws[i].first : Bits4{}));
        size = std::max(size, has_draw ? group.draws[i].second.size() : 0);
      }
      draw.vertex_count = static_cast<u32>(size);
      vertex_count += draw.vertex_count;
    }
    // A fetch with fewer records than another one reads zeros in the rest of the vertices.
    for (size_t i = 0; i < groups.size(); ++i) {
      rex::test::HLSLVertexInput input;
      input.usage = ShaderUsage::kPosition;
      input.usage_index = static_cast<u8>(i);
      input.stride = decodes_ ? 16 : 4 * GetElementDwordCount(groups[i].fetch.format);
      input.bytes.resize(size_t{input.stride} * vertex_count);
      for (size_t j = 0; j < groups[i].draws.size(); ++j) {
        size_t vertex = run.draws[j].first_vertex;
        for (const size_t index : groups[i].draws[j].second) {
          std::memcpy(input.bytes.data() + size_t{input.stride} * vertex++,
                      records[index].element.data(), input.stride);
        }
      }
      if (from_buffer_) {
        rex::test::HLSLVertexBuffer& buffer = run.vertex_buffers.emplace_back();
        buffer.location = static_cast<u32>(i);
        buffer.words.resize(input.bytes.size() / 4);
        std::memcpy(buffer.words.data(), input.bytes.data(), input.bytes.size());
        buffer.fetch_word = static_cast<u32>(buffer.words.size()) << 2;
        buffer.element = input.stride / 4;
      } else {
        run.vertex_inputs.push_back(std::move(input));
      }
    }
    const std::vector<std::vector<Float4>> vertices = device_.RunVertices(run);
    REQUIRE(vertices.size() == vertex_count);
    for (size_t i = 0; i < groups.size(); ++i) {
      for (size_t j = 0; j < groups[i].draws.size(); ++j) {
        size_t vertex = run.draws[j].first_vertex;
        for (const size_t index : groups[i].draws[j].second) {
          // Entry 0 of a captured vertex is the position.
          outputs[index] = GetBits(vertices[vertex++][1 + i]);
        }
      }
    }
  }

  /** @return The type word of a declaration element of a fetch, with the selectors. */
  u32 GetTypeWord(const VertexFetch& fetch) const {
    u32 order = 0;
    for (u32 i = 0; i < 4; ++i) {
      order |= selectors_[i] << (10 + 3 * i);
    }
    return static_cast<u32>(fetch.format) | (u32{fetch.is_signed} << 8) |
           (u32{fetch.is_integer} << 9) | order;
  }

  /** @return The reference layout with the bit keeping moves of the console arithmetic. */
  static rex::xenos::ShaderBindingLayout MakeLayout(bool decodes,
                                                    const std::vector<VertexFormat>& formats) {
    rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
    layout.vertex_formats = formats;
    if (decodes) {
      u32 end = 0;
      for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
        end = std::max(end, constant.offset + rex::xenos::GetSharedConstantSize(constant));
      }
      if (rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal) {
        SKIP("the header of the XD3D layout has no Metal form");
      }
      layout.header = std::string(rex::xenos::kReferenceShaderXD3DName);
      layout.shared_constants.push_back(
          {"g_VertexInputTypes", rex::xenos::SharedConstantType::kUint4, (end + 15) / 16 * 16, 4});
    }
    layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
    layout.interpolators.clear();
    for (u8 i = 0; i < kFetchCount; ++i) {
      layout.interpolators.push_back({ShaderUsage::kTexCoord, i, false});
    }
    return layout;
  }

  bool from_buffer_ = false;
  bool decodes_ = false;
  std::array<u32, 4> selectors_ = {0, 1, 2, 3};
  rex::xenos::ShaderBindingLayout layout_;
  rex::test::HLSLDevice device_;
  rex::test::HLSLCompiler compiler_;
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

REX_TEST_CASE("rexDecodeVertexInput gives the value of the fetch for every format and class",
              "[gpu][hlsl][dxc]") {
  // Words with normal and finite values as 32 and as 16 bit floats.
  constexpr std::array<std::array<u32, 4>, 3> kFloatElements = {{
      {0x3F800000, 0xC0490FDB, 0x42F60000, 0x00000000},
      {0x3C00C000, 0x56787BFF, 0x04008400, 0x12341234},
      {0xBF000000, 0x4B000001, 0x7149F2CA, 0x3EAAAAAB},
  }};
  // Words with the limits of the fixed point components.
  constexpr std::array<std::array<u32, 4>, 3> kFixedElements = {{
      {0x00000000, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF},
      {0x80017FFF, 0x80008000, 0x01020304, 0xFEDCBA98},
      {0x80402010, 0x7FE00400, 0xC0100201, 0x3FF7FDFF},
  }};
  std::vector<FetchRecord> records;
  for (u32 number = 0; number < 64; ++number) {
    if (rex::xenos::GetVertexFormatName(static_cast<VertexFormat>(number)).empty()) {
      continue;
    }
    VertexInputBinding entry;
    entry.format = MakeNamedFetch(number, false, false).format;
    const bool is_float =
        rex::xenos::GetVertexInputClass(entry) == rex::xenos::VertexInputClass::kFloat;
    const u32 count = rex::xenos::GetVertexInputComponentCount(entry);
    for (u32 flags = 0; flags < (is_float ? 1u : 4u); ++flags) {
      for (const auto& element : is_float ? kFloatElements : kFixedElements) {
        FetchRecord& record = records.emplace_back();
        record.fetch = MakeNamedFetch(number, (flags & 1) != 0, (flags & 2) != 0);
        record.element = element;
        record.mask = (1u << count) - 1;
      }
    }
  }
  VertexFetchRunner fetches;
  const std::vector<Bits4> expected = fetches.RunRecords(records);
  for (size_t i = 0; i < records.size(); ++i) {
    records[i].expected = expected[i];
  }
  for (const bool from_buffer : {false, true}) {
    CAPTURE(from_buffer);
    VertexFetchRunner decoder(from_buffer, true);
    const Score score = decoder.ScoreRecords(records);
    INFO(score.misses);
    CHECK(score.total == records.size());
    CHECK(score.matched == score.total);
  }

  const std::vector<VertexFormat> formats = {VertexFormat::k_8_8_8_8, VertexFormat::k_2_10_10_10,
                                             VertexFormat::k_16_16, VertexFormat::k_16_16_FLOAT,
                                             VertexFormat::k_32_32_32_32_FLOAT};
  std::vector<FetchRecord> selected;
  for (const FetchRecord& record : records) {
    if (std::ranges::find(formats, record.fetch.format) != formats.end()) {
      selected.push_back(record);
    }
  }
  VertexFetchRunner decoder(false, true, formats);
  const Score score = decoder.ScoreRecords(selected);
  INFO(score.misses);
  CHECK(score.total == selected.size());
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("rexDecodeVertexInput converts the common formats in every number form and order",
              "[gpu][hlsl][dxc]") {
  // 4 gives 0.0, 5 gives 1.0, and 6 and 7 give 0.0.
  constexpr std::array<std::array<u32, 4>, 6> kSelectors = {
      {{0, 1, 2, 3}, {2, 1, 0, 3}, {1, 0, 3, 2}, {3, 2, 1, 0}, {1, 4, 0, 5}, {6, 7, 2, 5}}};
  // Zeros, denormals, one, the largest value, the infinities and both kinds of NaN.
  constexpr std::array<u32, 12> kFloatWords = {0x00000000, 0x80000000, 0x00000001, 0x807FFFFF,
                                               0x3F800000, 0x7F7FFFFF, 0x7F800000, 0xFF800000,
                                               0x7FC00000, 0x7F800001, 0xFFFFFFFF, 0x00800000};
  const std::vector<VertexFormat> fixed_formats = {VertexFormat::k_8_8_8_8, VertexFormat::k_16_16,
                                                   VertexFormat::k_16_16_16_16};
  const std::vector<VertexFormat> float_formats = {
      VertexFormat::k_32_FLOAT, VertexFormat::k_32_32_FLOAT, VertexFormat::k_32_32_32_FLOAT,
      VertexFormat::k_32_32_32_32_FLOAT};
  for (const std::array<u32, 4>& selectors : kSelectors) {
    CAPTURE(selectors[0], selectors[1], selectors[2], selectors[3]);
    // The expected bits of one output component, from the bits of each component of the element.
    const auto expect = [&selectors](u32 i, u32 count, const auto& convert) -> u32 {
      const u32 selector = selectors[i];
      if (selector == 5) {
        return 0x3F800000u;
      }
      return selector < count ? convert(selector) : 0u;
    };

    std::vector<FetchRecord> records;
    for (const VertexFormat format : fixed_formats) {
      VertexInputBinding entry;
      entry.format = format;
      const u32 bits = rex::xenos::GetVertexInputComponentBits(entry);
      const u32 count = rex::xenos::GetVertexInputComponentCount(entry);
      // Every value of a component occurs in the first order, and a sample of the 16 bit values in
      // the others.
      const u32 step = bits == 8 ? 1 : (&selectors == &kSelectors.front() ? count : 61 * count);
      const u32 distance = bits == 8 ? 85 : 1;
      for (u32 flags = 0; flags < 4; ++flags) {
        const bool is_signed = (flags & 1) != 0;
        const bool is_integer = (flags & 2) != 0;
        for (u32 v = 0; v < (1u << bits); v += step) {
          FetchRecord& record = records.emplace_back();
          record.fetch = MakeNamedFetch(static_cast<u32>(format), is_signed, is_integer);
          // The words past the element hold data that the decoder must not give.
          record.element = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
          for (u32 i = 0; i < (count * bits + 31) / 32; ++i) {
            record.element[i] = 0;
          }
          std::array<u32, 4> fields = {};
          for (u32 i = 0; i < count; ++i) {
            fields[i] = (v + i * distance) & ((1u << bits) - 1);
            record.element[i * bits / 32] |= fields[i] << (i * bits % 32);
          }
          for (u32 i = 0; i < 4; ++i) {
            record.expected[i] = expect(i, count, [&](u32 component) {
              u32 value = fields[component];
              if (is_signed) {
                value = static_cast<u32>(static_cast<i32>(value << (32 - bits)) >> (32 - bits));
              }
              return std::bit_cast<u32>(
                  rex::gpu::fetch::FixedToFloat(value, bits, is_signed, !is_integer));
            });
          }
        }
      }
    }
    VertexFetchRunner fixed(false, true, fixed_formats);
    fixed.SetSelectors(selectors);
    const Score fixed_score = fixed.ScoreRecords(records);
    INFO(fixed_score.misses);
    CHECK(fixed_score.matched == fixed_score.total);

    records.clear();
    for (const VertexFormat format : float_formats) {
      VertexInputBinding entry;
      entry.format = format;
      const u32 count = rex::xenos::GetVertexInputComponentCount(entry);
      for (u32 flags = 0; flags < 4; ++flags) {
        for (u32 v = 0; v < kFloatWords.size(); ++v) {
          FetchRecord& record = records.emplace_back();
          record.fetch =
              MakeNamedFetch(static_cast<u32>(format), (flags & 1) != 0, (flags & 2) != 0);
          for (u32 i = 0; i < 4; ++i) {
            record.element[i] = kFloatWords[(v + i) % kFloatWords.size()];
          }
          for (u32 i = 0; i < 4; ++i) {
            record.expected[i] =
                expect(i, count, [&](u32 component) { return record.element[component]; });
          }
        }
      }
    }
    VertexFetchRunner floats(false, true, float_formats);
    floats.SetSelectors(selectors);
    const Score float_score = floats.ScoreRecords(records);
    INFO(float_score.misses);
    CHECK(float_score.matched == float_score.total);
  }
}

REX_TEST_CASE("rexDecodeVertexInput has its switch and table only for other formats",
              "[gpu][hlsl][dxc]") {
  std::vector<VertexFormat> formats = {
      VertexFormat::k_8_8_8_8,          VertexFormat::k_16_16,       VertexFormat::k_16_16_16_16,
      VertexFormat::k_32_FLOAT,         VertexFormat::k_32_32_FLOAT, VertexFormat::k_32_32_32_FLOAT,
      VertexFormat::k_32_32_32_32_FLOAT};
  const VertexFetch fetch = MakeNamedFetch(static_cast<u32>(VertexFormat::k_8_8_8_8), false, false);
  VertexFetchRunner common(false, true, formats);
  const std::string without = common.DisassembleFetch(fetch);
  CHECK(without.find("switch i32") == std::string::npos);
  CHECK(without.find("rexNormConstants") == std::string::npos);

  formats.insert(formats.end(),
                 {VertexFormat::k_2_10_10_10, VertexFormat::k_10_11_11, VertexFormat::k_11_11_10,
                  VertexFormat::k_32_32, VertexFormat::k_16_16_FLOAT});
  VertexFetchRunner mixed(false, true, formats);
  const std::string with = mixed.DisassembleFetch(fetch);
  CHECK(with.find("switch i32") != std::string::npos);
  CHECK(with.find("rexNormConstants") != std::string::npos);
}

REX_TEST_CASE("V-HALF: an emitted 16_16_FLOAT fetch gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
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
    "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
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
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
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
  const ALU move[] = {MakeMove(0, true, 0, false)};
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

  // Every function on the object without the alpha test against function 7 on the one with it.
  std::vector<HLSLStageDraw> always = draws;
  for (HLSLStageDraw& draw : always) {
    draw.alpha_test_function = 7;
  }
  const std::vector<Bits4> with_test = runner.RunPixel(program, always);
  runner.SetPixelArguments({"-D", "REX_NO_ALPHA_TEST"});
  CHECK(runner.RunPixel(program, draws) == with_test);
}

namespace {

/**
 * Scores the records of one signed_rf_mode value of a fixture of fixed point fetches.
 *
 * @param file The fixture file.
 * @param signed_rf_mode The signed_rf_mode value of the fetches to run.
 * @param fetch_count The fetches the fixture holds with that value.
 * @param record_count The records the fixture holds with that value.
 */
void CheckFixedPointRecords(const char* file, u32 signed_rf_mode, size_t fetch_count,
                            size_t record_count) {
  VertexFetchRunner runner;
  std::vector<FetchRecord> records;
  std::set<VertexFetch> fetches;
  for (const FetchRecord& record : rex::test::ReadFixedPointRecords(file)) {
    if (record.fetch.signed_rf_mode != signed_rf_mode) {
      continue;
    }
    fetches.insert(record.fetch);
    records.push_back(record);
  }
  CHECK(fetches.size() == fetch_count);
  const Score score = runner.ScoreRecords(records);
  INFO(score.misses);
  CHECK(score.total == record_count);
  CHECK(score.matched == score.total);
}

}  // namespace

REX_TEST_CASE("V-ROUND: an emitted fixed point fetch with signed_rf_mode 0 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckFixedPointRecords("V-ROUND.txt", 0, 27, 781);
}

REX_TEST_CASE("V-ROUND: an emitted fixed point fetch with signed_rf_mode 1 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckFixedPointRecords("V-ROUND.txt", 1, 27, 777);
}

REX_TEST_CASE("V-SIGNED: an emitted fixed point fetch with signed_rf_mode 0 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckFixedPointRecords("V-SIGNED.txt", 0, 9, 770);
}

REX_TEST_CASE("V-SIGNED: an emitted fixed point fetch with signed_rf_mode 1 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckFixedPointRecords("V-SIGNED.txt", 1, 9, 763);
}

REX_TEST_CASE("V-PACKED-W: an emitted fetch of 10_11_11 and 11_11_10 gives w the bits of x",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  constexpr u32 kWithPreset = 96;
  VertexFetchRunner runner;
  const std::vector<FetchRecord> records = rex::test::ReadPackedWRecords();
  CHECK(std::ranges::count_if(records, [](const FetchRecord& record) {
          return record.preload != Bits4{};
        }) == kWithPreset);
  const Score score = runner.ScoreRecords(records);
  INFO(score.misses);
  CHECK(score.total == records.size());
  CHECK(score.matched == score.total);
}

namespace {

/**
 * Scores the V-EXPBIAS records of one exponent bias.
 *
 * @param bias The exponent bias of the fetches to run.
 * @param record_count The records the fixture holds with that bias.
 */
void CheckExponentBiasRecords(i32 bias, size_t record_count) {
  constexpr u32 kFloat32Count = 153;
  VertexFetchRunner runner;
  std::vector<FetchRecord> records;
  std::set<i32> biases;
  u32 float32_unchanged_or_limited = 0;
  for (const FetchRecord& record : rex::test::ReadExponentBiasRecords()) {
    const VertexFetch& fetch = record.fetch;
    biases.insert(fetch.exp_adjust);
    if (fetch.exp_adjust == bias) {
      records.push_back(record);
    }
    VertexInputBinding entry;
    entry.format = fetch.format;
    if (rex::xenos::GetVertexInputClass(entry) == rex::xenos::VertexInputClass::kFloat &&
        rex::xenos::GetVertexInputComponentBits(entry) == 32) {
      // A 32 bit float that the bias leaves alone, or whose exponent sum leaves 1 to 254.
      const u32 component = static_cast<u32>(std::countr_zero(record.mask));
      const u32 dword = record.element[rex::test::GetComponentDword(fetch.format, component)];
      const i32 exponent = static_cast<i32>((dword >> 23) & 0xFF);
      const i32 sum = exponent + fetch.exp_adjust;
      float32_unchanged_or_limited += exponent == 0 || exponent == 255 || sum < 1 || sum > 254;
    }
  }
  CHECK(biases == std::set<i32>{-32, -1, 1, 31});
  CHECK(float32_unchanged_or_limited == kFloat32Count);
  const Score score = runner.ScoreRecords(records);
  INFO(score.misses);
  CHECK(score.total == record_count);
  CHECK(score.matched == score.total);
}

}  // namespace

REX_TEST_CASE("V-EXPBIAS: an emitted fetch with the exponent bias -32 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckExponentBiasRecords(-32, 341);
}

REX_TEST_CASE("V-EXPBIAS: an emitted fetch with the exponent bias -1 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckExponentBiasRecords(-1, 313);
}

REX_TEST_CASE("V-EXPBIAS: an emitted fetch with the exponent bias 1 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckExponentBiasRecords(1, 313);
}

REX_TEST_CASE("V-EXPBIAS: an emitted fetch with the exponent bias 31 gives the console bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  CheckExponentBiasRecords(31, 357);
}

REX_TEST_CASE("V-MISSING: an emitted fetch keeps the components its format lacks",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  VertexFetchRunner runner;
  const ConsoleRecords fixture = rex::test::ReadConsoleRecords("V-MISSING.txt");
  REQUIRE(fixture.columns ==
          "format,swizzle,preload_x,preload_y,preload_z,preload_w,w0,w1,w2,w3,x,y,z,w");
  std::vector<FetchRecord> records;
  u32 kept_components = 0;
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    FetchRecord& entry = records.emplace_back();
    entry.fetch = MakeNamedFetch(record[0], false, false);
    // The column holds the destination swizzle field of the instruction.
    entry.fetch.destination_swizzle = record[1];
    for (u32 k = 0; k < 4; ++k) {
      entry.preload[k] = record[2 + k];
      entry.element[k] = record[6 + k];
      entry.expected[k] = record[10 + k];
      kept_components += record[10 + k] == record[2 + k];
    }
  }
  CHECK(kept_components != 0);
  const Score score = runner.ScoreRecords(records);
  INFO(score.misses);
  CHECK(score.total == fixture.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE(
    "V-UNNAMED: an emitted fetch of a format number without a name gives the console "
    "bits, and number 0 under an unsigned normalized 8_8_8_8 layout entry",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  constexpr u32 kNumberZeroCount = 256;
  constexpr size_t kNumberCount = 49;
  VertexFetchRunner runner;
  const ConsoleRecords fixture = rex::test::ReadConsoleRecords("V-UNNAMED.txt");
  REQUIRE(fixture.columns == "format,component,dword,value");
  std::vector<FetchRecord> named;
  std::vector<FetchRecord> bound;
  std::set<u32> numbers;
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    REQUIRE(record[1] < 4);
    numbers.insert(record[0]);
    // Number 0 names no format, so the fetch takes the layout entry, which MakeNamedFetch makes
    // unsigned normalized 8_8_8_8.
    (record[0] ? named : bound)
        .push_back(MakeComponentRecord(MakeNamedFetch(record[0], false, false), record[1],
                                       record[2], record[3]));
  }
  CHECK(numbers.size() == kNumberCount);
  REQUIRE(!bound.empty());
  CHECK(bound[0].fetch.format == VertexFormat::k_8_8_8_8);
  CHECK(bound[0].fetch.format_number == 0);
  const Score bound_score = runner.ScoreRecords(bound);
  INFO(bound_score.misses);
  CHECK(bound_score.total == kNumberZeroCount);
  CHECK(bound_score.matched == bound_score.total);
  const Score named_score = runner.ScoreRecords(named);
  INFO(named_score.misses);
  CHECK(named_score.total == fixture.count - kNumberZeroCount);
  CHECK(named_score.matched == named_score.total);
}

REX_TEST_CASE("V-ENDIAN: an emitted fetch gives the console bits after the host swap of its dword",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  // The layout states 8in32 for every format and 8in16 for 16 bit components. For another byte
  // order the host swaps the buffer by that order and the layout entry is 8in32.
  constexpr u32 kThroughLayout = 384;
  constexpr u32 kThroughHost = 256;
  VertexFetchRunner runner;
  const ConsoleRecords fixture = rex::test::ReadConsoleRecords("V-ENDIAN.txt");
  REQUIRE(fixture.columns == "format,endian,request,memory,component,value");
  // The dword the input assembler reads after the host copied the guest dword by a byte order.
  const auto copy_guest_dword = [](u32 memory, rex::xenos::Endian endian) {
    const std::array<u8, 4> guest = {static_cast<u8>(memory >> 24), static_cast<u8>(memory >> 16),
                                     static_cast<u8>(memory >> 8), static_cast<u8>(memory)};
    u32 host = 0;
    rex::xenos::CopySwapBlock(endian, &host, guest.data(), guest.size());
    return host;
  };
  std::vector<FetchRecord> layout_records;
  std::vector<FetchRecord> host_records;
  u32 exchanged = 0;
  for (size_t i = 0; i < fixture.count; ++i) {
    const std::span<const u32> record = fixture.GetRecord(i);
    REQUIRE(record[1] < 4);
    const auto endian = static_cast<rex::xenos::Endian>(record[1]);
    VertexFetch fetch = MakeNamedFetch(record[0], false, true);
    fetch.endian = static_cast<Endian128>(record[1]);
    if (rex::xenos::CheckVertexInput(MakeLayoutEntry(fetch))) {
      exchanged += fetch.endian == Endian128::k8in16;
      layout_records.push_back(MakeComponentRecord(
          fetch, record[4], copy_guest_dword(record[3], rex::xenos::Endian::k8in32), record[5]));
    } else {
      fetch.endian = Endian128::k8in32;
      host_records.push_back(
          MakeComponentRecord(fetch, record[4], copy_guest_dword(record[3], endian), record[5]));
    }
  }
  CHECK(exchanged == 32);
  const Score layout_score = runner.ScoreRecords(layout_records);
  INFO(layout_score.misses);
  CHECK(layout_score.total == kThroughLayout);
  CHECK(layout_score.matched == layout_score.total);
  const Score host_score = runner.ScoreRecords(host_records);
  INFO(host_score.misses);
  CHECK(host_score.total == kThroughHost);
  CHECK(host_score.matched == host_score.total);
}

namespace {

/** The written size and the two size limits of one vertex, the limits in 1/8 pixel. */
struct PointSizeDraw {
  u32 bits = 0;
  u32 minimum = 0;
  u32 maximum = 0;
  u32 default_size = 0;
};

/**
 * Runs one emitted vertex shader on one vertex for each draw and reads its point size.
 *
 * @param writes_size The shader writes the size of float constant 0.
 * @param draws The constants of each vertex.
 * @return The point size of each vertex in 1/8 pixel.
 */
std::vector<u32> RunPointSizes(bool writes_size, std::span<const PointSizeDraw> draws) {
  const rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
  rex::test::HLSLDevice device(layout);
  rex::test::HLSLCompiler compiler(layout);
  // Export register 63 is the point size, and register 1 holds nothing the run reads.
  const std::array<ALU, 1> instructions = {writes_size ? MakeMove(63, true, 0, false, 0b0001)
                                                       : MakeMove(1, false, 0, false)};
  Program program;
  rex::test::AddEndingExecs(program, instructions);
  const std::vector<u8> shader =
      compiler.Compile(rex::test::TranslateHLSL(program, shader_test::Fixture{}, layout),
                       rex::xenos::ShaderContainerType::kVertex);
  rex::test::HLSLRun run;
  run.vertex_shader = shader;
  run.capture_point_size = true;
  for (const PointSizeDraw& draw : draws) {
    rex::test::HLSLSharedConstants shared(layout);
    shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
    shared.Set("g_PointSize", draw.default_size);
    shared.Set("g_PointSizeMin", draw.minimum);
    shared.Set("g_PointSizeMax", draw.maximum);
    rex::test::HLSLDraw& entry = run.draws.emplace_back();
    entry.vertex_constants = {FromBits({draw.bits, 0, 0, 0})};
    entry.shared_constants = shared.GetBytes();
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == draws.size());
  std::vector<u32> eighths(draws.size());
  for (size_t i = 0; i < draws.size(); ++i) {
    const u32 bits = GetBits(vertices[i].back())[0];
    const f32 size = std::bit_cast<f32>(bits);
    eighths[i] = static_cast<u32>(size * 8.0f);
    // The shader writes a whole number of 1/8 pixel.
    REQUIRE(std::bit_cast<u32>(static_cast<f32>(eighths[i]) * 0.125f) == bits);
  }
  return eighths;
}

}  // namespace

REX_TEST_CASE("R-POINTSIZE: an emitted vertex shader draws the points the console draws",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG "[console]") {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("R-POINTSIZE.txt");
  REQUIRE(records.column_count == 6);
  REQUIRE(records.count == 384);
  std::vector<PointSizeDraw> draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    draws[i] = {record[2], record[3] & 0xFFFF, record[3] >> 16, 0};
  }
  const std::vector<u32> eighths = RunPointSizes(true, draws);
  u32 matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    matched += rex::test::IsPointRecordLit(records.GetRecord(i), eighths[i]) ? 1u : 0u;
  }
  CHECK(matched == records.count);
}

REX_TEST_CASE("An emitted vertex shader rounds and limits the point size it writes",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  std::vector<PointSizeDraw> draws;
  draws.reserve(rex::test::kPointSizeCases.size());
  for (const rex::test::PointSizeCase& test : rex::test::kPointSizeCases) {
    draws.push_back({test.bits, test.minimum, test.maximum, 0});
  }
  const std::vector<u32> eighths = RunPointSizes(true, draws);
  for (size_t i = 0; i < draws.size(); ++i) {
    const rex::test::PointSizeCase& test = rex::test::kPointSizeCases[i];
    CAPTURE(i, test.bits, test.minimum, test.maximum);
    CHECK(eighths[i] == test.eighths);
  }
}

REX_TEST_CASE("An emitted vertex shader that writes no point size exports the default unlimited",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const std::array<PointSizeDraw, 4> draws = {{
      {0x41200000, 16, 32, 0},
      {0x41200000, 16, 32, 1},
      {0x41200000, 16, 32, 100},
      {0x41200000, 16, 32, 0xFFFF},
  }};
  const std::vector<u32> eighths = RunPointSizes(false, draws);
  for (size_t i = 0; i < draws.size(); ++i) {
    CAPTURE(i);
    CHECK(eighths[i] == draws[i].default_size);
  }
}

namespace {

/** The bit of the second word of a vertex fetch that rounds the index. */
constexpr u32 kIndexRoundedBit = 1u << 15;

/** The bit of dword 1 of a vertex fetch constant that makes a read past the size give 0. */
constexpr u32 kOutsideReadsZeroBit = 1u << 26;

/** The bit of dword 1 of a vertex fetch constant that turns the size check of the console off. */
constexpr u32 kSizeIgnoredBit = 1u << 30;

/** The address and bounds rules of a vertex fetch that reads a buffer. */
struct FetchAddress {
  u32 stride = 0;
  u32 element = 0;
  u32 size = 0;
  bool outside_reads_zero = false;

  /**
   * @param words The dwords of the buffer from vertex 0.
   * @param index The value of the index operand.
   * @param rounded The fetch rounds the index.
   * @param dword The dword of the element.
   * @return The dword the fetch reads.
   */
  u32 Read(std::span<const u32> words, f32 index, bool rounded, u32 dword) const {
    const f32 floored = std::floor(index + (rounded ? 0.5f : 0.0f));
    const u32 vertex = floored > 0.0f ? static_cast<u32>(floored) : 0;
    u32 offset = vertex * stride + element + dword;
    const u32 last = std::max(size, u32{1}) - 1;
    if (offset > last) {
      if (!size || outside_reads_zero) {
        return 0;
      }
      offset = last;
    }
    return words[offset];
  }
};

/** @return `count` words that are distinct normal floats. */
std::vector<u32> MakeBufferWords(u32 count) {
  std::vector<u32> words(count);
  for (u32 i = 0; i < count; ++i) {
    words[i] = std::bit_cast<u32>(static_cast<f32>(i + 1));
  }
  return words;
}

}  // namespace

REX_TEST_CASE("A vertex buffer fetch of every format gives the bits of the host input",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr VertexFormat kFormats[] = {
      VertexFormat::k_8_8_8_8,
      VertexFormat::k_2_10_10_10,
      VertexFormat::k_10_11_11,
      VertexFormat::k_11_11_10,
      VertexFormat::k_16_16,
      VertexFormat::k_16_16_16_16,
      VertexFormat::k_16_16_FLOAT,
      VertexFormat::k_16_16_16_16_FLOAT,
      VertexFormat::k_32,
      VertexFormat::k_32_32,
      VertexFormat::k_32_32_32_32,
      VertexFormat::k_32_FLOAT,
      VertexFormat::k_32_32_FLOAT,
      VertexFormat::k_32_32_32_FLOAT,
      VertexFormat::k_32_32_32_32_FLOAT,
  };
  const std::vector<Bits4> patterns = rex::test::MakeBitPatternRecords();
  std::vector<FetchRecord> records;
  for (const VertexFormat format : kFormats) {
    VertexInputBinding entry;
    entry.format = format;
    const bool is_float =
        rex::xenos::GetVertexInputClass(entry) == rex::xenos::VertexInputClass::kFloat;
    for (u32 flags = 0; flags < (is_float ? 1u : 4u); ++flags) {
      const VertexFetch fetch =
          MakeNamedFetch(static_cast<u32>(format), (flags & 1) != 0, (flags & 2) != 0);
      for (const Bits4& pattern : patterns) {
        FetchRecord& record = records.emplace_back();
        record.fetch = fetch;
        record.element = pattern;
      }
    }
  }
  VertexFetchRunner inputs;
  VertexFetchRunner buffers(true);
  const std::vector<Bits4> expected = inputs.RunRecords(records);
  const std::vector<Bits4> outputs = buffers.RunRecords(records);
  Score score;
  for (size_t i = 0; i < records.size(); ++i) {
    records[i].expected = expected[i];
    VertexFetchRunner::AddRecord(records[i], outputs[i], score);
  }
  INFO(score.misses);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("A vertex buffer fetch reads at the address and the bounds of the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr f32 kIndices[] = {-3.0f, -0.25f, 0.0f,   0.25f,
                              0.5f,  0.75f,  1.0f,   1.75f,
                              2.0f,  3.0f,   100.0f, std::numeric_limits<f32>::quiet_NaN()};
  constexpr u32 kStride = 3;
  constexpr u32 kElement = 1;

  VtxFetchFields floored;
  floored.source = 1;
  floored.destination = 2;
  VtxFetchFields rounded = floored;
  rounded.destination = 3;
  auto rounded_words = shader_test::Encode(rounded);
  rounded_words[1] |= kIndexRoundedBit;
  Program program;
  program.Add(
      shader_test::Exec(0, 5, shader_test::Sequence({false, true, true, false, false}), true));
  program.AddBody(MakeMove(1, false, 0, false));
  program.AddBody(floored);
  program.AddBody(rounded_words);
  program.AddBody(MakeMove(0, true, 2, true));
  program.AddBody(MakeMove(1, true, 3, true));
  const rex::xenos::ShaderVertexElement elements[] = {{ShaderUsage::kPosition, 0, 2},
                                                      {ShaderUsage::kPosition, 1, 3}};

  std::vector<HLSLStageDraw> draws;
  for (const f32 index : kIndices) {
    draws.emplace_back().constants = {Float4{index, 0.0f, 0.0f, 0.0f}};
  }

  struct Case {
    u32 size;
    u32 flags;
    u32 offset;
  };
  const Case cases[] = {
      {8, 0, 0},  {8, 0, 20}, {8, kOutsideReadsZeroBit, 20}, {8, kSizeIgnoredBit, 4},
      {11, 0, 4}, {0, 0, 4},  {0, kOutsideReadsZeroBit, 4},
  };
  HLSLStageRunner runner(true);
  for (const Case& test : cases) {
    CAPTURE(test.size, test.flags, test.offset);
    const std::vector<u32> words = MakeBufferWords(64);
    std::vector<rex::test::HLSLVertexBuffer> buffers;
    buffers.reserve(2);
    for (u32 location = 0; location < 2; ++location) {
      buffers.push_back({location, words, test.offset, (test.size << 2) | test.flags,
                         kStride | (kElement << 16)});
    }
    runner.SetVertexBuffers(buffers);
    const auto outputs = runner.RunVertex(program, draws, elements);
    const FetchAddress address = {kStride, kElement, test.size,
                                  (test.flags & kOutsideReadsZeroBit) != 0};
    const std::span<const u32> vertices = std::span<const u32>(words).subspan(test.offset / 4);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(kIndices[i]);
      for (u32 dword = 0; dword < 4; ++dword) {
        CHECK(outputs[i][0][dword] == address.Read(vertices, kIndices[i], false, dword));
        CHECK(outputs[i][1][dword] == address.Read(vertices, kIndices[i], true, dword));
      }
    }
  }
}

namespace {

/**
 * Compiles a vertex program of one fetch element, runs it once with vertex_count vertices and
 * returns the captured vertices.
 */
std::vector<std::vector<Float4>> RunBufferDraw(const Program& program,
                                               const shader_test::Fixture& fixture,
                                               const std::vector<Float4>& constants,
                                               const std::vector<u32>& words, u32 vertex_count) {
  rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}, {ShaderUsage::kTexCoord, 1, false}};
  rex::test::HLSLDevice device(layout);
  rex::test::HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(
      rex::test::TranslateHLSL(program, fixture, layout), rex::xenos::ShaderContainerType::kVertex);
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  rex::test::HLSLRun run;
  run.vertex_shader = shader;
  run.vertex_buffers.push_back({0, words, 0, static_cast<u32>(words.size()) << 2, 4});
  rex::test::HLSLDraw& draw = run.draws.emplace_back();
  draw.vertex_constants = constants;
  draw.shared_constants = shared.GetBytes();
  draw.vertex_count = vertex_count;
  return device.RunVertices(run);
}

}  // namespace

REX_TEST_CASE("A quad expansion reads one element of a vertex buffer for four vertices",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kQuads = 3;
  ALU quad;
  quad.vector_opcode = shader_test::ALUVectorOpcode::kMul;
  quad.vector_dest = 1;
  quad.vector_mask = 0b1111;
  quad.src1_register = 0;
  quad.src2_register = 0;
  quad.src2_temp = false;
  ALU whole;
  whole.vector_opcode = shader_test::ALUVectorOpcode::kTrunc;
  whole.vector_dest = 2;
  whole.vector_mask = 0b1111;
  whole.src1_register = 1;
  ALU corner;
  corner.vector_opcode = shader_test::ALUVectorOpcode::kMad;
  corner.vector_dest = 3;
  corner.vector_mask = 0b1111;
  corner.src1_register = 2;
  corner.src2_register = 1;
  corner.src2_temp = false;
  corner.src3_register = 0;
  VtxFetchFields fetch;
  fetch.source = 1;
  fetch.destination = 4;
  Program program;
  program.Add(shader_test::Exec(
      0, 6, shader_test::Sequence({false, false, false, true, false, false}), true));
  program.AddBody(quad);
  program.AddBody(whole);
  program.AddBody(corner);
  program.AddBody(fetch);
  program.AddBody(MakeMove(0, true, 4, true));
  program.AddBody(MakeMove(1, true, 3, true));
  shader_test::Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 4}};
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}, {ShaderUsage::kTexCoord, 1, 1}};

  const std::vector<u32> words = MakeBufferWords(4 * kQuads);
  const std::vector<std::vector<Float4>> vertices =
      RunBufferDraw(program, fixture, {{0.25f, 0.25f, 0.25f, 0.25f}, {-4.0f, -4.0f, -4.0f, -4.0f}},
                    words, 4 * kQuads);
  REQUIRE(vertices.size() == size_t{4} * kQuads);
  for (u32 i = 0; i < vertices.size(); ++i) {
    CAPTURE(i);
    for (u32 component = 0; component < 4; ++component) {
      CHECK(GetBits(vertices[i][1])[component] == words[4 * (i / 4) + component]);
    }
    CHECK(vertices[i][2][0] == static_cast<f32>(i % 4));
  }
}

REX_TEST_CASE("A vertex fetch in a loop that adds to r0.x reads the next element each time",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kIterations = 3;
  VtxFetchFields fetch;
  fetch.destination = 2;
  ALU sum;
  sum.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
  sum.vector_dest = 3;
  sum.vector_mask = 0b1111;
  sum.src1_register = 3;
  sum.src2_register = 2;
  ALU next;
  next.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
  next.vector_dest = 0;
  next.vector_mask = 0b0001;
  next.src1_register = 0;
  next.src2_register = 0;
  next.src2_temp = false;
  Program program;
  program.Add(shader_test::LoopStart(7, 3));
  program.Add(shader_test::Exec(0, 3, shader_test::Sequence({true, false, false})));
  program.Add(shader_test::LoopEnd(7, 1));
  program.Add(shader_test::Exec(3, 1, shader_test::Sequence({false}), true));
  program.AddBody(fetch);
  program.AddBody(sum);
  program.AddBody(next);
  program.AddBody(MakeMove(0, true, 3, true));
  shader_test::Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {kIterations}}};
  fixture.elements = {{ShaderUsage::kPosition, 0, 2}};
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}, {ShaderUsage::kTexCoord, 1, 1}};

  const std::vector<u32> words = MakeBufferWords(4 * kIterations);
  const std::vector<std::vector<Float4>> vertices =
      RunBufferDraw(program, fixture, {{1.0f, 1.0f, 1.0f, 1.0f}}, words, 1);
  REQUIRE(vertices.size() == 1);
  for (u32 component = 0; component < 4; ++component) {
    f32 expected = 0.0f;
    for (u32 i = 0; i < kIterations; ++i) {
      expected += std::bit_cast<f32>(words[4 * i + component]);
    }
    CHECK(vertices[0][1][component] == expected);
  }
}
