/**
 * @file        tests/unit/gpu/geometry_shader_distances_test.cpp
 * @brief       Keys and clip and cull distances of the built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cmath>
#include <utility>
#include <vector>

#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/geometry_shader.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/builtin_geometry_shader.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

using rex::f32;
using rex::u32;
using rex::gpu::GeometryShaderKey;
using rex::gpu::GetCommonGeometryShaderKey;
using rex::gpu::GetGeometryShaderDistanceCounts;
using rex::gpu::GetGeometryShaderType;
using rex::gpu::GetVertexDistanceModes;
using rex::gpu::PipelineGeometryShader;
using rex::gpu::Shader;
using rex::gpu::SPIRVBuilder;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::vulkan::BuildPrimitiveCullCondition;

namespace {

/** Builder that can evaluate a bool expression of constants and logical ops. */
class EvaluatingBuilder : public SPIRVBuilder {
 public:
  EvaluatingBuilder() : SPIRVBuilder(spv::Spv_1_0, 0, nullptr) { makeEntryPoint("main"); }

  bool Evaluate(spv::Id id) const {
    const spv::Instruction& instruction = *module.getInstruction(id);
    switch (instruction.getOpCode()) {
      case spv::Op::OpConstantTrue:
        return true;
      case spv::Op::OpConstantFalse:
        return false;
      case spv::Op::OpLogicalAnd:
        return Evaluate(instruction.getIdOperand(0)) && Evaluate(instruction.getIdOperand(1));
      case spv::Op::OpLogicalOr:
        return Evaluate(instruction.getIdOperand(0)) || Evaluate(instruction.getIdOperand(1));
      default:
        FAIL("unexpected opcode " << static_cast<u32>(instruction.getOpCode()));
        return false;
    }
  }
};

/** negative[distance][vertex] is whether that cull distance is negative at that vertex. */
bool IsCulled(const std::vector<std::vector<bool>>& negative, u32 distance_first = 0) {
  EvaluatingBuilder builder;
  spv::Id condition =
      BuildPrimitiveCullCondition(builder, distance_first, u32(negative.size()),
                                  u32(negative[0].size()), [&](u32 distance, u32 vertex) {
                                    return builder.makeBoolConstant(negative[distance][vertex]);
                                  });
  REQUIRE(condition != spv::NoResult);
  return builder.Evaluate(condition);
}

}  // namespace

REX_TEST_CASE(
    "A Vulkan geometry shader primitive is culled when any one cull distance is negative at every "
    "vertex",
    "[gpu]") {
  // Outside plane 0, inside plane 1.
  CHECK(IsCulled({{true, true, true}, {false, false, false}}));
  // Inside plane 0, outside plane 1.
  CHECK(IsCulled({{false, false, false}, {true, true, true}}));
  CHECK(IsCulled({{true, true, true}, {true, true, true}}));
  // Each distance is negative at only some vertices.
  CHECK_FALSE(IsCulled({{true, true, false}, {false, true, true}}));
  CHECK_FALSE(IsCulled({{false, false, false}, {false, false, false}}));
  // Distance 0 is skipped, as for point lists that recalculate their user cull distances.
  CHECK_FALSE(IsCulled({{true, true, true}, {false, false, true}}, 1));
  // Rectangle with 2 user cull planes and the vertex kill distance: outside user plane 1 only.
  CHECK(IsCulled({{false, true, false}, {true, true, true}, {false, false, false}}));
  // Single distance: negative at every vertex, and not.
  CHECK(IsCulled({{true, true, true, true}}));
  CHECK_FALSE(IsCulled({{true, false, true, true}}));
}

REX_TEST_CASE("Vulkan point list geometry shaders recalculate user plane distances by ps_ucp_mode",
              "[gpu]") {
  // Cull mode with the vertex kill distance after the 3 user planes.
  auto counts = GetGeometryShaderDistanceCounts(true, 3, true, true, 3, false);
  CHECK(counts.clip_distance_count == 0);
  CHECK(counts.user_cull_distance_count == 3);
  CHECK(counts.cull_distance_count == 4);
  CHECK(counts.point_recalculate_cull_distances);
  CHECK_FALSE(counts.point_recalculate_clip_distances);
  CHECK_FALSE(GetGeometryShaderDistanceCounts(true, 3, true, true, 2, false)
                  .point_recalculate_cull_distances);

  // Clip mode: only the vertex kill distance is a cull distance.
  counts = GetGeometryShaderDistanceCounts(true, 2, false, true, 2, false);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.user_cull_distance_count == 0);
  CHECK(counts.cull_distance_count == 1);
  CHECK(counts.point_recalculate_clip_distances);
  CHECK_FALSE(counts.point_recalculate_cull_distances);
  CHECK_FALSE(GetGeometryShaderDistanceCounts(true, 2, false, true, 1, false)
                  .point_recalculate_clip_distances);

  // No vertex kill distance.
  CHECK(GetGeometryShaderDistanceCounts(true, 2, false, false, 0, false).cull_distance_count == 0);

  // Rectangle lists in clip mode never recalculate.
  counts = GetGeometryShaderDistanceCounts(false, 2, false, true, 3, false);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.cull_distance_count == 1);
  CHECK_FALSE(counts.point_recalculate_clip_distances);
  CHECK_FALSE(counts.point_recalculate_cull_distances);
}

