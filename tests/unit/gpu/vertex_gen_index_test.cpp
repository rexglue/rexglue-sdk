/**
 * @file        tests/unit/gpu/vertex_gen_index_test.cpp
 * @brief       The SQ_PROGRAM_CNTL gen_index_vtx serial number in r2.x of vertex shaders.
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
#include <rex/xenos/ucode.h>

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

/** The result IDs, names and stores of a module. */
struct Module {
  std::map<u32, Instruction> results;
  std::map<u32, std::string> names;
  /** Pointer and value of every OpStore, in order. */
  std::vector<std::pair<u32, u32>> stores;

  /** ID of the variable with the name, or 0. */
  u32 Variable(const std::string& name) const {
    for (const auto& [id, variable_name] : names) {
      const auto result = results.find(id);
      if (variable_name == name && result != results.end() &&
          result->second.op == spv::OpVariable) {
        return id;
      }
    }
    return 0;
  }

  /** Value of a 32-bit OpConstant, or UINT32_MAX for anything else. */
  u32 Constant(u32 id) const {
    const auto result = results.find(id);
    return result != results.end() && result->second.op == spv::OpConstant
               ? result->second.operands[2]
               : UINT32_MAX;
  }

  /** Opcode of the instruction defining the ID. */
  spv::Op Op(u32 id) const {
    const auto result = results.find(id);
    return result != results.end() ? result->second.op : spv::OpNop;
  }

  /** Values stored to xe_var_registers[index].component. */
  std::vector<u32> RegisterComponentStores(u32 index, u32 component) const {
    const u32 registers = Variable("xe_var_registers");
    std::vector<u32> values;
    for (const auto& [pointer, value] : stores) {
      const auto chain = results.find(pointer);
      if (chain == results.end() || chain->second.op != spv::OpAccessChain) {
        continue;
      }
      // Result type, result, base, then the indices.
      const std::vector<u32>& words = chain->second.operands;
      if (words.size() == 5 && words[2] == registers && Constant(words[3]) == index &&
          Constant(words[4]) == component) {
        values.push_back(value);
      }
    }
    return values;
  }

  /** Whether the value is OpConvertUToF of the uint masked with 0xFFFFFF. */
  bool IsMasked24BitFloat(u32 value) const {
    const auto convert = results.find(value);
    if (convert == results.end() || convert->second.op != spv::OpConvertUToF) {
      return false;
    }
    const auto mask = results.find(convert->second.operands[2]);
    return mask != results.end() && mask->second.op == spv::OpBitwiseAnd &&
           (Constant(mask->second.operands[2]) == 0xFFFFFF ||
            Constant(mask->second.operands[3]) == 0xFFFFFF);
  }
};

Module Parse(const std::vector<u32>& words) {
  Module module;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    Instruction instruction;
    instruction.op = static_cast<spv::Op>(words[i] & 0xFFFF);
    instruction.operands.assign(words.begin() + static_cast<std::ptrdiff_t>(i + 1),
                                words.begin() + static_cast<std::ptrdiff_t>(i + (words[i] >> 16)));
    bool has_result_type = false, has_result = false;
    spv::HasResultAndType(instruction.op, &has_result, &has_result_type);
    if (instruction.op == spv::OpName) {
      module.names[instruction.operands[0]] =
          reinterpret_cast<const char*>(instruction.operands.data() + 1);
    } else if (instruction.op == spv::OpStore) {
      module.stores.emplace_back(instruction.operands[0], instruction.operands[1]);
    }
    if (has_result) {
      module.results[instruction.operands[has_result_type ? 1 : 0]] = std::move(instruction);
    }
  }
  return module;
}

/** vfetch r1, r0.x; export r1 to the position and r2 to interpolator 0. */
std::vector<u32> BuildReadR2Ucode() {
  namespace detail = rex::test::ucode_corpus_detail;
  using Export = rex::xenos::ucode::ExportRegister;
  return detail::AssembleExecs({detail::VertexFetchPosition(1, 0),
                                detail::Export(std::to_underlying(Export::kVSPosition), 1),
                                detail::Export(std::to_underlying(Export::kVSInterpolator0), 2)});
}

/** vfetch r1, r0.x; export r1 to the position and interpolator 0, using r0 and r1 only. */
std::vector<u32> BuildTwoRegisterUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  using Export = rex::xenos::ucode::ExportRegister;
  return detail::AssembleExecs({detail::VertexFetchPosition(1, 0),
                                detail::Export(std::to_underlying(Export::kVSPosition), 1),
                                detail::Export(std::to_underlying(Export::kVSInterpolator0), 1)});
}

Module Translate(const std::vector<u32>& ucode, HostType host_type, bool gen_index_vtx) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](Modification& modification) {
    modification.vertex.host_vertex_shader_type = host_type;
    modification.vertex.interpolator_mask = 0b1;
    modification.vertex.gen_index_vtx = gen_index_vtx;
  };
  return Parse(rex::test::TranslateSPIRV(ucode, options));
}

