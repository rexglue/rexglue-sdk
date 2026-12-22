/**
 * @file        tests/unit/gpu/primitive_conversion_test.cpp
 * @brief       Host indices of quad strips, polygons, 2D strips and tessellated lines from the
 *              primitive processor.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::gpu::PrimitiveProcessor;
using rex::test::RecordingPrimitiveProcessor;
using rex::test::TestSharedMemory;
using rex::xenos::Endian;
using rex::xenos::IndexFormat;
using rex::xenos::PrimitiveType;
using rex::xenos::SourceSelect;
using rex::xenos::TessellationMode;

constexpr u32 kIndexBase = 0x3000;
constexpr u32 kReset16 = 0xFFFF;
constexpr u32 kReset32 = 0x123456;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct MemoryFixture {
  MemoryFixture() { rex::test::ReleaseTestMemory(); }
  ~MemoryFixture() { rex::test::ReleaseTestMemory(); }
};

struct Draw {
  PrimitiveType type = PrimitiveType::kNone;
  SourceSelect source = SourceSelect::kDMA;
  IndexFormat format = IndexFormat::kInt16;
  Endian endian = Endian::kNone;
  /** Host values of DMA indices, swapped by endian in guest memory, or of immediate indices. */
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers leave it out
  std::vector<u32> indices = {};
  /** Auto indexed vertex count. */
  u32 count = 0;
  bool reset = false;
  u32 reset_index = kReset16;
  /** PA_SU_SC_MODE_CNTL::provoking_vtx_last. */
  bool last = false;
  bool fans_supported = false;
  bool convert_quad_lists = false;
  bool full_32bit_indices = true;
  bool tessellated = false;
  TessellationMode mode = TessellationMode::kDiscrete;
  /** Whether the host tessellates lines. */
  bool line_tessellation = false;
  /** Whether the vertex shader expands points and rectangles. */
  bool expand_in_vertex_shader = false;
  /** Immediate index dwords the packet lacks. */
  u32 missing_dwords = 0;
};

struct Outcome {
  bool processed = false;
  PrimitiveProcessor::ProcessingResult result{};
  /** Host indices, sequential for auto indexed draws without an index buffer. */
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers leave it out
  std::vector<u32> indices = {};
};

std::vector<u32> ReadHostIndices(const RecordingPrimitiveProcessor& processor,
                                 const PrimitiveProcessor::ProcessingResult& result,
                                 const rex::kernel::GuestAddressSpace& memory) {
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers leave it out
  std::vector<u32> indices = {};
  switch (result.index_buffer_type) {
    case PrimitiveProcessor::kNone:
      for (u32 i = 0; i < result.host_draw_vertex_count; ++i) {
        indices.push_back(i);
      }
      break;
    case PrimitiveProcessor::kGuestDMA:
      for (u32 i = 0; i < result.host_draw_vertex_count; ++i) {
        if (result.host_index_format == IndexFormat::kInt16) {
          indices.push_back(
              rex::xenos::GPUSwap(memory.TranslatePhysical<const u16*>(result.guest_index_base)[i],
                                  result.host_shader_index_endian));
        } else {
          indices.push_back(
              rex::xenos::GPUSwap(memory.TranslatePhysical<const u32*>(result.guest_index_base)[i],
                                  result.host_shader_index_endian));
        }
      }
      break;
    case PrimitiveProcessor::kHostConverted:
      if (result.host_index_format == IndexFormat::kInt32) {
        const bool factors = result.IsTessellated() &&
                             result.tessellation_mode == TessellationMode::kAdaptive &&
                             !result.host_tessellation_factors_24bit;
        for (const u32 index : processor.ReadConvertedIndices32(result)) {
          indices.push_back(rex::xenos::GPUSwap(index, result.host_shader_index_endian) &
                            (factors ? UINT32_MAX : 0xFFFFFF));
        }
        break;
      }
      [[fallthrough]];
    default:
      for (const u16 index : processor.ReadIndices(result)) {
        indices.push_back(index);
      }
      break;
  }
  return indices;
}

/** The dwords of immediate indices after byte swapping the packet. */
std::vector<u32> PackImmediateIndices(const Draw& draw) {
  std::vector<u32> dwords = draw.indices;
  if (draw.format == IndexFormat::kInt16) {
    dwords.assign((draw.indices.size() + 1) / 2, 0);
    for (size_t i = 0; i < draw.indices.size(); ++i) {
      dwords[i / 2] |= draw.indices[i] << (i % 2 * 16);
    }
  }
  dwords.resize(dwords.size() - draw.missing_dwords);
  return dwords;
}