REX_TEST_CASE("Vulkan geometry shader cull distances match the vertex shader layout", "[gpu]") {
  // Rectangle list, 2 user planes in cull mode and the vertex kill distance after them.
  auto counts = GetGeometryShaderDistanceCounts(false, 2, true, true, 0, false);
  CHECK(counts.clip_distance_count == 0);
  CHECK(counts.user_cull_distance_count == 2);
  CHECK(counts.cull_distance_count == 3);

  for (bool point_list : {false, true}) {
    for (u32 plane_count = 0; plane_count <= 6; ++plane_count) {
      for (bool cull : {false, true}) {
        for (bool kill : {false, true}) {
          for (u32 ps_ucp_mode = 0; ps_ucp_mode <= 3; ++ps_ucp_mode) {
            CAPTURE(point_list, plane_count, cull, kill, ps_ucp_mode);
            SPIRVShaderTranslator::Modification modification;
            modification.vertex.user_clip_plane_count = plane_count;
            modification.vertex.user_clip_plane_cull = cull;
            modification.vertex.vertex_kill_and = kill;
            modification.vertex.point_ps_ucp_mode = ps_ucp_mode;
            for (bool as_clip : {false, true}) {
              CAPTURE(as_clip);
              modification.vertex.cull_distances_as_clip = as_clip;
              counts = GetGeometryShaderDistanceCounts(point_list, plane_count, cull, kill,
                                                       ps_ucp_mode, as_clip);
              CHECK(counts.input_clip_distance_count == modification.GetVertexClipDistanceCount());
              CHECK(counts.input_cull_distance_count == modification.GetVertexCullDistanceCount());
              CHECK(counts.clip_distance_count == modification.GetVertexClippingDistanceCount());
              CHECK(counts.cull_distance_count == modification.GetVertexCullingDistanceCount());
              // The vertex shader writes the kill distance after the user cull distances.
              CHECK(counts.user_cull_distance_count == (cull ? plane_count : 0));
              CHECK(counts.input_cull_distance_first == (as_clip ? counts.clip_distance_count : 0));
            }
          }
        }
      }
    }
  }
}

REX_TEST_CASE("Vulkan geometry shaders read cull distances written as clip distances after them",
              "[gpu]") {
  // Rectangle list, 2 user planes in cull mode and the vertex kill distance, as clip distances.
  auto counts = GetGeometryShaderDistanceCounts(false, 2, true, true, 0, true);
  CHECK(counts.clip_distance_count == 0);
  CHECK(counts.cull_distance_count == 3);
  CHECK(counts.input_clip_distance_count == 3);
  CHECK(counts.input_cull_distance_count == 0);
  CHECK(counts.input_cull_distance_first == 0);

  // 2 user planes in clip mode, then the vertex kill distance at clip distance 2.
  counts = GetGeometryShaderDistanceCounts(false, 2, false, true, 0, true);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.cull_distance_count == 1);
  CHECK(counts.input_clip_distance_count == 3);
  CHECK(counts.input_cull_distance_count == 0);
  CHECK(counts.input_cull_distance_first == 2);

  // Point list with ps_ucp_mode 3 recalculates the user cull planes, then reads the kill one.
  counts = GetGeometryShaderDistanceCounts(true, 3, true, true, 3, true);
  CHECK(counts.point_recalculate_cull_distances);
  CHECK(counts.input_clip_distance_count == 4);
  CHECK(counts.input_cull_distance_first + counts.user_cull_distance_count == 3);
}

