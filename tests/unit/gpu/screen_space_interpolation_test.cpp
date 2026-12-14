/**
 * @file        tests/unit/gpu/screen_space_interpolation_test.cpp
 * @brief       Vertex positions divided by |W| for PA_SU_SC_MODE_CNTL persp_corr_dis.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// For spv::HasResultAndType.
#define SPV_ENABLE_UTILITY_CODE

#include "rex_test.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>

#include <SPIRV/GLSL.std.450.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::Shader;
using rex::gpu::SPIRVShaderTranslator;
using HostType = Shader::HostVertexShaderType;
using Modification = SPIRVShaderTranslator::Modification;

/** A SPIR-V instruction: its opcode and the words after the opcode word. */
struct Instruction {
  spv::Op op = spv::OpNop;
  std::vector<u32> operands;
};

/** The result IDs and the stores of a module, with the gl_PerVertex output. */
struct Module {
  std::map<u32, Instruction> results;
  std::vector<std::pair<u32, u32>> stores;
  u32 per_vertex = 0;
  /** GLSL.std.450 instructions by number. */
  std::map<u32, u32> glsl_counts;

  u32 GLSLCount(u32 instruction) const {
    const auto count = glsl_counts.find(instruction);
    return count != glsl_counts.end() ? count->second : 0;
  }

  const Instruction* Find(u32 id) const {
    const auto result = results.find(id);
    return result != results.end() ? &result->second : nullptr;
  }

  u32 Constant(u32 id) const {
    const Instruction* instruction = Find(id);
    return instruction && instruction->op == spv::OpConstant ? instruction->operands[2]
                                                             : UINT32_MAX;
  }

  /** Constant indices of an access chain into gl_PerVertex, empty for other pointers. */
  std::vector<u32> PerVertexIndices(u32 pointer) const {
    const Instruction* chain = Find(pointer);
    std::vector<u32> indices;
    if (!chain || chain->op != spv::OpAccessChain || chain->operands[2] != per_vertex) {
      return indices;
    }
    for (size_t i = 3; i < chain->operands.size(); ++i) {
      indices.push_back(Constant(chain->operands[i]));
    }
    return indices;
  }

  /** Values stored to gl_PerVertex with the indices, in order. */
  std::vector<u32> Stores(const std::vector<u32>& indices) const {
    std::vector<u32> values;
    for (const auto& [pointer, value] : stores) {
      if (PerVertexIndices(pointer) == indices) {
        values.push_back(value);
      }
    }
    return values;
  }
};

Module Parse(const std::vector<u32>& words) {
  Module module;
  std::map<u32, std::string> names;
  std::map<u32, u32> output_pointer_types;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    Instruction instruction;
    instruction.op = static_cast<spv::Op>(words[i] & 0xFFFF);
    instruction.operands.assign(words.begin() + static_cast<std::ptrdiff_t>(i + 1),
                                words.begin() + static_cast<std::ptrdiff_t>(i + (words[i] >> 16)));
    const std::vector<u32>& operands = instruction.operands;
    switch (instruction.op) {
      case spv::OpName:
        names[operands[0]] = reinterpret_cast<const char*>(operands.data() + 1);
        break;
      case spv::OpTypePointer:
        if (operands[1] == spv::StorageClassOutput) {
          output_pointer_types[operands[0]] = operands[2];
        }
        break;
      case spv::OpVariable: {
        const auto pointee = output_pointer_types.find(operands[0]);
        if (pointee != output_pointer_types.end() && names[pointee->second] == "gl_PerVertex") {
          module.per_vertex = operands[1];
        }
      } break;
      case spv::OpStore:
        module.stores.emplace_back(operands[0], operands[1]);
        break;
      case spv::OpExtInst:
        ++module.glsl_counts[operands[3]];
        break;
      default:
        break;
    }
    bool has_result_type = false, has_result = false;
    spv::HasResultAndType(instruction.op, &has_result, &has_result_type);
    if (has_result) {
      module.results[operands[has_result_type ? 1 : 0]] = std::move(instruction);
    }
  }
  return module;
}

struct VertexOptions {
  HostType host_type = HostType::kVertex;
  bool persp_corr_dis = false;
  u32 user_clip_plane_count = 0;
  bool user_clip_plane_cull = false;
  bool z_clip_distances = false;
};

Module Translate(const VertexOptions& vertex) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](Modification& modification) {
    modification.vertex.host_vertex_shader_type = vertex.host_type;
    modification.vertex.interpolator_mask = 0b11;
    modification.vertex.user_clip_plane_count = vertex.user_clip_plane_count;
    modification.vertex.user_clip_plane_cull = vertex.user_clip_plane_cull;
    modification.vertex.z_clip_distances = vertex.z_clip_distances;
    modification.vertex.persp_corr_dis = vertex.persp_corr_dis;
  };
  return Parse(rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 2), options));
}

/** The divisor of a position written as (xyz / divisor, sign or W), or 0. */
u32 PositionDivisor(const Module& module, u32 position) {
  const Instruction* construct = module.Find(position);
  if (!construct || construct->op != spv::OpCompositeConstruct || construct->operands.size() != 4) {
    return 0;
  }
  const Instruction* xyz = module.Find(construct->operands[2]);
  const Instruction* w = module.Find(construct->operands[3]);
  if (!xyz || xyz->op != spv::OpFDiv || !w || w->op != spv::OpSelect) {
    return 0;
  }
  const Instruction* smear = module.Find(xyz->operands[3]);
  if (!smear || smear->op != spv::OpCompositeConstruct || smear->operands.size() != 5 ||
      smear->operands[2] != smear->operands[3] || smear->operands[2] != smear->operands[4]) {
    return 0;
  }
  // Selects |W| or 1.
  const Instruction* divisor = module.Find(smear->operands[2]);
  return divisor && divisor->op == spv::OpSelect ? smear->operands[2] : 0;
}

