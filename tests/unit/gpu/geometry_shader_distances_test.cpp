/**
 * @file        tests/unit/gpu/geometry_shader_distances_test.cpp
 * @brief       Clip and cull distances of Vulkan vertex and built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>
#include <vector>

#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/geometry_shader_distances.h"
#include "shader_translate_helpers.h"
#include "ucode_corpus.h"

using rex::f32;
using rex::u32;
using rex::gpu::Shader;
using rex::gpu::SPIRVBuilder;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::vulkan::BuildPrimitiveCullCondition;
using rex::gpu::vulkan::CullDistanceEmulation;
using rex::gpu::vulkan::GetGeometryShaderDistanceCounts;
using rex::gpu::vulkan::GetVertexDistanceModes;
using rex::gpu::vulkan::ParseCullDistanceEmulation;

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

REX_TEST_CASE("Vulkan geometry shader cull distances match the vertex shader layout",
              "[gpu][vulkan]") {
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
              "[gpu][vulkan]") {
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

REX_TEST_CASE("Vulkan cull distance emulation setting values", "[gpu][vulkan]") {
  CHECK(ParseCullDistanceEmulation("off") == CullDistanceEmulation::kOff);
  CHECK(ParseCullDistanceEmulation("auto") == CullDistanceEmulation::kAuto);
  CHECK(ParseCullDistanceEmulation("always") == CullDistanceEmulation::kAlways);
  CHECK(ParseCullDistanceEmulation("") == CullDistanceEmulation::kOff);
  CHECK(ParseCullDistanceEmulation("Auto") == CullDistanceEmulation::kOff);
}

REX_TEST_CASE(
    "Vulkan vertex kill and cull-only user clip planes use clip distances without cull "
    "distances only with emulation",
    "[gpu][vulkan]") {
  using E = CullDistanceEmulation;
  constexpr u32 kPlanes = 0b101;
  // Arguments: planes, cull only, kill written, vtx_kill_or, host clip, host cull, emulation.

  // Host with both: unchanged by auto, always moves the culling distances to clip distances.
  for (E emulation : {E::kOff, E::kAuto}) {
    auto modes = GetVertexDistanceModes(kPlanes, true, true, false, true, true, emulation);
    CHECK(modes.user_clip_planes == kPlanes);
    CHECK(modes.user_clip_plane_cull);
    CHECK(modes.vertex_kill_and);
    CHECK_FALSE(modes.cull_distances_as_clip);
  }
  auto modes = GetVertexDistanceModes(kPlanes, true, true, false, true, true, E::kAlways);
  CHECK(modes.user_clip_plane_cull);
  CHECK(modes.vertex_kill_and);
  CHECK(modes.cull_distances_as_clip);

  // Clip distances only (MoltenVK). Off: cull-only planes clip and vertex kill has no AND.
  modes = GetVertexDistanceModes(kPlanes, true, true, false, true, false, E::kOff);
  CHECK(modes.user_clip_planes == kPlanes);
  CHECK_FALSE(modes.user_clip_plane_cull);
  CHECK_FALSE(modes.vertex_kill_and);
  CHECK_FALSE(modes.cull_distances_as_clip);
  for (E emulation : {E::kAuto, E::kAlways}) {
    CAPTURE(emulation);
    modes = GetVertexDistanceModes(kPlanes, true, true, false, true, false, emulation);
    CHECK(modes.user_clip_planes == kPlanes);
    CHECK(modes.user_clip_plane_cull);
    CHECK(modes.vertex_kill_and);
    CHECK(modes.cull_distances_as_clip);
    // Only the vertex kill distance culls.
    modes = GetVertexDistanceModes(kPlanes, false, true, false, true, false, emulation);
    CHECK_FALSE(modes.user_clip_plane_cull);
    CHECK(modes.vertex_kill_and);
    CHECK(modes.cull_distances_as_clip);
    // Only clip mode planes: nothing culls, so the modification stays as without emulation.
    modes = GetVertexDistanceModes(kPlanes, false, false, false, true, false, emulation);
    CHECK_FALSE(modes.user_clip_plane_cull);
    CHECK_FALSE(modes.vertex_kill_and);
    CHECK_FALSE(modes.cull_distances_as_clip);
    // Vertex kill with OR keeps the NaN position.
    modes = GetVertexDistanceModes(0, false, true, true, true, false, emulation);
    CHECK_FALSE(modes.vertex_kill_and);
    CHECK_FALSE(modes.cull_distances_as_clip);
    // No user clip planes, clip_disable included.
    modes = GetVertexDistanceModes(0, true, false, false, true, false, emulation);
    CHECK(modes.user_clip_planes == 0);
    CHECK_FALSE(modes.cull_distances_as_clip);
  }

  // Cull distances only: user planes always cull, nothing is emulated.
  for (E emulation : {E::kOff, E::kAuto, E::kAlways}) {
    modes = GetVertexDistanceModes(kPlanes, false, true, false, false, true, emulation);
    CHECK(modes.user_clip_planes == kPlanes);
    CHECK(modes.user_clip_plane_cull);
    CHECK(modes.vertex_kill_and);
    CHECK_FALSE(modes.cull_distances_as_clip);
  }

  // Neither: user planes are dropped and vertex kill keeps the NaN position.
  for (E emulation : {E::kOff, E::kAuto, E::kAlways}) {
    modes = GetVertexDistanceModes(kPlanes, true, true, false, false, false, emulation);
    CHECK(modes.user_clip_planes == 0);
    CHECK_FALSE(modes.user_clip_plane_cull);
    CHECK_FALSE(modes.vertex_kill_and);
    CHECK_FALSE(modes.cull_distances_as_clip);
  }
}

REX_TEST_CASE(
    "Cull distances written as clip distances clip a primitive whole only when every "
    "vertex is outside",
    "[gpu][vulkan]") {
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
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpCapability && word_count >= 2) {
      capabilities.push_back(words[i + 1]);
    } else if (opcode == spv::OpMemberDecorate && word_count >= 5 &&
               words[i + 3] == spv::DecorationBuiltIn) {
      built_ins.push_back(words[i + 4]);
    }
    i += word_count;
  }
  return {capabilities, built_ins};
}

bool Contains(const std::vector<u32>& values, u32 value) {
  for (u32 v : values) {
    if (v == value) {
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
    if ((words[i] & 0xFFFFu) == spv::OpConstant && word_count == 4 &&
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
              "[gpu][vulkan]") {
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
      CHECK(Contains(capabilities, spv::CapabilityClipDistance));
      CHECK_FALSE(Contains(capabilities, spv::CapabilityCullDistance));
      CHECK(Contains(built_ins, spv::BuiltInClipDistance));
      CHECK_FALSE(Contains(built_ins, spv::BuiltInCullDistance));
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
  CHECK(Contains(capabilities, spv::CapabilityCullDistance));
  CHECK(Contains(built_ins, spv::BuiltInCullDistance));
  CHECK_FALSE(HasFloatConstant(words, SPIRVShaderTranslator::kCullAsClipDistanceInside));
}

REX_TEST_CASE("Vulkan geometry shaders take the raw position distances after the user ones",
              "[gpu][vulkan][guard_band]") {
  // A clip mode plane recalculated for points, then Z and guard band raw distances.
  auto counts = GetGeometryShaderDistanceCounts(true, 1, false, true, 2, false, 6, false);
  CHECK(counts.user_clip_distance_count == 1);
  CHECK(counts.clip_distance_count == 7);
  CHECK(counts.cull_distance_count == 1);
  CHECK(counts.input_clip_distance_count == 7);
  CHECK(counts.point_recalculate_clip_distances);

  // Raw clip distances alone are never recalculated.
  counts = GetGeometryShaderDistanceCounts(true, 0, false, false, 2, false, 2, false);
  CHECK(counts.clip_distance_count == 2);
  CHECK_FALSE(counts.point_recalculate_clip_distances);

  // The discard band cull distances follow the vertex kill one.
  counts = GetGeometryShaderDistanceCounts(true, 1, true, true, 3, false, 2, true);
  CHECK(counts.user_clip_distance_count == 0);
  CHECK(counts.clip_distance_count == 2);
  CHECK(counts.user_cull_distance_count == 1);
  CHECK(counts.cull_distance_count == 6);
  CHECK(counts.input_cull_distance_count == 6);
  CHECK(counts.point_recalculate_cull_distances);
  counts = GetGeometryShaderDistanceCounts(true, 1, true, true, 3, true, 2, true);
  CHECK(counts.input_clip_distance_count == 8);
  CHECK(counts.input_cull_distance_first == 2);
  CHECK(counts.input_cull_distance_count == 0);
}

namespace {

/** Array size and constant indices stored to an output gl_PerVertex distance built-in. */
struct DistanceOutput {
  u32 size = 0;
  std::vector<u32> stored_components;
};

