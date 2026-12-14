/**
 * @file        tests/unit/gpu/texture_fetch_2d_as_3d_test.cpp
 * @brief       Which 2D texture fetches read 3D and stacked textures as 3D fetches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <memory>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/texture_fetch_2d_as_3d.h"
#include "gpu_test_double.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::xenos::FetchOpDimension;
using rex::xenos::ucode::FetchOpcode;
namespace detail = rex::test::ucode_corpus_detail;

/** A fetch of the opcode and dimension into r1 from r0 and the fetch constant. */
detail::Instruction Fetch(FetchOpcode opcode, FetchOpDimension dimension, u32 fetch_constant) {
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, fetch_constant);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) | std::to_underlying(opcode);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) | (std::to_underlying(dimension) << 14);
  return fetch;
}

/** An analyzed pixel shader of the fetches, exporting r1 to oC0. */
class FetchShader {
 public:
  explicit FetchShader(const std::vector<detail::Instruction>& fetches) {
    std::vector<detail::Instruction> instructions = fetches;
    instructions.push_back(
        detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1));
    ucode_ = detail::AssembleExecs(instructions);
    shader_ = std::make_unique<rex::gpu::SPIRVShader>(
        rex::xenos::ShaderType::kPixel, 1, ucode_.data(), ucode_.size(), std::endian::native);
    rex::string::StringBuffer disassembly;
    shader_->AnalyzeUcode(disassembly, "");
  }

  const rex::gpu::Shader& Get() const { return *shader_; }

 private:
  std::vector<u32> ucode_;
  std::unique_ptr<rex::gpu::SPIRVShader> shader_;
};

rex::xenos::TextureFetch Make3D() {
  rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(0x01000000, 64, 64);
  fetch.dimension = rex::xenos::DataDimension::k3D;
  fetch.size_3d.width = 63;
  fetch.size_3d.height = 63;
  fetch.size_3d.depth = 7;
  return fetch;
}

rex::xenos::TextureFetch MakeStacked(u32 stack_depth_minus_1) {
  rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(0x01000000, 64, 64);
  fetch.stacked = 1;
  fetch.size_2d.stack_depth = stack_depth_minus_1;
  return fetch;
}

}  // namespace

REX_TEST_CASE("3D textures and stacks of more than one slice are fetched as 3D", "[gpu][texture]") {
  CHECK(rex::gpu::IsTextureFetch3DOrStacked(Make3D()));
  CHECK(rex::gpu::IsTextureFetch3DOrStacked(MakeStacked(1)));
  CHECK(rex::gpu::IsTextureFetch3DOrStacked(MakeStacked(63)));
  CHECK_FALSE(rex::gpu::IsTextureFetch3DOrStacked(MakeStacked(0)));
  // The stack depth bits are ignored unless the texture is stacked.
  rex::xenos::TextureFetch not_stacked = MakeStacked(5);
  not_stacked.stacked = 0;
  CHECK_FALSE(rex::gpu::IsTextureFetch3DOrStacked(not_stacked));
  rex::xenos::TextureFetch cube = MakeStacked(5);
  cube.dimension = rex::xenos::DataDimension::kCube;
  CHECK_FALSE(rex::gpu::IsTextureFetch3DOrStacked(cube));
  rex::xenos::TextureFetch one_d = rex::test::MakeTextureFetch2D(0x01000000, 64, 1);
  one_d.dimension = rex::xenos::DataDimension::k1D;
  CHECK_FALSE(rex::gpu::IsTextureFetch3DOrStacked(one_d));
}

REX_TEST_CASE("Only 2D tfetch and getCompTexLOD are fetched as 3D", "[gpu][texture]") {
  rex::gpu::ParsedTextureFetchInstruction instr;
  instr.dimension = FetchOpDimension::k2D;
  instr.opcode = FetchOpcode::kTextureFetch;
  CHECK(rex::gpu::IsTextureFetch2DAs3DCandidate(instr));
  instr.opcode = FetchOpcode::kGetTextureComputedLOD;
  CHECK(rex::gpu::IsTextureFetch2DAs3DCandidate(instr));
  for (const FetchOpcode opcode :
       {FetchOpcode::kGetTextureWeights, FetchOpcode::kGetTextureBorderColorFrac,
        FetchOpcode::kGetTextureGradients}) {
    CAPTURE(std::to_underlying(opcode));
    instr.opcode = opcode;
    CHECK_FALSE(rex::gpu::IsTextureFetch2DAs3DCandidate(instr));
  }
  instr.opcode = FetchOpcode::kTextureFetch;
  for (const FetchOpDimension dimension :
       {FetchOpDimension::k1D, FetchOpDimension::k3DOrStacked, FetchOpDimension::kCube}) {
    CAPTURE(std::to_underlying(dimension));
    instr.dimension = dimension;
    CHECK_FALSE(rex::gpu::IsTextureFetch2DAs3DCandidate(instr));
  }
}

REX_TEST_CASE("A shader fetches 2D from 3D when a 2D fetch constant holds a 3D or stacked texture",
              "[gpu][texture]") {
  const FetchShader shader({Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::k2D, 0),
                            Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::k3DOrStacked, 1),
                            Fetch(FetchOpcode::kGetTextureWeights, FetchOpDimension::k2D, 2)});
  rex::xenos::RegisterFile registers;
  for (u32 i = 0; i < 3; ++i) {
    rex::test::SetTextureFetch(registers, i, rex::test::MakeTextureFetch2D(0x01000000, 64, 64));
  }
  CHECK_FALSE(rex::gpu::IsShaderFetching2DFrom3D(shader.Get(), registers));
  // The 3D fetch and getWeights2D don't count.
  rex::test::SetTextureFetch(registers, 1, Make3D());
  rex::test::SetTextureFetch(registers, 2, Make3D());
  CHECK_FALSE(rex::gpu::IsShaderFetching2DFrom3D(shader.Get(), registers));
  rex::test::SetTextureFetch(registers, 0, MakeStacked(0));
  CHECK_FALSE(rex::gpu::IsShaderFetching2DFrom3D(shader.Get(), registers));
  rex::test::SetTextureFetch(registers, 0, MakeStacked(3));
  CHECK(rex::gpu::IsShaderFetching2DFrom3D(shader.Get(), registers));
  rex::test::SetTextureFetch(registers, 0, Make3D());
  CHECK(rex::gpu::IsShaderFetching2DFrom3D(shader.Get(), registers));
}

REX_TEST_CASE("Only 1D fetches keep the slice 0 copy of 3D textures when 2D fetches are 3D",
              "[gpu][texture]") {
  const FetchShader shader(
      {Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::k1D, 0),
       Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::k2D, 1),
       Fetch(FetchOpcode::kGetTextureComputedLOD, FetchOpDimension::k2D, 2),
       Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::k3DOrStacked, 3),
       Fetch(FetchOpcode::kTextureFetch, FetchOpDimension::kCube, 4),
       Fetch(FetchOpcode::kGetTextureWeights, FetchOpDimension::k2D, 5),
       Fetch(FetchOpcode::kGetTextureBorderColorFrac, FetchOpDimension::k1D, 6)});
  CHECK(rex::gpu::GetShaderTextures3DAs2DMask(shader.Get(), false) == 0b0000111);
  CHECK(rex::gpu::GetShaderTextures3DAs2DMask(shader.Get(), true) == 0b0000001);
}