bool PerspectiveCorrectionDisabled(bool register_bit, bool enabled, u32 interpolator_mask) {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode_cntl{};
  mode_cntl.persp_corr_dis = register_bit;
  (*regs)[rex::xenos::reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode_cntl.value;
  return rex::gpu::draw_state::IsPerspectiveCorrectionDisabled(*regs, enabled, interpolator_mask);
}

}  // namespace

REX_TEST_CASE("persp_corr_dis takes the vertex modification bit after gen_index_vtx",
              "[gpu][vulkan][persp_corr_dis]") {
  Modification modification;
  modification.vertex.persp_corr_dis = 1;
  CHECK(modification.value == u64{1} << 47);
  CHECK(modification.vertex.gen_index_vtx == 0);
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode_cntl{};
  mode_cntl.persp_corr_dis = 1;
  CHECK(mode_cntl.value == UINT32_C(1) << 20);
}

REX_TEST_CASE("persp_corr_dis changes draws with interpolators with the setting",
              "[gpu][vulkan][persp_corr_dis]") {
  CHECK(PerspectiveCorrectionDisabled(true, true, 0b1));
  CHECK(PerspectiveCorrectionDisabled(true, true, 0x8000));
  CHECK_FALSE(PerspectiveCorrectionDisabled(true, false, 0b1));
  CHECK_FALSE(PerspectiveCorrectionDisabled(false, true, 0b1));
  // Without interpolators only the rounding of the position would change.
  CHECK_FALSE(PerspectiveCorrectionDisabled(true, true, 0));
}

REX_TEST_CASE("persp_corr_dis divides the position and the clip distances by |W|",
              "[gpu][vulkan][persp_corr_dis]") {
  VertexOptions options;
  options.user_clip_plane_count = 2;
  options.z_clip_distances = true;
  options.persp_corr_dis = true;
  const Module module = Translate(options);
  REQUIRE(module.per_vertex != 0);
  CHECK(module.GLSLCount(GLSLstd450FSign) == 1);

  // The guest export and the converted position are written, then read back and written divided.
  const std::vector<u32> positions = module.Stores({0});
  REQUIRE(positions.size() == 3);
  const u32 divisor = PositionDivisor(module, positions[2]);
  REQUIRE(divisor != 0);
  CHECK(PositionDivisor(module, positions[1]) == 0);
  const Instruction* w_scaled = module.Find(module.Find(divisor)->operands[2]);
  REQUIRE(w_scaled != nullptr);
  CHECK(w_scaled->op == spv::OpLogicalAnd);

  // 2 user clip planes and 2 Z distances, each written, then divided by the same divisor.
  for (u32 i = 0; i < 4; ++i) {
    CAPTURE(i);
    const std::vector<u32> distances = module.Stores({1, i});
    REQUIRE(distances.size() == 2);
    const Instruction* divide = module.Find(distances[1]);
    REQUIRE(divide != nullptr);
    CHECK(divide->op == spv::OpFDiv);
    CHECK(divide->operands[3] == divisor);
    const Instruction* load = module.Find(divide->operands[2]);
    REQUIRE(load != nullptr);
    CHECK(load->op == spv::OpLoad);
    CHECK(module.PerVertexIndices(load->operands[2]) == std::vector<u32>{1, i});
  }

  options.persp_corr_dis = false;
  const Module off = Translate(options);
  CHECK(off.GLSLCount(GLSLstd450FSign) == 0);
  CHECK(off.Stores({0}).size() == 2);
  for (u32 i = 0; i < 4; ++i) {
    CAPTURE(i);
    CHECK(off.Stores({1, i}).size() == 1);
  }
}

REX_TEST_CASE("persp_corr_dis leaves the cull distances", "[gpu][vulkan][persp_corr_dis]") {
  VertexOptions options;
  options.user_clip_plane_count = 2;
  options.user_clip_plane_cull = true;
  options.persp_corr_dis = true;
  const Module module = Translate(options);
  REQUIRE(module.Stores({0}).size() == 3);
  // Without clip distances, the cull distances are the second member.
  for (u32 i = 0; i < 2; ++i) {
    CAPTURE(i);
    const std::vector<u32> distances = module.Stores({1, i});
    REQUIRE(distances.size() == 1);
    CHECK(module.Find(distances[0])->op != spv::OpFDiv);
  }
}

REX_TEST_CASE("persp_corr_dis divides the position of expanded and domain vertices",
              "[gpu][vulkan][persp_corr_dis]") {
  for (const HostType host_type :
       {HostType::kPointListAsTriangleStrip, HostType::kRectangleListAsTriangleStrip,
        HostType::kTriangleDomainCPIndexed, HostType::kQuadDomainPatchIndexed}) {
    CAPTURE(static_cast<u32>(host_type));
    VertexOptions options;
    options.host_type = host_type;
    options.persp_corr_dis = true;
    const Module module = Translate(options);
    CHECK(module.GLSLCount(GLSLstd450FSign) == 1);
    // Every guest vertex of a rectangle is divided before the host vertex picks or extends them.
    bool divided = false;
    for (const u32 position : module.Stores({0})) {
      divided |= PositionDivisor(module, position) != 0;
    }
    CHECK(divided);

    options.persp_corr_dis = false;
    CHECK(Translate(options).GLSLCount(GLSLstd450FSign) == 0);
  }
}