DistanceOutput GetDistanceOutput(const std::vector<u32>& words, spv::BuiltIn built_in) {
  std::vector<std::pair<u32, u32>> member_built_ins;  // struct, member
  std::vector<std::vector<u32>> struct_members(words[3]);
  std::vector<u32> array_length(words[3], 0), constant(words[3], UINT32_MAX);
  std::vector<u32> pointer_type(words[3], 0), output_variable_type(words[3], 0);
  std::vector<std::pair<u32, std::vector<u32>>> access_chains;  // base, indices
  std::vector<u32> stores;                                      // pointers
  std::vector<u32> chain_ids;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpMemberDecorate && word_count >= 5 &&
        words[i + 3] == spv::DecorationBuiltIn && words[i + 4] == u32(built_in)) {
      member_built_ins.emplace_back(words[i + 1], words[i + 2]);
    } else if (opcode == spv::OpTypeStruct) {
      struct_members[words[i + 1]].assign(
          words.begin() + static_cast<std::ptrdiff_t>(i + 2),
          words.begin() + static_cast<std::ptrdiff_t>(i + word_count));
    } else if (opcode == spv::OpTypeArray) {
      array_length[words[i + 1]] = words[i + 3];
    } else if (opcode == spv::OpConstant && word_count == 4) {
      constant[words[i + 2]] = words[i + 3];
    } else if (opcode == spv::OpTypePointer && words[i + 2] == spv::StorageClassOutput) {
      pointer_type[words[i + 1]] = words[i + 3];
    } else if (opcode == spv::OpVariable && words[i + 3] == spv::StorageClassOutput) {
      output_variable_type[words[i + 2]] = pointer_type[words[i + 1]];
    } else if (opcode == spv::OpAccessChain) {
      chain_ids.push_back(words[i + 2]);
      access_chains.emplace_back(
          words[i + 3],
          std::vector<u32>(words.begin() + static_cast<std::ptrdiff_t>(i + 4),
                           words.begin() + static_cast<std::ptrdiff_t>(i + word_count)));
    } else if (opcode == spv::OpStore) {
      stores.push_back(words[i + 1]);
    }
    i += word_count;
  }
  DistanceOutput output;
  for (const auto& [struct_type, member] : member_built_ins) {
    const u32 member_type = struct_members[struct_type][member];
    const u32 size = constant[array_length[member_type]];
    for (size_t c = 0; c < access_chains.size(); ++c) {
      const auto& [base, indices] = access_chains[c];
      if (output_variable_type[base] != struct_type || indices.size() != 2 ||
          constant[indices[0]] != member) {
        continue;
      }
      if (std::find(stores.begin(), stores.end(), chain_ids[c]) != stores.end()) {
        output.stored_components.push_back(constant[indices[1]]);
      }
    }
    output.size = size;
  }
  std::sort(output.stored_components.begin(), output.stored_components.end());
  output.stored_components.erase(
      std::unique(output.stored_components.begin(), output.stored_components.end()),
      output.stored_components.end());
  return output;
}