bool GenIndexWritten(bool register_bit, bool enabled, HostType host_type) {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::reg::SQ_PROGRAM_CNTL program_cntl{};
  program_cntl.gen_index_vtx = register_bit;
  (*regs)[rex::xenos::reg::SQ_PROGRAM_CNTL::kRegisterIndex] = program_cntl.value;
  return rex::gpu::draw_state::IsVertexGenIndexWritten(*regs, enabled, host_type);
}

}  // namespace

REX_TEST_CASE("gen_index_vtx takes the vertex modification bit after 2D fetches as 3D",
              "[gpu][vulkan][gen_index_vtx]") {
  Modification modification;
  modification.vertex.gen_index_vtx = 1;
  CHECK(modification.value == u64{1} << 46);
  CHECK(modification.vertex.fetch_2d_as_3d == 0);
  rex::xenos::reg::SQ_PROGRAM_CNTL program_cntl{};
  program_cntl.gen_index_vtx = 1;
  CHECK(program_cntl.value == UINT32_C(0x80000000));
}

REX_TEST_CASE("gen_index_vtx is written with the setting for vertex host shader types",
              "[gpu][vulkan][gen_index_vtx]") {
  for (const HostType host_type : {HostType::kVertex, HostType::kPointListAsTriangleStrip,
                                   HostType::kRectangleListAsTriangleStrip}) {
    CAPTURE(static_cast<u32>(host_type));
    CHECK(GenIndexWritten(true, true, host_type));
    CHECK_FALSE(GenIndexWritten(true, false, host_type));
    CHECK_FALSE(GenIndexWritten(false, true, host_type));
  }
  // Domain shaders have no vertex index.
  for (const HostType host_type :
       {HostType::kLineDomainCPIndexed, HostType::kTriangleDomainCPIndexed,
        HostType::kTriangleDomainPatchIndexed, HostType::kQuadDomainCPIndexed,
        HostType::kQuadDomainPatchIndexed}) {
    CAPTURE(static_cast<u32>(host_type));
    CHECK_FALSE(GenIndexWritten(true, true, host_type));
  }
}

REX_TEST_CASE("Vertex shaders write the 24-bit vertex index to r2.x with gen_index_vtx",
              "[gpu][vulkan][gen_index_vtx]") {
  const std::vector<u32> ucode = BuildReadR2Ucode();
  // The rectangle loop writes it again for the second and third guest vertices.
  const std::pair<HostType, size_t> cases[] = {{HostType::kVertex, 1},
                                               {HostType::kPointListAsTriangleStrip, 1},
                                               {HostType::kRectangleListAsTriangleStrip, 2}};
  for (const auto& [host_type, store_count] : cases) {
    CAPTURE(static_cast<u32>(host_type));
    const Module module = Translate(ucode, host_type, true);
    const std::vector<u32> stores = module.RegisterComponentStores(2, 0);
    REQUIRE(stores.size() == store_count);
    for (const u32 value : stores) {
      CHECK(module.IsMasked24BitFloat(value));
    }
    // r0.x keeps the vertex index after the base, the clamp then converts it.
    const std::vector<u32> r0_stores = module.RegisterComponentStores(0, 0);
    REQUIRE(r0_stores.size() == store_count);
    for (const u32 value : r0_stores) {
      CHECK(module.Op(value) == spv::OpConvertUToF);
      CHECK_FALSE(module.IsMasked24BitFloat(value));
    }

    const Module off = Translate(ucode, host_type, false);
    CHECK(off.RegisterComponentStores(2, 0).empty());
    CHECK(off.RegisterComponentStores(0, 0).size() == store_count);
  }
}

REX_TEST_CASE("Memory exporting vertex shaders write the vertex index to r2.x with gen_index_vtx",
              "[gpu][vulkan][gen_index_vtx]") {
  // mad eA, r0, c0, r2 addresses the second export with r2.
  const std::vector<u32> ucode =
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kTemp);
  const Module module = Translate(ucode, HostType::kVertex, true);
  const std::vector<u32> stores = module.RegisterComponentStores(2, 0);
  REQUIRE(stores.size() == 1);
  CHECK(module.IsMasked24BitFloat(stores[0]));
  CHECK(Translate(ucode, HostType::kVertex, false).RegisterComponentStores(2, 0).empty());
}

REX_TEST_CASE("gen_index_vtx writes nothing to shaders without r2 or in domain shaders",
              "[gpu][vulkan][gen_index_vtx]") {
  const Module two_registers = Translate(BuildTwoRegisterUcode(), HostType::kVertex, true);
  CHECK(two_registers.RegisterComponentStores(2, 0).empty());
  CHECK(two_registers.RegisterComponentStores(0, 0).size() == 1);

  const Module domain = Translate(BuildReadR2Ucode(), HostType::kTriangleDomainCPIndexed, true);
  CHECK(domain.RegisterComponentStores(2, 0).empty());
}