/** Processes each draw in order with one processor, so later draws may reuse cached indices. */
std::vector<Outcome> ProcessDraws(const std::vector<Draw>& draws, size_t* conversions = nullptr) {
  XenosOwner settings;
  REQUIRE(
      settings.force_convert_quad_lists_to_triangle_lists.Set(draws.front().convert_quad_lists));
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  RecordingPrimitiveProcessor processor(*registers, settings, title, shared);
  processor.allow_32bit_conversions = true;
  REQUIRE(processor.Init(draws.front().fans_supported, draws.front().full_32bit_indices,
                         draws.front().line_tessellation, !draws.front().expand_in_vertex_shader));

  std::vector<Outcome> outcomes;
  for (const Draw& draw : draws) {
    if (draw.source == SourceSelect::kImmediate) {
      // Draws with immediate indices leave guest memory unread.
      std::memset(memory.TranslatePhysical<u8*>(kIndexBase), 0xA5, 0x1000);
    } else if (draw.format == IndexFormat::kInt16) {
      auto* guest = memory.TranslatePhysical<u16*>(kIndexBase);
      for (size_t i = 0; i < draw.indices.size(); ++i) {
        guest[i] = rex::xenos::GPUSwap(static_cast<u16>(draw.indices[i]), draw.endian);
      }
    } else {
      auto* guest = memory.TranslatePhysical<u32*>(kIndexBase);
      for (size_t i = 0; i < draw.indices.size(); ++i) {
        guest[i] = rex::xenos::GPUSwap(draw.indices[i], draw.endian);
      }
    }
    const u32 count = draw.source == SourceSelect::kAutoIndex
                          ? draw.count
                          : static_cast<u32>(draw.indices.size());
    rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = draw.type;
    initiator.source_select = draw.source;
    initiator.major_mode = rex::xenos::MajorMode::kExplicit;
    initiator.index_size = draw.format;
    initiator.num_indices = count;
    (*registers)[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
    rex::xenos::reg::VGT_DMA_SIZE dma_size{};
    dma_size.num_words = count;
    dma_size.swap_mode = draw.endian;
    (*registers)[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;
    (*registers)[rex::xenos::Register::VGT_DMA_BASE] = kIndexBase;
    rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
    mode.multi_prim_ib_ena = draw.reset;
    mode.provoking_vtx_last = draw.last;
    (*registers)[rex::xenos::Register::PA_SU_SC_MODE_CNTL] = mode.value;
    rex::xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX reset{};
    reset.reset_indx = draw.reset_index;
    (*registers)[rex::xenos::Register::VGT_MULTI_PRIM_IB_RESET_INDX] = reset.value;
    rex::xenos::reg::VGT_OUTPUT_PATH_CNTL path{};
    path.path_select = draw.tessellated ? rex::xenos::VGTOutputPath::kTessellationEnable
                                        : rex::xenos::VGTOutputPath::kVertexReuse;
    (*registers)[rex::xenos::Register::VGT_OUTPUT_PATH_CNTL] = path.value;
    rex::xenos::reg::VGT_HOS_CNTL hos{};
    hos.tess_mode = draw.mode;
    (*registers)[rex::xenos::Register::VGT_HOS_CNTL] = hos.value;

    Outcome& outcome = outcomes.emplace_back();
    outcome.processed = draw.source == SourceSelect::kImmediate
                            ? processor.Process(outcome.result, PackImmediateIndices(draw))
                            : processor.Process(outcome.result);
    if (outcome.processed) {
      outcome.indices = ReadHostIndices(processor, outcome.result, memory);
    }
  }
  if (conversions) {
    *conversions = processor.Conversions();
  }
  return outcomes;
}

Outcome ProcessDraw(const Draw& draw) {
  return ProcessDraws({draw}).front();
}

}  // namespace

REX_TEST_CASE_METHOD(MemoryFixture,
                     "An auto indexed quad strip is drawn as a triangle list of its quads",
                     "[gpu]") {
  // Quad i is (2i, 2i + 1, 2i + 3, 2i + 2), and the seventh vertex starts no quad.
  const Outcome outcome = ProcessDraw(
      {.type = PrimitiveType::kQuadStrip, .source = SourceSelect::kAutoIndex, .count = 7});
  REQUIRE(outcome.processed);
  CHECK(outcome.result.guest_primitive_type == PrimitiveType::kQuadStrip);
  CHECK(outcome.result.host_primitive_type == PrimitiveType::kTriangleList);
  CHECK(outcome.result.host_vertex_shader_type == rex::gpu::Shader::HostVertexShaderType::kVertex);
  CHECK(outcome.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
  CHECK_FALSE(outcome.result.host_primitive_reset_enabled);
  CHECK(outcome.indices == std::vector<u32>{0, 1, 3, 0, 3, 2, 2, 3, 5, 2, 5, 4});

  // Fewer than four vertices make no quad.
  for (const u32 count : {0u, 1u, 2u, 3u}) {
    CAPTURE(count);
    const Outcome empty = ProcessDraw(
        {.type = PrimitiveType::kQuadStrip, .source = SourceSelect::kAutoIndex, .count = count});
    REQUIRE(empty.processed);
    CHECK(empty.result.host_draw_vertex_count == 0);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A 16 bit quad strip is converted per primitive between reset indices",
                     "[gpu]") {
  const Outcome plain =
      ProcessDraw({.type = PrimitiveType::kQuadStrip, .indices = {10, 11, 12, 13, 14, 15}});
  REQUIRE(plain.processed);
  CHECK(plain.result.host_primitive_type == PrimitiveType::kTriangleList);
  CHECK(plain.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
  CHECK(plain.result.host_index_format == IndexFormat::kInt16);
  CHECK(plain.indices == std::vector<u32>{10, 11, 13, 10, 13, 12, 12, 13, 15, 12, 15, 14});

  // The three index strip between the resets makes no quad, and the odd tail is dropped.
  const Outcome reset =
      ProcessDraw({.type = PrimitiveType::kQuadStrip,
                   .indices = {10, 11, 12, 13, kReset16, 20, 21, 22, kReset16, 30, 31, 32, 33, 34},
                   .reset = true});
  REQUIRE(reset.processed);
  CHECK_FALSE(reset.result.host_primitive_reset_enabled);
  CHECK(reset.indices == std::vector<u32>{10, 11, 13, 10, 13, 12, 30, 31, 33, 30, 33, 32});

  // Without multi_prim_ib_ena, 0xFFFF is a vertex index.
  const Outcome no_reset =
      ProcessDraw({.type = PrimitiveType::kQuadStrip, .indices = {10, 11, 12, kReset16, 14, 15}});
  REQUIRE(no_reset.processed);
  CHECK(no_reset.indices ==
        std::vector<u32>{10, 11, kReset16, 10, kReset16, 12, 12, kReset16, 15, 12, 15, 14});
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A 32 bit quad strip is converted with the reset index in the low 24 bits",
                     "[gpu]") {
  const std::vector<u32> indices = {
      0x10000, 0x10001, 0x10002, 0x10003, 0x10004, 0x10005, 0xFF000000 | kReset32,
      0x20000, 0x20001, 0x20002, 0x20003};
  const std::vector<u32> want = {0x10000, 0x10001, 0x10003, 0x10000, 0x10003, 0x10002,
                                 0x10002, 0x10003, 0x10005, 0x10002, 0x10005, 0x10004,
                                 0x20000, 0x20001, 0x20003, 0x20000, 0x20003, 0x20002};
  for (const bool full_32bit_indices : {true, false}) {
    for (const Endian endian : {Endian::kNone, Endian::k8in32, Endian::k16in32}) {
      CAPTURE(full_32bit_indices, static_cast<u32>(endian));
      const Outcome outcome = ProcessDraw({.type = PrimitiveType::kQuadStrip,
                                           .format = IndexFormat::kInt32,
                                           .endian = endian,
                                           .indices = indices,
                                           .reset = true,
                                           .reset_index = kReset32,
                                           .full_32bit_indices = full_32bit_indices});
      REQUIRE(outcome.processed);
      CHECK(outcome.result.host_primitive_type == PrimitiveType::kTriangleList);
      CHECK(outcome.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
      CHECK(outcome.result.host_index_format == IndexFormat::kInt32);
      CHECK(outcome.indices == want);
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "A polygon is drawn as a triangle fan", "[gpu]") {
  const Outcome auto_indexed = ProcessDraw(
      {.type = PrimitiveType::kPolygon, .source = SourceSelect::kAutoIndex, .count = 5});
  REQUIRE(auto_indexed.processed);
  CHECK(auto_indexed.result.guest_primitive_type == PrimitiveType::kPolygon);
  CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kTriangleList);
  CHECK(auto_indexed.result.index_buffer_type == PrimitiveProcessor::kHostBuiltinForAuto);
  // The flat color is from the first vertex of the polygon.
  CHECK(auto_indexed.indices == std::vector<u32>{0, 1, 2, 0, 2, 3, 0, 3, 4});

  const Outcome reset = ProcessDraw({.type = PrimitiveType::kPolygon,
                                     .indices = {10, 11, 12, 13, kReset16, 20, 21, 22},
                                     .reset = true});
  REQUIRE(reset.processed);
  CHECK(reset.result.host_primitive_type == PrimitiveType::kTriangleList);
  CHECK(reset.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
  CHECK_FALSE(reset.result.host_primitive_reset_enabled);
  CHECK(reset.indices == std::vector<u32>{10, 11, 12, 10, 12, 13, 20, 21, 22});

  // A host that draws fans draws the polygon as one.
  const Outcome host_fan = ProcessDraw({.type = PrimitiveType::kPolygon,
                                        .source = SourceSelect::kAutoIndex,
                                        .count = 5,
                                        .fans_supported = true});
  REQUIRE(host_fan.processed);
  CHECK(host_fan.result.host_primitive_type == PrimitiveType::kTriangleFan);
  CHECK(host_fan.result.index_buffer_type == PrimitiveProcessor::kNone);
  CHECK(host_fan.result.host_draw_vertex_count == 5);
}

REX_TEST_CASE_METHOD(MemoryFixture, "A tessellated quad strip is drawn as a quad list of its quads",
                     "[gpu]") {
  using HostVertexShaderType = rex::gpu::Shader::HostVertexShaderType;
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    const Outcome auto_indexed = ProcessDraw({.type = PrimitiveType::kQuadStrip,
                                              .source = SourceSelect::kAutoIndex,
                                              .count = 7,
                                              .tessellated = true,
                                              .mode = mode});
    REQUIRE(auto_indexed.processed);
    CHECK(auto_indexed.result.guest_primitive_type == PrimitiveType::kQuadStrip);
    CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kQuadList);
    CHECK(auto_indexed.result.host_vertex_shader_type ==
          HostVertexShaderType::kQuadDomainCPIndexed);
    CHECK(auto_indexed.result.tessellation_mode == mode);
    CHECK(auto_indexed.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
    CHECK(auto_indexed.indices == std::vector<u32>{0, 1, 3, 2, 2, 3, 5, 4});

    const Outcome reset = ProcessDraw(
        {.type = PrimitiveType::kQuadStrip,
         .indices = {10, 11, 12, 13, kReset16, 20, 21, 22, kReset16, 30, 31, 32, 33, 34},
         .reset = true,
         .tessellated = true,
         .mode = mode});
    REQUIRE(reset.processed);
    CHECK(reset.result.host_primitive_type == PrimitiveType::kQuadList);
    CHECK_FALSE(reset.result.host_primitive_reset_enabled);
    CHECK(reset.indices == std::vector<u32>{10, 11, 13, 12, 30, 31, 33, 32});

    for (const bool full_32bit_indices : {true, false}) {
      CAPTURE(full_32bit_indices);
      const Outcome wide =
          ProcessDraw({.type = PrimitiveType::kQuadStrip,
                       .format = IndexFormat::kInt32,
                       .endian = Endian::k8in32,
                       .indices = {0x10000, 0x10001, 0x10002, 0x10003, 0x10004, 0x10005,
                                   0xFF000000 | kReset32, 0x20000, 0x20001, 0x20002, 0x20003},
                       .reset = true,
                       .reset_index = kReset32,
                       .full_32bit_indices = full_32bit_indices,
                       .tessellated = true,
                       .mode = mode});
      REQUIRE(wide.processed);
      CHECK(wide.result.host_index_format == IndexFormat::kInt32);
      CHECK(wide.indices == std::vector<u32>{0x10000, 0x10001, 0x10003, 0x10002, 0x10002, 0x10003,
                                             0x10005, 0x10004, 0x20000, 0x20001, 0x20003, 0x20002});
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A quad strip drawn with and without tessellation is converted for each",
                     "[gpu]") {
  const std::vector<u32> indices = {10, 11, 12, 13, 14, 15};
  size_t conversions = 0;
  const std::vector<Outcome> outcomes =
      ProcessDraws({{.type = PrimitiveType::kQuadStrip, .indices = indices, .tessellated = true},
                    {.type = PrimitiveType::kQuadStrip, .indices = indices},
                    {.type = PrimitiveType::kQuadStrip, .indices = indices, .tessellated = true}},
                   &conversions);
  for (const Outcome& outcome : outcomes) {
    REQUIRE(outcome.processed);
  }
  CHECK(outcomes[0].indices == std::vector<u32>{10, 11, 13, 12, 12, 13, 15, 14});
  CHECK(outcomes[1].indices == std::vector<u32>{10, 11, 13, 10, 13, 12, 12, 13, 15, 12, 15, 14});
  CHECK(outcomes[2].indices == outcomes[0].indices);
  CHECK(conversions == 2);
}

REX_TEST_CASE_METHOD(MemoryFixture, "2D line and triangle strips are drawn as 3D strips", "[gpu]") {
  const Outcome lines = ProcessDraw(
      {.type = PrimitiveType::k2DLineStrip, .source = SourceSelect::kAutoIndex, .count = 4});
  REQUIRE(lines.processed);
  CHECK(lines.result.guest_primitive_type == PrimitiveType::k2DLineStrip);
  CHECK(lines.result.host_primitive_type == PrimitiveType::kLineStrip);
  CHECK(lines.result.host_vertex_shader_type == rex::gpu::Shader::HostVertexShaderType::kVertex);
  CHECK(lines.result.index_buffer_type == PrimitiveProcessor::kNone);
  CHECK(lines.result.host_draw_vertex_count == 4);

  // A 0xFFFF reset index goes to the host unchanged.
  const Outcome triangles = ProcessDraw(
      {.type = PrimitiveType::k2DTriStrip, .indices = {0, 1, 2, kReset16, 3, 4, 5}, .reset = true});
  REQUIRE(triangles.processed);
  CHECK(triangles.result.guest_primitive_type == PrimitiveType::k2DTriStrip);
  CHECK(triangles.result.host_primitive_type == PrimitiveType::kTriangleStrip);
  CHECK(triangles.result.index_buffer_type == PrimitiveProcessor::kGuestDMA);
  CHECK(triangles.result.host_primitive_reset_enabled);
  CHECK(triangles.indices == std::vector<u32>{0, 1, 2, kReset16, 3, 4, 5});

  // Another reset index is replaced with 0xFFFF.
  const Outcome replaced = ProcessDraw({.type = PrimitiveType::k2DLineStrip,
                                        .indices = {0, 1, 2, 0x1234, 3, 4},
                                        .reset = true,
                                        .reset_index = 0x1234});
  REQUIRE(replaced.processed);
  CHECK(replaced.result.host_primitive_type == PrimitiveType::kLineStrip);
  CHECK(replaced.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
  CHECK(replaced.result.host_primitive_reset_enabled);
  CHECK(replaced.indices == std::vector<u32>{0, 1, 2, kReset16, 3, 4});
}

REX_TEST_CASE_METHOD(MemoryFixture, "A tessellated line list is drawn as two control point patches",
                     "[gpu]") {
  using HostVertexShaderType = rex::gpu::Shader::HostVertexShaderType;
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    const Outcome auto_indexed = ProcessDraw({.type = PrimitiveType::kLineList,
                                              .source = SourceSelect::kAutoIndex,
                                              .count = 6,
                                              .tessellated = true,
                                              .mode = mode,
                                              .line_tessellation = true});
    REQUIRE(auto_indexed.processed);
    CHECK(auto_indexed.result.guest_primitive_type == PrimitiveType::kLineList);
    CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kLineList);
    CHECK(auto_indexed.result.host_vertex_shader_type ==
          HostVertexShaderType::kLineDomainCPIndexed);
    CHECK(auto_indexed.result.tessellation_mode == mode);
    CHECK(auto_indexed.result.index_buffer_type == PrimitiveProcessor::kNone);
    CHECK(auto_indexed.result.host_draw_vertex_count == 6);

    const Outcome indexed = ProcessDraw({.type = PrimitiveType::kLineList,
                                         .indices = {10, 11, 12, 13},
                                         .tessellated = true,
                                         .mode = mode,
                                         .line_tessellation = true});
    REQUIRE(indexed.processed);
    CHECK(indexed.result.host_primitive_type == PrimitiveType::kLineList);
    CHECK(indexed.result.index_buffer_type == PrimitiveProcessor::kGuestDMA);
    CHECK(indexed.indices == std::vector<u32>{10, 11, 12, 13});
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A tessellated line strip is drawn as the line list of its lines", "[gpu]") {
  using HostVertexShaderType = rex::gpu::Shader::HostVertexShaderType;
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    const Outcome auto_indexed = ProcessDraw({.type = PrimitiveType::kLineStrip,
                                              .source = SourceSelect::kAutoIndex,
                                              .count = 4,
                                              .tessellated = true,
                                              .mode = mode,
                                              .line_tessellation = true});
    REQUIRE(auto_indexed.processed);
    CHECK(auto_indexed.result.guest_primitive_type == PrimitiveType::kLineStrip);
    CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kLineList);
    CHECK(auto_indexed.result.host_vertex_shader_type ==
          HostVertexShaderType::kLineDomainCPIndexed);
    CHECK(auto_indexed.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
    CHECK(auto_indexed.result.host_index_format == IndexFormat::kInt16);
    CHECK_FALSE(auto_indexed.result.host_primitive_reset_enabled);
    CHECK(auto_indexed.indices == std::vector<u32>{0, 1, 1, 2, 2, 3});

    // A single vertex makes no line.
    for (const u32 count : {0u, 1u}) {
      CAPTURE(count);
      const Outcome empty = ProcessDraw({.type = PrimitiveType::kLineStrip,
                                         .source = SourceSelect::kAutoIndex,
                                         .count = count,
                                         .tessellated = true,
                                         .mode = mode,
                                         .line_tessellation = true});
      REQUIRE(empty.processed);
      CHECK(empty.result.host_draw_vertex_count == 0);
    }

    // The one vertex strip between the resets makes no line.
    const Outcome reset = ProcessDraw({.type = PrimitiveType::kLineStrip,
                                       .indices = {10, 11, 12, kReset16, 20, kReset16, 30, 31},
                                       .reset = true,
                                       .tessellated = true,
                                       .mode = mode,
                                       .line_tessellation = true});
    REQUIRE(reset.processed);
    CHECK(reset.result.host_primitive_type == PrimitiveType::kLineList);
    CHECK(reset.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
    CHECK(reset.result.host_index_format == IndexFormat::kInt16);
    CHECK_FALSE(reset.result.host_primitive_reset_enabled);
    CHECK(reset.indices == std::vector<u32>{10, 11, 11, 12, 30, 31});

    for (const bool full_32bit_indices : {true, false}) {
      CAPTURE(full_32bit_indices);
      const Outcome wide = ProcessDraw(
          {.type = PrimitiveType::kLineStrip,
           .format = IndexFormat::kInt32,
           .endian = Endian::k8in32,
           .indices = {0x10000, 0x10001, 0x10002, 0xFF000000 | kReset32, 0x20000, 0x20001},
           .reset = true,
           .reset_index = kReset32,
           .full_32bit_indices = full_32bit_indices,
           .tessellated = true,
           .mode = mode,
           .line_tessellation = true});
      REQUIRE(wide.processed);
      CHECK(wide.result.host_index_format == IndexFormat::kInt32);
      CHECK(wide.indices == std::vector<u32>{0x10000, 0x10001, 0x10001, 0x10002, 0x20000, 0x20001});
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A line strip drawn with and without tessellation is converted only for it",
                     "[gpu]") {
  const std::vector<u32> indices = {10, 11, 12};
  size_t conversions = 0;
  const std::vector<Outcome> outcomes =
      ProcessDraws({{.type = PrimitiveType::kLineStrip,
                     .indices = indices,
                     .tessellated = true,
                     .line_tessellation = true},
                    {.type = PrimitiveType::kLineStrip, .indices = indices},
                    {.type = PrimitiveType::kLineStrip, .indices = indices, .tessellated = true}},
                   &conversions);
  for (const Outcome& outcome : outcomes) {
    REQUIRE(outcome.processed);
  }
  CHECK(outcomes[0].indices == std::vector<u32>{10, 11, 11, 12});
  CHECK(outcomes[1].result.host_primitive_type == PrimitiveType::kLineStrip);
  CHECK(outcomes[1].result.index_buffer_type == PrimitiveProcessor::kGuestDMA);
  CHECK(outcomes[1].indices == indices);
  CHECK(outcomes[2].indices == outcomes[0].indices);
  CHECK(conversions == 1);
}

REX_TEST_CASE_METHOD(MemoryFixture, "A tessellated line patch is drawn from its index or factor",
                     "[gpu]") {
  using HostVertexShaderType = rex::gpu::Shader::HostVertexShaderType;
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    const Outcome auto_indexed = ProcessDraw({.type = PrimitiveType::kLinePatch,
                                              .source = SourceSelect::kAutoIndex,
                                              .count = 3,
                                              .tessellated = true,
                                              .mode = mode,
                                              .line_tessellation = true});
    REQUIRE(auto_indexed.processed);
    CHECK(auto_indexed.result.guest_primitive_type == PrimitiveType::kLinePatch);
    CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kLinePatch);
    CHECK(auto_indexed.result.host_vertex_shader_type ==
          HostVertexShaderType::kLineDomainPatchIndexed);
    CHECK(auto_indexed.result.index_buffer_type == PrimitiveProcessor::kNone);
    CHECK(auto_indexed.result.host_draw_vertex_count == 3);
  }

  // Per edge factors are one 32 bit float per line patch.
  const std::vector<u32> factors = {0x3F800000, 0x40400000, 0x40E00000};
  for (const bool full_32bit_indices : {true, false}) {
    CAPTURE(full_32bit_indices);
    const Outcome adaptive = ProcessDraw({.type = PrimitiveType::kLinePatch,
                                          .format = IndexFormat::kInt32,
                                          .endian = Endian::k8in32,
                                          .indices = factors,
                                          .full_32bit_indices = full_32bit_indices,
                                          .tessellated = true,
                                          .mode = TessellationMode::kAdaptive,
                                          .line_tessellation = true});
    REQUIRE(adaptive.processed);
    CHECK(adaptive.result.host_primitive_type == PrimitiveType::kLinePatch);
    CHECK(adaptive.result.host_vertex_shader_type == HostVertexShaderType::kLineDomainPatchIndexed);
    CHECK(adaptive.result.tessellation_mode == TessellationMode::kAdaptive);
    CHECK(adaptive.result.host_draw_vertex_count == 3);
    CHECK(adaptive.result.host_tessellation_factors_24bit == !full_32bit_indices);
    CHECK(adaptive.indices ==
          (full_32bit_indices ? factors : std::vector<u32>{0x3F8000, 0x404000, 0x40E000}));
  }
}

#ifdef NDEBUG
// Debug asserts on unsupported primitive types.
REX_TEST_CASE_METHOD(MemoryFixture, "2D rectangle lists are dropped", "[gpu]") {
  for (const PrimitiveType type :
       {PrimitiveType::k2DCopyRectListV0, PrimitiveType::k2DCopyRectListV3,
        PrimitiveType::k2DFillRectList}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(
        ProcessDraw({.type = type, .source = SourceSelect::kAutoIndex, .count = 3}).processed);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "Adaptive tessellation of quad strips and polygons is dropped",
                     "[gpu]") {
  // Per edge factors come only with patches.
  CHECK_FALSE(ProcessDraw({.type = PrimitiveType::kQuadStrip,
                           .format = IndexFormat::kInt32,
                           .indices = {0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000},
                           .tessellated = true,
                           .mode = TessellationMode::kAdaptive})
                  .processed);
  CHECK_FALSE(ProcessDraw({.type = PrimitiveType::kPolygon,
                           .source = SourceSelect::kAutoIndex,
                           .count = 5,
                           .tessellated = true})
                  .processed);
}

REX_TEST_CASE_METHOD(MemoryFixture, "Tessellated lines are dropped without host line tessellation",
                     "[gpu]") {
  for (const PrimitiveType type :
       {PrimitiveType::kLineList, PrimitiveType::kLineStrip, PrimitiveType::kLinePatch}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(ProcessDraw({.type = type,
                             .source = SourceSelect::kAutoIndex,
                             .count = 4,
                             .tessellated = true,
                             .mode = TessellationMode::kContinuous})
                    .processed);
  }
  // Per edge factors come only with patches.
  for (const PrimitiveType type : {PrimitiveType::kLineList, PrimitiveType::kLineStrip}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(ProcessDraw({.type = type,
                             .format = IndexFormat::kInt32,
                             .indices = {0x3F800000, 0x3F800000},
                             .tessellated = true,
                             .mode = TessellationMode::kAdaptive,
                             .line_tessellation = true})
                    .processed);
  }
}
#endif

REX_TEST_CASE_METHOD(MemoryFixture, "Converted triangles have the vertex of the flat color first",
                     "[gpu]") {
  struct Case {
    PrimitiveType type;
    std::vector<u32> first;
    std::vector<u32> last;
  };
  const Case cases[] = {
      {PrimitiveType::kTriangleFan, {1, 2, 0, 2, 3, 0}, {2, 0, 1, 3, 0, 2}},
      {PrimitiveType::kPolygon, {0, 1, 2, 0, 2, 3}, {0, 1, 2, 0, 2, 3}},
      // Split where both triangles have it.
      {PrimitiveType::kQuadList, {0, 1, 2, 0, 2, 3}, {3, 0, 1, 3, 1, 2}},
      {PrimitiveType::kQuadStrip, {0, 1, 3, 0, 3, 2}, {3, 0, 1, 3, 2, 0}},
  };
  for (const Case& c : cases) {
    for (const bool last : {false, true}) {
      CAPTURE(static_cast<u32>(c.type), last);
      const Outcome auto_indexed = ProcessDraw({.type = c.type,
                                                .source = SourceSelect::kAutoIndex,
                                                .count = 4,
                                                .last = last,
                                                .convert_quad_lists = true});
      REQUIRE(auto_indexed.processed);
      CHECK(auto_indexed.result.host_primitive_type == PrimitiveType::kTriangleList);
      CHECK(auto_indexed.indices == (last ? c.last : c.first));
      const Outcome indexed = ProcessDraw(
          {.type = c.type, .indices = {0, 1, 2, 3}, .last = last, .convert_quad_lists = true});
      REQUIRE(indexed.processed);
      CHECK(indexed.indices == (last ? c.last : c.first));
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "Immediate indices draw like the same indices in memory",
                     "[gpu]") {
  const std::vector<std::vector<u32>> lists = {
      {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11},
      {0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7},
      {3, 2, 1, 7, 6, 5, 4, 5, 6, 7, 8, 9, 0xFFFF, 1, 2, 3, 4, 7, 9, 8, 2},
      {5},
      {}};
  for (const PrimitiveType type :
       {PrimitiveType::kPointList, PrimitiveType::kLineList, PrimitiveType::kLineStrip,
        PrimitiveType::kTriangleList, PrimitiveType::kTriangleFan, PrimitiveType::kTriangleStrip,
        PrimitiveType::kRectangleList, PrimitiveType::kLineLoop, PrimitiveType::kQuadList,
        PrimitiveType::kQuadStrip, PrimitiveType::kPolygon}) {
    for (const IndexFormat format : {IndexFormat::kInt16, IndexFormat::kInt32}) {
      for (const u32 reset_index : {0xFFFFu, 7u}) {
        for (const bool full_32bit_indices : {true, false}) {
          for (const std::vector<u32>& indices : lists) {
            CAPTURE(static_cast<u32>(type), static_cast<u32>(format), reset_index,
                    full_32bit_indices, indices);
            Draw draw = {.type = type,
                         .format = format,
                         .indices = indices,
                         .reset = true,
                         .reset_index = reset_index,
                         .convert_quad_lists = true,
                         .full_32bit_indices = full_32bit_indices};
            const Outcome dma = ProcessDraw(draw);
            draw.source = SourceSelect::kImmediate;
            // The endian of an earlier DMA draw stays in the register.
            draw.endian = Endian::k8in32;
            const Outcome immediate = ProcessDraw(draw);
            REQUIRE(dma.processed);
            REQUIRE(immediate.processed);
            CHECK(immediate.indices == dma.indices);
            CHECK(immediate.result.host_draw_vertex_count == dma.result.host_draw_vertex_count);
            if (immediate.result.host_draw_vertex_count) {
              CHECK(immediate.result.host_primitive_type == dma.result.host_primitive_type);
              CHECK(immediate.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
              CHECK(immediate.result.host_shader_index_endian == Endian::kNone);
              CHECK(immediate.result.host_primitive_reset_enabled ==
                    dma.result.host_primitive_reset_enabled);
            }
          }
        }
      }
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "Immediate indices are read for every draw", "[gpu]") {
  Draw draw = {.type = PrimitiveType::kTriangleFan, .source = SourceSelect::kImmediate};
  draw.indices.resize(4096, 1);
  Draw other = draw;
  other.indices.assign(4096, 2);
  const std::vector<Outcome> outcomes = ProcessDraws({draw, other});
  REQUIRE(outcomes[0].processed);
  REQUIRE(outcomes[1].processed);
  CHECK(outcomes[0].indices == std::vector<u32>(size_t{4094} * 3, 1));
  CHECK(outcomes[1].indices == std::vector<u32>(size_t{4094} * 3, 2));
}

REX_TEST_CASE_METHOD(MemoryFixture, "Immediate edge factors keep their bits", "[gpu]") {
  const std::vector<u32> factors = {0x3F800000, 0x40400000, 0x40E00000};
  for (const bool full_32bit_indices : {true, false}) {
    CAPTURE(full_32bit_indices);
    const Outcome adaptive = ProcessDraw({.type = PrimitiveType::kTrianglePatch,
                                          .source = SourceSelect::kImmediate,
                                          .format = IndexFormat::kInt32,
                                          .indices = factors,
                                          .full_32bit_indices = full_32bit_indices,
                                          .tessellated = true,
                                          .mode = TessellationMode::kAdaptive});
    REQUIRE(adaptive.processed);
    CHECK(adaptive.indices ==
          (full_32bit_indices ? factors : std::vector<u32>{0x3F8000, 0x404000, 0x40E000}));
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "Immediate indices that cannot be drawn are refused", "[gpu]") {
  // The packet holds fewer indices than the draw.
  for (const IndexFormat format : {IndexFormat::kInt16, IndexFormat::kInt32}) {
    CAPTURE(static_cast<u32>(format));
    CHECK_FALSE(ProcessDraw({.type = PrimitiveType::kTriangleList,
                             .source = SourceSelect::kImmediate,
                             .format = format,
                             .indices = {0, 1, 2},
                             .missing_dwords = 1})
                    .processed);
  }
  // The vertex shader loads the indices of expanded primitives from guest memory.
  for (const PrimitiveType type : {PrimitiveType::kPointList, PrimitiveType::kRectangleList}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(ProcessDraw({.type = type,
                             .source = SourceSelect::kImmediate,
                             .indices = {0, 1, 2},
                             .expand_in_vertex_shader = true})
                    .processed);
  }
}