std::vector<u32> Iota(u32 count) {
  std::vector<u32> values(count);
  for (u32 i = 0; i < count; ++i) {
    values[i] = i;
  }
  return values;
}

}  // namespace

REX_TEST_CASE("Vulkan vertex shaders write the raw position distances after the user ones",
              "[gpu][vulkan][guard_band]") {
  using HostType = Shader::HostVertexShaderType;
  const std::vector<u32> ucode = BuildVertexKillUcode();
  const auto translate = [&](HostType type, u32 ucp_count, bool ucp_cull, bool z, bool guard_band,
                             bool discard, bool as_clip) {
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kVertex;
    if (as_clip) {
      options.features = SPIRVShaderTranslator::Features(true);
      options.features->cull_distance = false;
    }
    options.edit_modification = [=](SPIRVShaderTranslator::Modification& modification) {
      modification.vertex.host_vertex_shader_type = type;
      modification.vertex.user_clip_plane_count = ucp_count;
      modification.vertex.user_clip_plane_cull = ucp_cull;
      modification.vertex.vertex_kill_and = 1;
      modification.vertex.point_ps_ucp_mode = 3;
      modification.vertex.cull_distances_as_clip = as_clip;
      modification.vertex.output_point_parameters = type == HostType::kPointListAsTriangleStrip;
      modification.vertex.z_clip_distances = z;
      modification.vertex.z_clip_near_at_minus_w = 1;
      modification.vertex.guard_band_clip_distances = guard_band;
      modification.vertex.discard_band_cull_distances = discard;
    };
    return rex::test::TranslateSPIRV(ucode, options);
  };

  for (HostType type : {HostType::kVertex, HostType::kPointListAsTriangleStrip}) {
    CAPTURE(type);
    // Z and guard band clip distances after a user clip plane.
    auto words = translate(type, 1, false, true, true, false, false);
    DistanceOutput clip = GetDistanceOutput(words, spv::BuiltInClipDistance);
    DistanceOutput cull = GetDistanceOutput(words, spv::BuiltInCullDistance);
    CHECK(clip.size == 7);
    CHECK(clip.stored_components == Iota(7));
    CHECK(cull.size == 1);
    CHECK(cull.stored_components == Iota(1));

    // Discard band cull distances after the vertex kill one.
    words = translate(type, 2, true, false, false, true, false);
    clip = GetDistanceOutput(words, spv::BuiltInClipDistance);
    cull = GetDistanceOutput(words, spv::BuiltInCullDistance);
    CHECK(clip.size == 0);
    CHECK(cull.size == 7);
    CHECK(cull.stored_components == Iota(7));

    // Culling distances as clip distances after the Z ones.
    words = translate(type, 2, true, true, false, false, true);
    clip = GetDistanceOutput(words, spv::BuiltInClipDistance);
    CHECK(clip.size == 5);
    CHECK(clip.stored_components == Iota(5));
    CHECK(GetDistanceOutput(words, spv::BuiltInCullDistance).size == 0);
  }
}