REX_TEST_CASE(
    "Vulkan vertex kill and cull-only user clip planes use clip distances without cull distances",
    "[gpu]") {
  constexpr u32 kPlanes = 0b101;
  // Arguments: planes, cull only, kill written, vtx_kill_or, host clip, host cull.

  // Host with both: the culling distances stay cull distances.
  auto modes = GetVertexDistanceModes(kPlanes, true, true, false, true, true);
  CHECK(modes.user_clip_planes == kPlanes);
  CHECK(modes.user_clip_plane_cull);
  CHECK(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);

  // Clip distances only (MoltenVK): the culling distances are written as clip distances.
  modes = GetVertexDistanceModes(kPlanes, true, true, false, true, false);
  CHECK(modes.user_clip_planes == kPlanes);
  CHECK(modes.user_clip_plane_cull);
  CHECK(modes.vertex_kill_and);
  CHECK(modes.cull_distances_as_clip);
  // Only the vertex kill distance culls.
  modes = GetVertexDistanceModes(kPlanes, false, true, false, true, false);
  CHECK_FALSE(modes.user_clip_plane_cull);
  CHECK(modes.vertex_kill_and);
  CHECK(modes.cull_distances_as_clip);
  // Only clip mode planes: nothing culls, so no distance is written as a clip distance.
  modes = GetVertexDistanceModes(kPlanes, false, false, false, true, false);
  CHECK_FALSE(modes.user_clip_plane_cull);
  CHECK_FALSE(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);
  // Vertex kill with OR keeps the NaN position.
  modes = GetVertexDistanceModes(0, false, true, true, true, false);
  CHECK_FALSE(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);
  // No user clip planes, clip_disable included.
  modes = GetVertexDistanceModes(0, true, false, false, true, false);
  CHECK(modes.user_clip_planes == 0);
  CHECK_FALSE(modes.cull_distances_as_clip);

  // Cull distances only: user planes always cull, nothing is written as a clip distance.
  modes = GetVertexDistanceModes(kPlanes, false, true, false, false, true);
  CHECK(modes.user_clip_planes == kPlanes);
  CHECK(modes.user_clip_plane_cull);
  CHECK(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);

  // Neither: user planes are dropped and vertex kill keeps the NaN position.
  modes = GetVertexDistanceModes(kPlanes, true, true, false, false, false);
  CHECK(modes.user_clip_planes == 0);
  CHECK_FALSE(modes.user_clip_plane_cull);
  CHECK_FALSE(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);
}

REX_TEST_CASE(
    "Cull distances written as clip distances clip a primitive whole only when every "
    "vertex is outside",
    "[gpu]") {
  constexpr f32 kOutside = SPIRVShaderTranslator::kCullAsClipDistanceOutside;
  constexpr f32 kInside = SPIRVShaderTranslator::kCullAsClipDistanceInside;
  CHECK(kOutside < 0.0f);
  CHECK(kInside > 0.0f);
  // Linear interpolation over a triangle, as clipping or a per-pixel test sees it.
  auto interpolate = [](const f32(&d)[3], f32 b1, f32 b2) {
    return d[0] * (1.0f - b1 - b2) + d[1] * b1 + d[2] * b2;
  };
  constexpr u32 kSteps = 64;
  for (u32 outside_mask = 0; outside_mask < 8; ++outside_mask) {
    CAPTURE(outside_mask);
    f32 d[3];
    for (u32 i = 0; i < 3; ++i) {
      d[i] = (outside_mask >> i) & 1 ? kOutside : kInside;
    }
    for (u32 i = 0; i <= kSteps; ++i) {
      for (u32 j = 0; i + j <= kSteps; ++j) {
        f32 b1 = f32(i) / kSteps, b2 = f32(j) / kSteps;
        f32 b0 = 1.0f - b1 - b2;
        f32 inside_weight = 0.0f;
        for (u32 k = 0; k < 3; ++k) {
          if (!((outside_mask >> k) & 1)) {
            inside_weight += k == 0 ? b0 : (k == 1 ? b1 : b2);
          }
        }
        CAPTURE(b1, b2);
        f32 distance = interpolate(d, b1, b2);
        if (outside_mask == 0b111) {
          CHECK(distance < 0.0f);
        } else if (inside_weight >= 1.0f / 1048576.0f) {
          // Anything off the outside vertices and the edges between them is drawn.
          CHECK(distance >= 0.0f);
        } else {
          // On an outside vertex or an edge between two, the known difference from culling.
          CHECK(distance < 0.0f);
        }
      }
    }
  }
}

