/**
 * @file        tests/unit/gpu/geometry_shader_distances_test.cpp
 * @brief       Clip and cull distances of the Vulkan built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/geometry_shader_distances.h"
#include "shader_translate_helpers.h"
#include "ucode_corpus.h"

using rex::u32;
using rex::gpu::SPIRVBuilder;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::vulkan::BuildPrimitiveCullCondition;
using rex::gpu::vulkan::GetGeometryShaderDistanceCounts;

namespace {

/** Builder that can evaluate a bool expression of constants and logical ops. */
class EvaluatingBuilder : public SPIRVBuilder {
 public:
  EvaluatingBuilder() : SPIRVBuilder(spv::Spv_1_0, 0, nullptr) { makeEntryPoint("main"); }

  bool Evaluate(spv::Id id) const {
    const spv::Instruction& instruction = *module.getInstruction(id);
    switch (instruction.getOpCode()) {
      case spv::OpConstantTrue:
        return true;
      case spv::OpConstantFalse:
        return false;
      case spv::OpLogicalAnd:
        return Evaluate(instruction.getIdOperand(0)) && Evaluate(instruction.getIdOperand(1));
      case spv::OpLogicalOr:
        return Evaluate(instruction.getIdOperand(0)) || Evaluate(instruction.getIdOperand(1));
      default:
        FAIL("unexpected opcode " << instruction.getOpCode());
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
    "[gpu][vulkan]") {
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
              "[gpu][vulkan]") {
  // Cull mode with the vertex kill distance after the 3 user planes.
  auto counts = GetGeometryShaderDistanceCounts(true, 3, true, true, 3);
  CHECK(counts.clip_distance_count == 0);
  CHECK(counts.user_cull_distance_count == 3);
  CHECK(counts.cull_distance_count == 4);
  CHECK(counts.point_recalculate_cull_distances);
  CHECK_FALSE(counts.point_recalculate_clip_distances);
  CHECK_FALSE(
      GetGeometryShaderDistanceCounts(true, 3, true, true, 2).point_recalculate_cull_distances);

  // Clip mode: only the vertex kill distance is a cull distance.
  counts = GetGeometryShaderDistanceCounts(true, 2, false, true, 2);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.user_cull_distance_count == 0);
  CHECK(counts.cull_distance_count == 1);
  CHECK(counts.point_recalculate_clip_distances);
  CHECK_FALSE(counts.point_recalculate_cull_distances);
  CHECK_FALSE(
      GetGeometryShaderDistanceCounts(true, 2, false, true, 1).point_recalculate_clip_distances);

  // No vertex kill distance.
  CHECK(GetGeometryShaderDistanceCounts(true, 2, false, false, 0).cull_distance_count == 0);

  // Rectangle lists in clip mode never recalculate.
  counts = GetGeometryShaderDistanceCounts(false, 2, false, true, 3);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.cull_distance_count == 1);
  CHECK_FALSE(counts.point_recalculate_clip_distances);
  CHECK_FALSE(counts.point_recalculate_cull_distances);
}

REX_TEST_CASE("Vulkan geometry shader cull distances match the vertex shader layout",
              "[gpu][vulkan]") {
  // Rectangle list, 2 user planes in cull mode and the vertex kill distance after them.
  auto counts = GetGeometryShaderDistanceCounts(false, 2, true, true, 0);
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
            counts =
                GetGeometryShaderDistanceCounts(point_list, plane_count, cull, kill, ps_ucp_mode);
            CHECK(counts.clip_distance_count == modification.GetVertexClipDistanceCount());
            CHECK(counts.cull_distance_count == modification.GetVertexCullDistanceCount());
            // The vertex shader writes the kill distance after the user cull distances.
            CHECK(counts.user_cull_distance_count == (cull ? plane_count : 0));
          }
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
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpDecorate && word_count >= 3 &&
        words[i + 2] == spv::DecorationArrayStride) {
      strided.push_back(words[i + 1]);
    } else if (opcode == spv::OpTypePointer && word_count == 4 &&
               words[i + 2] == spv::StorageClassFunction) {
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
              "[gpu][vulkan]") {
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