namespace {

/** Whether a Function storage variable has an ArrayStride decorated type, invalid in Vulkan. */
bool HasFunctionVariableWithArrayStride(const std::vector<u32>& words) {
  std::vector<u32> strided, function_pointees;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const auto opcode = static_cast<spv::Op>(words[i] & 0xFFFFu);
    if (opcode == spv::Op::OpDecorate && word_count >= 3 &&
        words[i + 2] == static_cast<u32>(spv::Decoration::ArrayStride)) {
      strided.push_back(words[i + 1]);
    } else if (opcode == spv::Op::OpTypePointer && word_count == 4 &&
               words[i + 2] == static_cast<u32>(spv::StorageClass::Function)) {
      function_pointees.push_back(words[i + 3]);
    }
    i += word_count;
  }
  for (u32 pointee : function_pointees) {
    for (u32 id : strided) {
      if (pointee == id) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("Vulkan rectangle vertex shader local arrays have no ArrayStride decorated type",
              "[gpu]") {
  // 3 distances make gl_ClipDistance float[3], the size of the per-vertex local distance arrays,
  // and float4[3] is also an ArrayStride decorated constant type.
  for (bool cull : {false, true}) {
    CAPTURE(cull);
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kVertex;
    options.edit_modification = [&](SPIRVShaderTranslator::Modification& modification) {
      modification.vertex.host_vertex_shader_type =
          rex::gpu::Shader::HostVertexShaderType::kRectangleListAsTriangleStrip;
      modification.vertex.user_clip_plane_count = 3;
      modification.vertex.user_clip_plane_cull = cull;
    };
    const std::vector<u32> words =
        rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 1), options);
    CHECK_FALSE(HasFunctionVariableWithArrayStride(words));
  }
}

namespace {

/** OpCapability operands and the BuiltIn values of OpMemberDecorate in a SPIR-V module. */
std::pair<std::vector<u32>, std::vector<u32>> GetCapabilitiesAndMemberBuiltIns(
    const std::vector<u32>& words) {
  std::vector<u32> capabilities, built_ins;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const auto opcode = static_cast<spv::Op>(words[i] & 0xFFFFu);
    if (opcode == spv::Op::OpCapability && word_count >= 2) {
      capabilities.push_back(words[i + 1]);
    } else if (opcode == spv::Op::OpMemberDecorate && word_count >= 5 &&
               words[i + 3] == static_cast<u32>(spv::Decoration::BuiltIn)) {
      built_ins.push_back(words[i + 4]);
    }
    i += word_count;
  }
  return {capabilities, built_ins};
}

template <typename T>
bool Contains(const std::vector<u32>& values, T value) {
  for (u32 v : values) {
    if (v == static_cast<u32>(value)) {
      return true;
    }
  }
  return false;
}

bool HasFloatConstant(const std::vector<u32>& words, f32 value) {
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    if (static_cast<spv::Op>(words[i] & 0xFFFFu) == spv::Op::OpConstant && word_count == 4 &&
        words[i + 3] == std::bit_cast<u32>(value)) {
      return true;
    }
    i += word_count;
  }
  return false;
}

/** A vertex shader exporting the position and the kill flag. */
std::vector<u32> BuildVertexKillUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ExportRegister;
  std::vector<detail::Instruction> instructions;
  instructions.push_back(detail::VertexFetchPosition(1, 0));
  instructions.push_back(detail::Export(std::to_underlying(ExportRegister::kVSPosition), 1));
  instructions.push_back(
      detail::Export(std::to_underlying(ExportRegister::kVSPointSizeEdgeFlagKillVertex), 1));
  return detail::AssembleExecs(instructions);
}

}  // namespace

REX_TEST_CASE("Vulkan vertex shaders write cull distances as clip distances without cull distances",
              "[gpu]") {
  using HostType = Shader::HostVertexShaderType;
  const std::vector<u32> ucode = BuildVertexKillUcode();
  SPIRVShaderTranslator::Features features(true);
  features.cull_distance = false;
  for (HostType type : {HostType::kVertex, HostType::kRectangleListAsTriangleStrip,
                        HostType::kPointListAsTriangleStrip}) {
    for (bool user_clip_plane_cull : {false, true}) {
      CAPTURE(type, user_clip_plane_cull);
      rex::test::SPIRVTranslateOptions options;
      options.type = rex::xenos::ShaderType::kVertex;
      options.features = features;
      options.edit_modification = [&](SPIRVShaderTranslator::Modification& modification) {
        modification.vertex.host_vertex_shader_type = type;
        modification.vertex.user_clip_plane_count = 2;
        modification.vertex.user_clip_plane_cull = user_clip_plane_cull;
        modification.vertex.vertex_kill_and = 1;
        modification.vertex.cull_distances_as_clip = 1;
        modification.vertex.point_ps_ucp_mode = 3;
        modification.vertex.output_point_parameters = type == HostType::kPointListAsTriangleStrip;
      };
      const std::vector<u32> words = rex::test::TranslateSPIRV(ucode, options);
      auto [capabilities, built_ins] = GetCapabilitiesAndMemberBuiltIns(words);
      CHECK(Contains(capabilities, spv::Capability::ClipDistance));
      CHECK_FALSE(Contains(capabilities, spv::Capability::CullDistance));
      CHECK(Contains(built_ins, spv::BuiltIn::ClipDistance));
      CHECK_FALSE(Contains(built_ins, spv::BuiltIn::CullDistance));
      CHECK(HasFloatConstant(words, SPIRVShaderTranslator::kCullAsClipDistanceInside));
      CHECK_FALSE(HasFunctionVariableWithArrayStride(words));
    }
  }

  // Without the bit, the same shader uses cull distances.
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](SPIRVShaderTranslator::Modification& modification) {
    modification.vertex.user_clip_plane_count = 2;
    modification.vertex.user_clip_plane_cull = 1;
    modification.vertex.vertex_kill_and = 1;
  };
  const std::vector<u32> words = rex::test::TranslateSPIRV(ucode, options);
  auto [capabilities, built_ins] = GetCapabilitiesAndMemberBuiltIns(words);
  CHECK(Contains(capabilities, spv::Capability::CullDistance));
  CHECK(Contains(built_ins, spv::BuiltIn::CullDistance));
  CHECK_FALSE(HasFloatConstant(words, SPIRVShaderTranslator::kCullAsClipDistanceInside));
}

REX_TEST_CASE("Point, rectangle and quad lists take their geometry shader", "[gpu]") {
  using rex::xenos::PrimitiveType;
  for (u32 i = 0; i < 64; ++i) {
    const auto type = static_cast<PrimitiveType>(i);
    CAPTURE(i);
    PipelineGeometryShader expected = PipelineGeometryShader::kNone;
    if (type == PrimitiveType::kPointList) {
      expected = PipelineGeometryShader::kPointList;
    } else if (type == PrimitiveType::kRectangleList) {
      expected = PipelineGeometryShader::kRectangleList;
    } else if (type == PrimitiveType::kQuadList) {
      expected = PipelineGeometryShader::kQuadList;
    }
    CHECK(GetGeometryShaderType(type) == expected);
  }
}

REX_TEST_CASE("A geometry shader key takes the common fields of a SPIR-V modification", "[gpu]") {
  SPIRVShaderTranslator::Modification vertex(0);
  vertex.vertex.interpolator_mask = 0b1011;
  vertex.vertex.user_clip_plane_count = 3;
  vertex.vertex.user_clip_plane_cull = 1;
  vertex.vertex.vertex_kill_and = 1;
  vertex.vertex.point_ps_ucp_mode = 2;
  vertex.vertex.cull_distances_as_clip = 1;
  SPIRVShaderTranslator::Modification pixel(0);
  pixel.pixel.param_gen_point = 1;
  const GeometryShaderKey key =
      GetCommonGeometryShaderKey(PipelineGeometryShader::kPointList, true, true, vertex, pixel);
  GeometryShaderKey expected;
  expected.type = PipelineGeometryShader::kPointList;
  expected.interpolator_count = 3;
  expected.user_clip_plane_count = 3;
  expected.user_clip_plane_cull = 1;
  expected.has_vertex_kill_and = 1;
  expected.has_point_size = 1;
  expected.has_point_coordinates = 1;
  expected.point_ps_ucp_mode = 2;
  expected.provoking_vertex_last = 1;
  CHECK(key.key == expected.key);
}

REX_TEST_CASE("With clip and cull distances every user plane and vertex kill is applied", "[gpu]") {
  for (u32 planes : {0u, 0b101u, 0b111111u}) {
    for (u32 flags = 0; flags < 8; ++flags) {
      const bool cull_only = (flags & 1) != 0;
      const bool kill_written = (flags & 2) != 0;
      const bool kill_or = (flags & 4) != 0;
      CAPTURE(planes, flags);
      const auto modes =
          GetVertexDistanceModes(planes, cull_only, kill_written, kill_or, true, true);
      CHECK(modes.user_clip_planes == planes);
      CHECK(modes.user_clip_plane_cull == (planes != 0 && cull_only));
      CHECK(modes.vertex_kill_and == (kill_written && !kill_or));
      CHECK_FALSE(modes.cull_distances_as_clip);
    }
  }
}
