/**
 * @file        tests/unit/gpu/hlsl_translator_texture_test.cpp
 * @brief       Texture fetches and compare fetch rules of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

#include <array>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

using namespace hlsl_translator_test;

namespace {

/** The gradients of a fetch that has none. */
constexpr const char* kZeroGradients = "rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u))";

/** Emits a shader with one texture instruction. */
Emitted EmitFetch(const TexFetchFields& fetch, bool is_pixel = true) {
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return is_pixel ? Emit(program, Pixel()) : Emit(program);
}

/** True when the text holds the parts in this order. */
bool HasInOrder(const std::string& text, std::initializer_list<std::string_view> parts) {
  size_t start = 0;
  for (const std::string_view part : parts) {
    const size_t at = text.find(part, start);
    if (at == std::string::npos) {
      return false;
    }
    start = at + part.size();
  }
  return true;
}

u32 GetOpcode(rex::xenos::ucode::FetchOpcode opcode) {
  return static_cast<u32>(opcode);
}

}  // namespace

REX_TEST_CASE("A 2D texture fetch names its descriptors and applies the offsets",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"STex", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 3, 1}};
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.source = 0;
  fetch.offset_x = 1;
  fetch.offset_y = -2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  fetch.constant = 3;
  fetch.destination = 2;
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(
      emitted.text,
      "r1.xyzw = tfetch2DExact(STex_Texture2DDescriptorIndex, STex_SamplerDescriptorIndex, "
      "REX_TEXTURE_FETCH(0), r0.xy, false, uint2(1u, 4294967294u), uint4(3u, 3u, 3u, 7u), true, "
      "fetchGradients, false, 0u, 0u);");
  CHECK_HAS(
      emitted.text,
      "r2.xyzw = tfetch2DExact(Mask_Texture2DDescriptorIndex, Mask_SamplerDescriptorIndex, "
      "REX_TEXTURE_FETCH(3), r0.xy, false, uint2(1u, 4294967294u), uint4(3u, 3u, 3u, 7u), true, "
      "fetchGradients, false, 0u, 0u);");
  CHECK_HAS(emitted.text,
            "#define STex_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 720)");
  CHECK_HAS(emitted.text,
            "#define STex_SamplerDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 192)");
  CHECK_HAS(emitted.text,
            "#define Mask_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 732)");
  CHECK_HAS(emitted.text, "#define Mask_Texture2DDescriptorIndex g_ExactTextureIndexes[0][3]");
  CHECK_HAS(emitted.text, "uint Mask_SamplerDescriptorIndex : packoffset(c12.w);");
  CHECK_HAS(emitted.text, "REX_SHARED_CONSTANT_MEMBERS");
}

REX_TEST_CASE("A sampler with no table entry is named by its fetch slot", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 9;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "s9_Texture2DDescriptorIndex");
}

REX_TEST_CASE("The instructions that read a 3D, a stacked or a cube texture pass three coordinates",
              "[gpu][shader][hlsl]") {
  using rex::xenos::ucode::FetchOpcode;
  struct Case {
    u32 dimension;
    std::string_view function;
    std::string_view table;
    std::string_view volume_filters;
    bool is_cube;
  };
  constexpr Case kCases[] = {{2, "3D", "Texture3D", ", uint2(0u, 1u)", false},
                             {3, "Cube", "TextureCube", "", true}};
  for (const Case& c : kCases) {
    CAPTURE(c.dimension);
    TexFetchFields fetch;
    fetch.dimension = c.dimension;
    fetch.destination = 1;
    fetch.constant = 4;
    fetch.offset_x = 1;
    fetch.offset_y = -2;
    fetch.offset_z = 3;
    fetch.vol_mag_filter = 0;
    fetch.vol_min_filter = 1;
    fetch.register_lod = true;
    const std::string arguments = std::format(
        "REX_TEXTURE_FETCH(4), r0.xyz, false, uint3(1u, 4294967294u, 3u), uint4(3u, 3u, 3u, 7u){}, "
        "true, fetchGradients, true, tfetchLOD, 0u);",
        c.volume_filters);
    const std::string quad =
        std::format("rexGetQuadGradients(asuint(float3(r0.xyz)), iPos.xy, {});", c.is_cube);

    const Emitted texels = EmitFetch(fetch);
    REQUIRE(texels.ok);
    CHECK(HasInOrder(texels.text,
                     {quad, std::format("r1.xyzw = tfetch{0}Exact(s4_{1}DescriptorIndex, "
                                        "s4_SamplerDescriptorIndex, {2}",
                                        c.function, c.table, arguments)}));
    CHECK_LACKS(texels.text, "_Texture2DDescriptorIndex");

    fetch.opcode = GetOpcode(FetchOpcode::kGetTextureWeights);
    const Emitted weights = EmitFetch(fetch);
    REQUIRE(weights.ok);
    CHECK(HasInOrder(weights.text,
                     {quad, std::format("r1.xyzw = getWeights{}({}", c.function, arguments)}));
    CHECK_LACKS(weights.text, "DescriptorIndex");

    fetch.opcode = GetOpcode(FetchOpcode::kGetTextureComputedLOD);
    const Emitted level = EmitFetch(fetch);
    REQUIRE(level.ok);
    CHECK(HasInOrder(
        level.text, {quad, std::format("getCompTexLOD{}Exact(REX_TEXTURE_FETCH(4), fetchGradients)",
                                       c.function)}));
  }
}

REX_TEST_CASE("A layout without the fetch constants refuses a shader with a texture fetch",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.fetch_constant_texture_rules.push_back({});
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == rex::xenos::kTextureFetchConstantsName;
  });
  TexFetchFields fetch;
  TexFetchFields weights;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  for (const TexFetchFields& instruction : {fetch, weights}) {
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(instruction);
    const Emitted refused = Emit(program, Pixel(), layout);
    CHECK_FALSE(refused.ok);
    CHECK_HAS(refused.error, "the layout has no shared constant g_TextureFetchConstants");
  }

  Program no_fetch;
  no_fetch.Add(Exec(0, 1, Sequence({false}), true));
  no_fetch.AddBody(VectorOp(ALUVectorOpcode::kAdd));
  CHECK(Emit(no_fetch, Pixel(), layout).ok);
}

REX_TEST_CASE("A fetch from a slot past the rows of the fetch constants is refused",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.descriptor_table_bytes = 128;
  TexFetchFields fetch;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  for (rex::xenos::SharedConstant& constant : layout.shared_constants) {
    if (constant.name == rex::xenos::kTextureFetchConstantsName) {
      constant.count = 6;
      constant.offset = 512;
    }
  }
  fetch.constant = 3;
  Program inside;
  inside.Add(Exec(0, 1, Sequence({true}), true));
  inside.AddBody(fetch);
  CHECK(Emit(inside, Pixel(), layout).ok);
  fetch.constant = 4;
  Program past;
  past.Add(Exec(0, 1, Sequence({true}), true));
  past.AddBody(fetch);
  const Emitted refused = Emit(past, Pixel(), layout);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error ==
        "texture fetch from fetch constant 4, the shared constant g_TextureFetchConstants holds 4 "
        "slots");
}

REX_TEST_CASE("A weights fetch passes the arguments of a texture fetch and binds no view",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  fetch.constant = 5;
  fetch.destination = 1;
  fetch.offset_y = 3;
  fetch.computed_lod = false;
  const Emitted emitted = EmitFetch(fetch);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            std::format("r1.xyzw = getWeights2D(REX_TEXTURE_FETCH(5), r0.xy, false, uint2(0u, 3u), "
                        "uint4(3u, 3u, 3u, 7u), false, {}, false, 0u, 0u);",
                        kZeroGradients));
  CHECK_HAS(emitted.text, "#include \"rexglue_shader.hlsli\"");
  CHECK_LACKS(emitted.text, "DescriptorIndex");
}

REX_TEST_CASE("getCompTexLOD passes the fetch constant and the gradients", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  fetch.constant = 2;
  fetch.destination = 1;
  fetch.destination_swizzle = FetchSwizzle(kX, kFetchKeep, kFetchKeep, kFetchKeep);
  const Emitted quad = EmitFetch(fetch);
  REQUIRE(quad.ok);
  CHECK(HasInOrder(quad.text,
                   {"rexGradients fetchGradients = rexGetQuadGradients(asuint(float3(r0.xy, 0.0)), "
                    "iPos.xy, false);",
                    "r1.x = getCompTexLOD2DExact(REX_TEXTURE_FETCH(2), fetchGradients).x;"}));
  CHECK_LACKS(quad.text, "DescriptorIndex");

  fetch.dimension = 0;
  fetch.register_gradients = true;
  const Emitted registers = EmitFetch(fetch, false);
  REQUIRE(registers.ok);
  CHECK_HAS(registers.text,
            "r1.x = getCompTexLOD1DExact(REX_TEXTURE_FETCH(2), rexMakeGradients(tfetchGradientH, "
            "tfetchGradientV)).x;");

  fetch.computed_lod = false;
  const Emitted refused = EmitFetch(fetch);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error == "getCompTexLOD without the computed LOD");
}

REX_TEST_CASE("getGradients reads the quad of a pixel before the predicate",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureGradients);
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const Emitted flat = EmitFetch(fetch);
  REQUIRE(flat.ok);
  CHECK(HasInOrder(flat.text, {"float4 fetchGradients = getGradients(r0.xy, iPos.xy, false);",
                               "if (p0)", "r1.xyzw = fetchGradients;"}));
  fetch.dimension = 3;
  const Emitted cube = EmitFetch(fetch);
  REQUIRE(cube.ok);
  CHECK_HAS(cube.text, "getGradients(r0.xy, iPos.xy, true)");

  const Emitted refused = EmitFetch(fetch, false);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error == "getGradients in a vertex shader");
}

REX_TEST_CASE("A texture fetch result swizzle writes constants and keeps components",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.destination_swizzle = FetchSwizzle(kW, kFetchKeep, kFetchZero, kFetchOne);
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.x = tfetch2DExact(s0_Texture2DDescriptorIndex");
  CHECK_HAS(emitted.text, ").w;");
  CHECK_HAS(emitted.text, "r1.z = 0.0;");
  CHECK_HAS(emitted.text, "r1.w = 1.0;");
  CHECK_LACKS(emitted.text, "r1.y");
}

REX_TEST_CASE("The gradients of the quad are read before the predicate of a texture fetch",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const Emitted emitted = EmitFetch(fetch);
  REQUIRE(emitted.ok);
  CHECK(HasInOrder(emitted.text,
                   {"rexGradients fetchGradients = rexGetQuadGradients(asuint(float3(r0.xy, 0.0)), "
                    "iPos.xy, false);",
                    "if (p0)", "r1.xyzw = tfetch2DExact(s0_Texture2DDescriptorIndex"}));
}

REX_TEST_CASE("setTexLOD writes the LOD register inside its predicate", "[gpu][shader][hlsl]") {
  TexFetchFields set_lod;
  set_lod.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kSetTextureLOD);
  set_lod.source = 2;
  set_lod.source_swizzle = 0b11;
  set_lod.predicated = true;
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.computed_lod = false;
  fetch.register_lod = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(set_lod);
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK(HasInOrder(emitted.text, {"uint tfetchLOD = 0u;", "if (!p0)", "tfetchLOD = asuint(r2.w);",
                                  "r1.xyzw = tfetch2DExact("}));
  CHECK_HAS(emitted.text, std::format("false, {}, true, tfetchLOD, 0u);", kZeroGradients));
}

REX_TEST_CASE("The gradient registers start with the largest gradient and hold the last write",
              "[gpu][shader][hlsl]") {
  TexFetchFields horizontal;
  horizontal.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kSetTextureGradientsHorz);
  horizontal.source = 2;
  TexFetchFields vertical = horizontal;
  vertical.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kSetTextureGradientsVert);
  vertical.source = 3;
  vertical.predicated = true;
  vertical.predicate_condition = true;
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_gradients = true;
  Program program;
  program.Add(Exec(0, 3, Sequence({true, true, true}), true));
  program.AddBody(horizontal);
  program.AddBody(vertical);
  program.AddBody(fetch);
  for (const bool is_pixel : {true, false}) {
    CAPTURE(is_pixel);
    const Emitted emitted = is_pixel ? Emit(program, Pixel()) : Emit(program);
    REQUIRE(emitted.ok);
    CHECK(HasInOrder(emitted.text,
                     {"uint3 tfetchGradientH = uint3(0x47FFE000u, 0x47FFE000u, 0x47FFE000u);",
                      "uint3 tfetchGradientV = uint3(0x47FFE000u, 0x47FFE000u, 0x47FFE000u);",
                      "tfetchGradientH = asuint(r2.xyz);", "if (p0)",
                      "tfetchGradientV = asuint(r3.xyz);", "r1.xyzw = tfetch2DExact("}));
    CHECK_HAS(emitted.text,
              "true, rexMakeGradients(tfetchGradientH, tfetchGradientV), false, 0u, 0u);");
    CHECK_LACKS(emitted.text, "rexGetQuadGradients");
  }
  // A fetch without the computed LOD reads no gradient.
  fetch.computed_lod = false;
  const Emitted emitted = EmitFetch(fetch);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "tfetchGradient");
}

REX_TEST_CASE("A texture fetch passes the level sources and the bias of its instruction",
              "[gpu][shader][hlsl]") {
  for (const bool is_pixel : {true, false}) {
    for (const bool computed_lod : {true, false}) {
      for (const bool register_lod : {true, false}) {
        for (const int bias : {0, 16, -8}) {
          CAPTURE(is_pixel, computed_lod, register_lod, bias);
          TexFetchFields fetch;
          fetch.destination = 1;
          fetch.computed_lod = computed_lod;
          fetch.register_lod = register_lod;
          fetch.lod_bias = bias;
          const Emitted emitted = EmitFetch(fetch, is_pixel);
          REQUIRE(emitted.ok);
          const bool uses_quad = is_pixel && computed_lod;
          CHECK_HAS(
              emitted.text,
              std::format("r1.xyzw = tfetch2DExact(s0_Texture2DDescriptorIndex, "
                          "s0_SamplerDescriptorIndex, REX_TEXTURE_FETCH(0), r0.xy, false, "
                          "uint2(0u, 0u), uint4(3u, 3u, 3u, 7u), {}, {}, {}, {}, {}u);",
                          computed_lod, uses_quad ? "fetchGradients" : kZeroGradients, register_lod,
                          register_lod ? "tfetchLOD" : "0u", static_cast<u32>(bias)));
          CHECK((emitted.text.find("rexGetQuadGradients") != std::string::npos) == uses_quad);
          CHECK((emitted.text.find("uint tfetchLOD = 0u;") != std::string::npos) == register_lod);
        }
      }
    }
  }
}

REX_TEST_CASE("A texture fetch passes the filters and the coordinate form of its instruction",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.mag_filter = 0;
  fetch.min_filter = 1;
  fetch.mip_filter = 2;
  fetch.aniso_filter = 5;
  fetch.unnormalized = true;
  const Emitted emitted = EmitFetch(fetch);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r0.xy, true, uint2(0u, 0u), uint4(0u, 1u, 2u, 5u), true");
}

REX_TEST_CASE("A 1D texture fetch passes one coordinate and one offset", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 0;
  fetch.destination = 1;
  fetch.source_swizzle = 0b11;
  fetch.offset_x = -1;
  fetch.offset_y = 2;
  TexFetchFields weights = fetch;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  program.AddBody(weights);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK(
      HasInOrder(emitted.text,
                 {"rexGetQuadGradients(asuint(float3(r0.w, 0.0, 0.0)), iPos.xy, false);",
                  "r1.xyzw = tfetch1DExact(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
                  "REX_TEXTURE_FETCH(0), r0.w, false, 4294967295u, uint4(3u, 3u, 3u, 7u), true, "
                  "fetchGradients, false, 0u, 0u);",
                  "r2.xyzw = getWeights1D(REX_TEXTURE_FETCH(0), r0.w, false, 4294967295u, "}));
}

REX_TEST_CASE("The border color fetch is refused", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureBorderColorFrac);
  const Emitted refused = EmitFetch(fetch);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error == "texture fetch operation getBCF2D");
}

REX_TEST_CASE("A texture fetch from a slot past the descriptor tables is refused",
              "[gpu][shader][hlsl]") {
  TexFetchFields last;
  last.constant = 15;
  Program fits;
  fits.Add(Exec(0, 1, Sequence({true}), true));
  fits.AddBody(last);
  CHECK(Emit(fits, Pixel()).ok);

  TexFetchFields past;
  past.constant = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(past);
  const Emitted emitted = Emit(program, Pixel());
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "fetch constant 16");
  CHECK_HAS(emitted.error, "slots 0 to 15");
}

namespace {

constexpr const char* kShadowFunction = "shadowCompare({texture}, {uv}, {ref})";

Fixture MakeShadowFixture() {
  Fixture fixture = Pixel();
  fixture.constants = {{"ShadowMap", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 1, 1}};
  return fixture;
}

/** A layout with one compare rule for the program on each of the registers. */
ShaderBindingLayout MakeShadowLayout(const Program& program,
                                     const std::vector<u32>& registers = {1}) {
  ShaderBindingLayout layout = MakeTestLayout();
  const u64 hash = GetShaderHashOf(program, MakeShadowFixture());
  for (const u32 register_index : registers) {
    layout.compare_fetch.push_back({{hash}, register_index, kShadowFunction, false});
  }
  return layout;
}

/** A fetch of the x component of the sampler of a fetch slot into a register. */
TexFetchFields TapFetch(u32 destination, u32 slot = 0) {
  TexFetchFields fetch;
  fetch.destination = destination;
  fetch.constant = slot;
  fetch.destination_swizzle = FetchSwizzle(kX, kFetchKeep, kFetchKeep, kFetchKeep);
  return fetch;
}

/** A greater-than compare of two registers into the x component of a register. */
ALU TapCompare(u32 destination, u32 tap, u32 ref) {
  ALU alu = VectorOp(ALUVectorOpcode::kSgt, destination, 0b0001);
  alu.src1_register = tap;
  alu.src2_register = ref;
  return alu;
}

}  // namespace

REX_TEST_CASE("A compare of taps of a rule register becomes the rule function",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "compareUV0[0] = r0.xy;");
  CHECK_STATEMENT(emitted.text,
                  "v = float4(shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], "
                  "r3.x), 0.0, 0.0, 0.0);");
  CHECK_STATEMENT(emitted.text, "float2 compareUV0[8] = (float2[8])0;");
  CHECK_LACKS(emitted.text, "r1 > r3");
  REQUIRE(report.compare_fetch.size() == 1);
  CHECK(report.compare_fetch[0] == 1);
  CHECK(report.compare_fetch_skipped[0] == 0);
}

REX_TEST_CASE("The coordinate is saved before the fetch that overwrites its register",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(0));
  program.AddBody(TapCompare(2, 0, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program, {0}), report);
  REQUIRE(emitted.ok);
  const size_t save = emitted.text.find("compareUV0[0] = r0.xy;");
  const size_t fetch = emitted.text.find("r0.x = tfetch2DExact(ShadowMap_Texture2DDescriptorIndex");
  REQUIRE(save != std::string::npos);
  REQUIRE(fetch != std::string::npos);
  CHECK(save < fetch);
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("The center of a compare rule is the mean of the taps of every rule of the shader",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 6, Sequence({true, true, true, true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapFetch(4));
  program.AddBody(TapFetch(5, 1));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  program.AddBody(TapCompare(6, 5, 3));
  ShaderBindingLayout layout = MakeShadowLayout(program, {1, 4, 5});
  for (auto& rule : layout.compare_fetch) {
    rule.function = "f({uv}, {center})";
  }
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, MakeShadowFixture(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = float4(f(compareUV0[1], ((compareUV0[0] + compareUV1[0] + compareUV0[1]) / "
                  "3.0)), 0.0, 0.0, 0.0);");
  CHECK_STATEMENT(emitted.text,
                  "v = float4(f(compareUV2[0], ((compareUV2[0]) / 1.0)), 0.0, 0.0, 0.0);");
}

REX_TEST_CASE("The center of a compare rule holds no tap of another bool constant",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(CondExec(3, true, 1, 1, Sequence({true})));
  program.Add(Exec(2, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapFetch(4));
  program.AddBody(TapCompare(2, 1, 3));
  ShaderBindingLayout layout = MakeShadowLayout(program, {1, 4});
  layout.compare_fetch[0].function = "f({center})";
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, MakeShadowFixture(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = float4(f(((compareUV0[0]) / 1.0)), 0.0, 0.0, 0.0);");
}

REX_TEST_CASE("A write to the tap register forgets the tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 1, 0b0001));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A fetch into another register or with an offset or a predicate is not a tap",
              "[gpu][shader][hlsl]") {
  TexFetchFields other = TapFetch(1, 1);
  TexFetchFields offset = TapFetch(4);
  offset.offset_x = 1;
  TexFetchFields predicated = TapFetch(5);
  predicated.predicated = true;
  Program program;
  program.Add(Exec(0, 6, Sequence({true, true, true, false, false, false}), true));
  program.AddBody(other);
  program.AddBody(offset);
  program.AddBody(predicated);
  program.AddBody(TapCompare(10, 1, 3));
  program.AddBody(TapCompare(11, 4, 3));
  program.AddBody(TapCompare(12, 5, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program, {4, 5}), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_LACKS(emitted.text, "compareUV0");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A rule listing other shaders rewrites nothing", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  ShaderBindingLayout layout = MakeShadowLayout(program);
  layout.compare_fetch[0].shaders[0] ^= 1;
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, MakeShadowFixture(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A compare of a value that is not a tap is emitted as it is", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 7, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_HAS(emitted.text, "v = float4(r7 > r3);");
}

REX_TEST_CASE("A compare whose result overwrites a source is emitted as it is",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(1, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A rule stores at most eight fetches in a shader", "[gpu][shader][hlsl]") {
  Program program;
  for (u32 i = 0; i < 3; ++i) {
    program.Add(Exec(i * 6, 6, Sequence({true, false, true, false, true, false}), i == 2));
  }
  for (u32 i = 0; i < 9; ++i) {
    program.AddBody(TapFetch(1));
    program.AddBody(TapCompare(11 + i, 1, 10));
  }
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK(HLSLShaderTranslator::kMaxCompareTaps == 8);
  CHECK_HAS(emitted.text, "compareUV0[7] = r0.xy;");
  CHECK_LACKS(emitted.text, "compareUV0[8] = r0.xy;");
  CHECK_HAS(emitted.text, "compareUV0[7], r10.x)");
  CHECK_HAS(emitted.text, "v = float4(r1 > r10);");
  CHECK(report.compare_fetch[0] == 8);
  CHECK(report.compare_fetch_skipped[0] == 1);
}

REX_TEST_CASE("A tap fetched under a bool constant is used by a later block with the same test",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(CondExec(5, true, 0, 1, Sequence({true})));
  program.Add(CondExec(5, true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A tap is not used by a block under another bool constant or the other polarity",
              "[gpu][shader][hlsl]") {
  Program other_constant;
  other_constant.Add(CondExec(5, true, 0, 1, Sequence({true})));
  other_constant.Add(CondExec(6, true, 1, 1, Sequence({false}), true));
  other_constant.AddBody(TapFetch(1));
  other_constant.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted constant_emitted =
      EmitRules(other_constant, MakeShadowFixture(), MakeShadowLayout(other_constant), report);
  REQUIRE(constant_emitted.ok);
  CHECK_LACKS(constant_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);

  Program other_polarity;
  other_polarity.Add(CondExec(5, true, 0, 1, Sequence({true})));
  other_polarity.Add(CondExec(5, false, 1, 1, Sequence({false}), true));
  other_polarity.AddBody(TapFetch(1));
  other_polarity.AddBody(TapCompare(2, 1, 3));
  const Emitted polarity_emitted =
      EmitRules(other_polarity, MakeShadowFixture(), MakeShadowLayout(other_polarity), report);
  REQUIRE(polarity_emitted.ok);
  CHECK_LACKS(polarity_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);

  Program unconditional;
  unconditional.Add(CondExec(5, true, 0, 1, Sequence({true})));
  unconditional.Add(Exec(1, 1, Sequence({false}), true));
  unconditional.AddBody(TapFetch(1));
  unconditional.AddBody(TapCompare(2, 1, 3));
  const Emitted unconditional_emitted =
      EmitRules(unconditional, MakeShadowFixture(), MakeShadowLayout(unconditional), report);
  REQUIRE(unconditional_emitted.ok);
  CHECK_LACKS(unconditional_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("An unconditional tap is used inside a conditional block", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(CondExec(5, true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A fetch under the predicate stores no tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(PredExec(true, 0, 1, Sequence({true})));
  program.Add(PredExec(true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_LACKS(emitted.text, "compareUV0");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A jump between the fetch and the compare forgets the tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(Jump(3, false, false, 7, true));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A trimmed shader keeps the fetch whose value a compare rewrite reads",
              "[gpu][shader][hlsl]") {
  ALU colour = VectorOp(ALUVectorOpcode::kAdd, 0);
  colour.export_data = true;
  colour.src1_register = 2;
  colour.src2_register = 2;
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  program.AddBody(colour);
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitWith(program, MakeShadowFixture(), MakeShadowLayout(program), &report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "compareUV0[0] = r0.xy;");
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

namespace {

/** The dwords of the class of an 8_8_8_8 texture with linear filters and a clamp mode for x. */
std::array<u32, 6> MakeClassWords(u32 clamp_mode) {
  return {clamp_mode << 10, 6, 0, 0x00A80D10, 0, 0x200};
}

/** A layout with one texture class for each clamp mode. */
ShaderBindingLayout MakeTextureClassLayout(std::initializer_list<u32> clamp_modes) {
  ShaderBindingLayout layout = MakeTestLayout();
  for (const u32 clamp_mode : clamp_modes) {
    layout.texture_classes.push_back({MakeClassWords(clamp_mode), {}, {}, false});
  }
  return layout;
}

/** A pixel shader that writes the result of each fetch to a color, with nothing trimmed. */
Program MakeFetchProgram(const std::vector<TexFetchFields>& fetches) {
  Program program;
  const u32 count = static_cast<u32>(fetches.size());
  REQUIRE(count <= 6);
  program.Add(Exec(0, count, (1u << (count * 2)) / 3, true));
  for (const TexFetchFields& fetch : fetches) {
    program.AddBody(fetch);
  }
  return program;
}

size_t CountText(const std::string& text, std::string_view part) {
  size_t count = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
    ++count;
  }
  return count;
}

/** The text without the lines between `#ifdef REX_TEXTURE_CLASSES` and its `#else` or `#endif`. */
std::string RemoveTextureClasses(const std::string& text) {
  enum class Part : rex::u8 { kNone, kClasses, kGeneral };
  Part part = Part::kNone;
  std::string out;
  size_t start = 0;
  while (start < text.size()) {
    const size_t end = text.find('\n', start) + 1;
    const std::string line = text.substr(start, end - start);
    const std::string_view content = std::string_view(line).substr(line.find_first_not_of('\t'));
    start = end;
    if (part == Part::kNone && content == "#ifdef REX_TEXTURE_CLASSES\n") {
      part = Part::kClasses;
    } else if (part == Part::kClasses && content == "#else\n") {
      part = Part::kGeneral;
    } else if (part != Part::kNone && content == "#endif\n") {
      part = Part::kNone;
    } else if (part != Part::kClasses) {
      out += line;
    }
  }
  return out;
}

}  // namespace

REX_TEST_CASE(
    "A fetch from a slot with texture classes calls the function of the class that matches",
    "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  fetch.offset_x = 1;
  const Program program = MakeFetchProgram({fetch});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), MakeTextureClassLayout({0, 2}), report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{1, 1});
  CHECK_STATEMENT(
      emitted.text,
      "bool slot3Class1 = (slot3Word0 & 0x0007FFFCu) == 0x00000800u && (slot3Word1 & 0x0000043Fu) "
      "== 0x00000006u && (slot3Word3 & 0x8FF81FFFu) == 0x00A80D10u && (slot3Word4 & 0x00000C03u) "
      "== 0x00000000u && (slot3Word5 & 0x000007F8u) == 0x00000200u;");
  const std::string call =
      "rexFetchByClass(slot3Class0 ? 1u : slot3Class1 ? 2u : 0u, slot3Texture, slot3Word0, "
      "slot3Word1, slot3Word2, slot3Word3, slot3Word4, "
      "slot3Word5, fetchCoord.x, fetchCoord.y, 0u, 1u, 0u, 3u, 3u, 3u, 7u, 1u, 1u, iPos.x, "
      "iPos.y, 0u, 0u, 0u, 0u, 0u, 0u, 0u, fetchX, fetchY, fetchZ, fetchW);";
  CHECK(InOrder(
      emitted.text,
      {"#ifdef REX_TEXTURE_CLASSES", "REX_NOINLINE", "#endif", "void main(",
       "#ifdef REX_TEXTURE_CLASSES", "uint slot3Texture = s3_Texture2DDescriptorIndex;",
       "uint slot3Word0 = REX_TEXTURE_FETCH_WORD(3, 0u);",
       "uint slot3Word5 = REX_TEXTURE_FETCH_WORD(3, 5u);", "#endif", "#ifdef REX_TEXTURE_CLASSES",
       "{", "uint2 fetchCoord = asuint(r0.xy);", "uint fetchX, fetchY, fetchZ, fetchW;", call,
       "r1.xyzw = asfloat(uint4(fetchX, fetchY, fetchZ, fetchW));", "}", "#else", "#endif"}));
  // A header without the macro gets the shader of a layout without classes.
  CHECK(RemoveTextureClasses(emitted.text) == Emit(program, Pixel()).text);
}

REX_TEST_CASE(
    "The fetches of a shader share the functions of a class with the same instruction form",
    "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  TexFetchFields other_slot = fetch;
  other_slot.constant = 5;
  TexFetchFields biased = fetch;
  biased.lod_bias = 4;
  TexFetchFields one_component = fetch;
  one_component.destination_swizzle = FetchSwizzle(kZ, kFetchKeep, kFetchKeep, kFetchKeep);
  const Program program = MakeFetchProgram({fetch, other_slot, biased, one_component, fetch});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), MakeTextureClassLayout({0}), report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{5});
  CHECK(CountText(emitted.text, "\nREX_NOINLINE\n") == 1);
  CHECK(CountText(emitted.text, "void rexFetchClass") == 3);
  CHECK(CountText(emitted.text, "void rexFetchClass2(") == 1);
  CHECK(CountText(emitted.text, "bool slot0Class0 = ") == 1);
  CHECK(CountText(emitted.text, "bool slot5Class0 = ") == 1);
  CHECK_HAS(emitted.text, "rexFetchByClass(slot5Class0 ? 1u : 0u, slot5Texture, ");
  CHECK_HAS(emitted.text, "rexFetchByClass(slot0Class0 ? 3u : 0u, slot0Texture, ");
  CHECK_HAS(emitted.text, "pixelX, float pixelY, REX_OUT(uint) z)");
  CHECK_STATEMENT(emitted.text, "r1.x = asfloat(uint4(fetchX, fetchY, fetchZ, fetchW)).z;");
}

REX_TEST_CASE("The fetches of a shader with different offsets share one function of a class",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  TexFetchFields first = fetch;
  first.offset_x = -3;
  TexFetchFields second = fetch;
  second.offset_y = 2;
  const Program program = MakeFetchProgram({fetch, first, second});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), MakeTextureClassLayout({0}), report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{3});
  CHECK(CountText(emitted.text, "void rexFetchClass") == 2);
  CHECK(CountText(emitted.text, "uint texCoordY, uint offsetX, uint offsetY, ") == 1);
  CHECK_HAS(emitted.text, "fetchCoord.x, fetchCoord.y, 0u, 4294967293u, 0u, ");
  CHECK_HAS(emitted.text, "fetchCoord.x, fetchCoord.y, 0u, 0u, 2u, ");
}

REX_TEST_CASE(
    "A fetch that a predicate can skip passes its gradients to the functions of the classes",
    "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  constexpr std::string_view kQuad =
      "rexGradients fetchGradients = rexGetQuadGradients(asuint(float3(r0.xy, 0.0)), iPos.xy, "
      "false);";
  const std::string gradients =
      "1u, 0u, 0.0, 0.0, fetchGradients.horizontal.x, fetchGradients.horizontal.y, "
      "fetchGradients.vertical.x, fetchGradients.vertical.y, 0u, 0u, 0u, fetchX";
  const auto emit = [](const Program& program, const Fixture& fixture) {
    HLSLShaderTranslator::RuleReport report;
    const Emitted emitted = EmitRules(program, fixture, MakeTextureClassLayout({0}), report);
    REQUIRE(emitted.ok);
    CHECK(report.texture_class == std::vector<u32>{1});
    return emitted.text;
  };

  TexFetchFields predicated = fetch;
  predicated.predicated = true;
  predicated.predicate_condition = true;
  const std::string instruction = emit(MakeFetchProgram({predicated}), Pixel());
  CHECK(InOrder(instruction, {"#ifdef REX_TEXTURE_CLASSES", "{", kQuad, "if (p0)", "{",
                              "uint2 fetchCoord = asuint(r0.xy);"}));
  CHECK_HAS(instruction, gradients);

  Program exec;
  exec.Add(PredExec(true, 0, 1, Sequence({true})));
  exec.Add(Exec(1, 0, 0, true));
  exec.AddBody(fetch);
  CHECK_HAS(emit(exec, Pixel()), gradients);

  // The jump skips the fetch for the pixels with the predicate.
  Program jump;
  jump.Add(Jump(2, false, true, 0, true));
  jump.Add(Exec(0, 1, Sequence({true})));
  jump.Add(Exec(1, 0, 0, true));
  jump.AddBody(fetch);
  CHECK_HAS(emit(jump, Pixel()), gradients);

  // A bool constant is the same for every pixel.
  Program conditional;
  conditional.Add(CondExec(130, true, 0, 1, Sequence({true})));
  conditional.Add(Exec(1, 0, 0, true));
  conditional.AddBody(fetch);
  CHECK_HAS(emit(conditional, Pixel()),
            "1u, 1u, iPos.x, iPos.y, 0u, 0u, 0u, 0u, 0u, 0u, 0u, fetchX");

  // A vertex shader has no quad.
  const std::string vertex = emit(MakeFetchProgram({fetch}), Fixture{});
  CHECK_LACKS(vertex, "iPos");
  CHECK_HAS(vertex, "rexGradients fetchGradients = rexMakeGradients(uint3(0u, 0u, 0u), ");
}

REX_TEST_CASE("The limit of texture classes counts the classes of a slot with a function",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  TexFetchFields point = fetch;
  point.mag_filter = 0;
  point.min_filter = 0;
  const Program program = MakeFetchProgram({fetch, point});
  ShaderBindingLayout layout = MakeTextureClassLayout({0, 1, 2, 3});
  layout.texture_class_limit = 2;
  // The first class holds a format without a function.
  layout.texture_classes[0].words[1] = 7;
  layout.texture_classes[2].slots = {4};
  HLSLShaderTranslator::RuleReport report;
  Emitted emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{0, 1, 0, 1});
  CHECK(report.texture_class_without_function == std::vector<u32>{2, 1, 0, 1});
  CHECK(report.texture_class_over_limit == std::vector<u32>{0, 0, 0, 0});
  CHECK(CountText(emitted.text, "\trexFetchByClass(") == 1);

  layout.texture_class_limit = 1;
  emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{0, 1, 0, 0});
  CHECK(report.texture_class_over_limit == std::vector<u32>{0, 0, 0, 1});
  CHECK_LACKS(emitted.text, "slot0Class1");
}

REX_TEST_CASE("A shader that no texture class applies to has the text of a layout without classes",
              "[gpu][shader][hlsl]") {
  using rex::xenos::ucode::FetchOpcode;
  TexFetchFields fetch;
  fetch.destination = 1;
  TexFetchFields cube = fetch;
  cube.dimension = 3;
  cube.constant = 1;
  TexFetchFields weights = fetch;
  weights.opcode = GetOpcode(FetchOpcode::kGetTextureWeights);
  weights.constant = 1;
  TexFetchFields level = weights;
  level.opcode = GetOpcode(FetchOpcode::kGetTextureComputedLOD);
  const Program program = MakeFetchProgram({fetch, cube, weights, level});
  const std::string general = Emit(program, Pixel()).text;
  const u64 hash = GetShaderHashOf(program, Pixel());

  ShaderBindingLayout layout = MakeTextureClassLayout({0});
  layout.texture_classes[0].slots = {1};
  HLSLShaderTranslator::RuleReport report;
  CHECK(EmitRules(program, Pixel(), layout, report).text == general);
  CHECK(report.texture_class == std::vector<u32>{0});

  layout.texture_classes[0].slots.clear();
  layout.texture_classes[0].shaders = {hash ^ 1};
  CHECK(EmitRules(program, Pixel(), layout, report).text == general);

  layout.texture_classes[0].shaders = {hash ^ 1, hash};
  CHECK(EmitRules(program, Pixel(), layout, report).text != general);
  CHECK(report.texture_class == std::vector<u32>{1});
}

REX_TEST_CASE("A fetch that a compare rule takes calls no function of a texture class",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.destination_swizzle = FetchSwizzle(kX, kFetchKeep, kFetchKeep, kFetchKeep);
  TexFetchFields other = fetch;
  other.destination = 2;
  const Program program = MakeFetchProgram({fetch, other});
  ShaderBindingLayout layout = MakeTextureClassLayout({0});
  layout.compare_fetch.push_back(
      {{GetShaderHashOf(program, Pixel())}, 1, "f({texture}, {uv}, {ref})", true});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK(report.texture_class == std::vector<u32>{1});
  CHECK(CountText(emitted.text, "\trexFetchByClass(") == 1);
  CHECK_STATEMENT(emitted.text, "r2.x = asfloat(uint4(fetchX, fetchY, fetchZ, fetchW)).x;");
}

REX_TEST_CASE("Only the slots of the exact texture rules are exact with fast textures",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  TexFetchFields other = fetch;
  other.constant = 2;
  other.destination = 2;
  const Program program = MakeFetchProgram({fetch, other});
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.exact_texture_rules.push_back({{}, {3}, false});
  layout.exact_texture_rules.push_back({{}, {4}, true});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "#include \"rexglue_shader.hlsli\"");
  CHECK_HAS(emitted.text, "r1.xyzw = tfetch2DExact(s3_Texture2DDescriptorIndex, ");
  CHECK_HAS(emitted.text, "r2.xyzw = tfetch2D(s2_Texture2DDescriptorIndex, ");
  CHECK_HAS(emitted.text, "#define s3_Texture2DDescriptorIndex g_ExactTextureIndexes[0][3]");
  CHECK_HAS(emitted.text, "uint s2_Texture2DDescriptorIndex : packoffset(c0.z);");
  CHECK(report.exact_texture == std::vector<u32>{1, 0});
}

REX_TEST_CASE("A layout without the exact texture indexes refuses a shader with an exact slot",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  const Program program = MakeFetchProgram({fetch});
  ShaderBindingLayout layout = MakeTestLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == rex::xenos::kExactTextureIndexesName;
  });
  const Emitted missing = Emit(program, Pixel(), layout);
  CHECK_FALSE(missing.ok);
  CHECK_HAS(missing.error, "the layout has no shared constant g_ExactTextureIndexes");

  layout.shared_constants.push_back({std::string(rex::xenos::kExactTextureIndexesName),
                                     rex::xenos::SharedConstantType::kUint, 720, 12});
  const Emitted wrong = Emit(program, Pixel(), layout);
  CHECK_FALSE(wrong.ok);
  CHECK_HAS(wrong.error, "g_ExactTextureIndexes needs uint4 rows that hold the index 0");
}

namespace {

/** A reference layout with only fetch constant slots. */
ShaderBindingLayout MakeFetchConstantLayout() {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.fetch_constant_texture_rules.push_back({});
  return layout;
}

/** Emits a shader with one texture instruction of a layout. */
Emitted EmitWithLayout(const TexFetchFields& fetch, bool is_pixel,
                       const ShaderBindingLayout& layout) {
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return Emit(program, is_pixel ? Pixel() : Fixture{}, layout);
}

/** Emits a shader with one texture instruction of a fetch constant slot. */
Emitted EmitFetchConstantSlot(const TexFetchFields& fetch, bool is_pixel = true) {
  return EmitWithLayout(fetch, is_pixel, MakeFetchConstantLayout());
}

/** Emits a shader with one texture instruction of a fast slot. */
Emitted EmitFastFetch(const TexFetchFields& fetch, bool is_pixel = true) {
  return EmitWithLayout(fetch, is_pixel, MakeReferenceLayout());
}

}  // namespace

REX_TEST_CASE("A fetch of a fetch constant slot calls the functions that apply it",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 dimension;
    std::string_view function;
    std::string_view table;
    std::string_view coordinate;
    std::string_view offset;
    std::string_view volume_filters;
    std::string_view gradients;
  };
  constexpr Case kCases[] = {
      {0, "1D", "Texture2D", "r0.x", "0u", "", "rexGetHostGradients(float3(r0.x, 0.0, 0.0));"},
      {1, "2D", "Texture2D", "r0.xy", "uint2(0u, 0u)", "",
       "rexGetHostGradients(float3(r0.xy, 0.0));"},
      {2, "3D", "Texture3D", "r0.xyz", "uint3(0u, 0u, 0u)", ", uint2(3u, 3u)",
       "rexGetHostGradients(float3(r0.xyz));"},
      {3, "Cube", "TextureCube", "r0.xyz", "uint3(0u, 0u, 0u)", "",
       "rexGetHostCubeGradients(REX_TEXTURE_FETCH(0), r0.xyz, false, uint3(0u, 0u, 0u));"}};
  for (const Case& c : kCases) {
    CAPTURE(c.dimension);
    TexFetchFields fetch;
    fetch.dimension = c.dimension;
    fetch.destination = 1;
    const Emitted emitted = EmitFetchConstantSlot(fetch);
    REQUIRE(emitted.ok);
    CHECK(emitted.cube_textures == (c.dimension == 3 ? 1u : 0u));
    CHECK_HAS(emitted.text, "#include \"rexglue_shader_texture.hlsli\"");
    CHECK_LACKS(emitted.text, "g_ExactTextureIndexes");
    CHECK_LACKS(emitted.text, "rexGetQuadGradients");
    CHECK(HasInOrder(
        emitted.text,
        {std::format("rexGradients fetchGradients = {}", c.gradients),
         std::format(
             "r1.xyzw = tfetch{}FetchConstant(s0_{}DescriptorIndex, s0_SamplerDescriptorIndex, "
             "REX_TEXTURE_FETCH(0), {}, false, {}, uint4(3u, 3u, 3u, 7u){}, true, "
             "fetchGradients, false, 0u, 0u);",
             c.function, c.table, c.coordinate, c.offset, c.volume_filters)}));
  }
}

REX_TEST_CASE("getCompTexLOD of a fetch constant slot reads the coordinate before the predicate",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const Emitted emitted = EmitFetchConstantSlot(fetch);
  REQUIRE(emitted.ok);
  CHECK(HasInOrder(emitted.text, {"float4 fetchLOD = getCompTexLOD2D(s0_Texture2DDescriptorIndex, "
                                  "s0_SamplerDescriptorIndex, REX_TEXTURE_FETCH(0), r0.xy, false);",
                                  "if (p0)", "r1.xyzw = fetchLOD"}));
}

REX_TEST_CASE("A predicated fetch of a fetch constant slot takes the gradients of every pixel",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const Emitted emitted = EmitFetchConstantSlot(fetch);
  REQUIRE(emitted.ok);
  CHECK(HasInOrder(emitted.text, {"rexGetHostGradients(float3(r0.xy, 0.0));", "if (p0)",
                                  "r1.xyzw = tfetch2DFetchConstant("}));
}

REX_TEST_CASE("A fetch of a fetch constant slot takes the LOD that the console applies",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_lod = true;
  fetch.lod_bias = 8;
  const Emitted pixel = EmitFetchConstantSlot(fetch);
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "true, fetchGradients, true, tfetchLOD, 8u);");
  // A vertex shader without register gradients has no computed and no register LOD.
  const Emitted vertex = EmitFetchConstantSlot(fetch, false);
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, std::format("false, {}, false, 0u, 8u);", kZeroGradients));

  fetch.register_gradients = true;
  const Emitted registers = EmitFetchConstantSlot(fetch, false);
  REQUIRE(registers.ok);
  CHECK_HAS(registers.text,
            "true, rexMakeGradients(tfetchGradientH, tfetchGradientV), true, tfetchLOD, 8u);");
  CHECK_LACKS(registers.text, "rexGetHostGradients");
}

REX_TEST_CASE("getWeights of a fetch constant slot reads the coordinate that its fetch cuts",
              "[gpu][shader][hlsl]") {
  TexFetchFields weights;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 1;
  weights.unnormalized = true;
  weights.offset_x = 1;
  const Emitted emitted = EmitFetchConstantSlot(weights);
  REQUIRE(emitted.ok);
  CHECK_HAS(
      emitted.text,
      "getWeights2D(REX_TEXTURE_FETCH(0), rexGetHostWeightsCoordinate2D(REX_TEXTURE_FETCH(0), "
      "r0.xy, true, uint2(1u, 0u)), false, uint2(0u, 0u), ");
  CHECK_HAS(emitted.text, "rexGetQuadGradients(asuint(float3(r0.xy, 0.0)), iPos.xy, false);");
}

REX_TEST_CASE("The gradient registers of a cube fetch are face gradients for every slot",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.dimension = 3;
  fetch.register_gradients = true;
  for (const bool is_pixel : {false, true}) {
    CAPTURE(is_pixel);
    const Emitted host = EmitFetchConstantSlot(fetch, is_pixel);
    REQUIRE(host.ok);
    CHECK_HAS(host.text,
              "rexGetHostCubeRegisterGradients(REX_TEXTURE_FETCH(0), r0.xyz, false, "
              "tfetchGradientH, tfetchGradientV)");
    CHECK_LACKS(host.text, "rexMakeGradients(tfetchGradientH, tfetchGradientV)");
  }

  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted exact = Emit(program, Pixel(), MakeTestLayout());
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "rexMakeGradients(tfetchGradientH, tfetchGradientV)");
  CHECK_LACKS(exact.text, "rexGetHostCubeRegisterGradients");

  TexFetchFields weights = fetch;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  const Emitted registers = EmitFetchConstantSlot(weights, false);
  REQUIRE(registers.ok);
  CHECK_HAS(registers.text, "rexMakeGradients(tfetchGradientH, tfetchGradientV)");
  CHECK_LACKS(registers.text, "rexGetHostCubeRegisterGradients");
  weights.register_gradients = false;
  const Emitted quad = EmitFetchConstantSlot(weights);
  REQUIRE(quad.ok);
  CHECK_HAS(quad.text, "rexGetQuadGradients(asuint(float3(r0.xyz)), iPos.xy, true)");
  CHECK_LACKS(quad.text, "rexGetHostCubeGradients");
}

REX_TEST_CASE("getWeights of a fetch constant slot keeps the gradients in texels",
              "[gpu][shader][hlsl]") {
  for (const u32 dimension : {0u, 1u, 2u, 3u}) {
    CAPTURE(dimension);
    TexFetchFields weights;
    weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
    weights.destination = 1;
    weights.dimension = dimension;
    weights.unnormalized = true;
    const Emitted quad = EmitFetchConstantSlot(weights);
    REQUIRE(quad.ok);
    CHECK_HAS(quad.text, "true, rexMakeTexelGradients(fetchGradients), false, 0u, 0u);");
    weights.register_gradients = true;
    const Emitted registers = EmitFetchConstantSlot(weights, false);
    REQUIRE(registers.ok);
    CHECK_HAS(registers.text,
              "true, rexMakeTexelGradients(rexMakeGradients(tfetchGradientH, tfetchGradientV)), ");

    weights.unnormalized = false;
    const Emitted normalized = EmitFetchConstantSlot(weights);
    REQUIRE(normalized.ok);
    CHECK_LACKS(normalized.text, "rexMakeTexelGradients");
    weights.unnormalized = true;
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(weights);
    const Emitted exact = Emit(program, Pixel(), MakeTestLayout());
    REQUIRE(exact.ok);
    CHECK_LACKS(exact.text, "rexMakeTexelGradients");
  }
}

REX_TEST_CASE("A slot that is not exact refuses what a host sampler takes from the instruction",
              "[gpu][shader][hlsl]") {
  TexFetchFields base_map;
  base_map.destination = 1;
  base_map.mip_filter = 2;
  const Emitted accepted = EmitFetchConstantSlot(base_map);
  REQUIRE(accepted.ok);
  CHECK_HAS(accepted.text, "uint4(3u, 3u, 2u, 7u)");

  std::array<TexFetchFields, 4> refused_fetches;
  refused_fetches[0].mag_filter = 0;
  refused_fetches[1].min_filter = 1;
  refused_fetches[2].mip_filter = 1;
  refused_fetches[3].aniso_filter = 1;
  for (const TexFetchFields& fetch : refused_fetches) {
    const Emitted refused = EmitFetchConstantSlot(fetch);
    CHECK_FALSE(refused.ok);
    CHECK_HAS(refused.error, "with a filter or an anisotropy that the instruction sets");
    CHECK_HAS(refused.error, "[[exact_texture]]");
  }

  TexFetchFields level;
  level.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  const Emitted vertex = EmitFetchConstantSlot(level, false);
  CHECK_FALSE(vertex.ok);
  CHECK_HAS(vertex.error, "in a vertex shader or with register gradients");
}

REX_TEST_CASE("A fetch of a fast slot is one host sample", "[gpu][shader][hlsl]") {
  struct Case {
    u32 dimension;
    std::string_view function;
    std::string_view table;
    std::string_view arguments;
    std::string_view quad_coordinate;
  };
  constexpr Case kCases[] = {
      {0, "1D", "Texture2D", "r0.x", "float3(r0.x, 0.0, 0.0)"},
      {1, "2D", "Texture2D", "r0.xy", "float3(r0.xy, 0.0)"},
      {2, "3D", "Texture3D", "REX_TEXTURE_FETCH(0), r0.xyz", "float3(r0.xyz)"},
      {3, "Cube", "TextureCube", "r0.xyz", ""}};
  for (const Case& c : kCases) {
    CAPTURE(c.dimension);
    const auto call = [&c](std::string_view ending, std::string_view argument) {
      return std::format(
          "r1.xyzw = tfetch{}{}(s0_{}DescriptorIndex, s0_SamplerDescriptorIndex, "
          "{}{});",
          c.function, ending, c.table, c.arguments, argument);
    };
    TexFetchFields fetch;
    fetch.dimension = c.dimension;
    fetch.destination = 1;
    const Emitted computed = EmitFastFetch(fetch);
    REQUIRE(computed.ok);
    CHECK_HAS(computed.text, "#include \"rexglue_shader_texture.hlsli\"");
    CHECK_STATEMENT(computed.text, call("", ""));
    CHECK_LACKS(computed.text, "fetchGradients");

    fetch.lod_bias = 8;
    const Emitted biased = EmitFastFetch(fetch);
    REQUIRE(biased.ok);
    CHECK_STATEMENT(biased.text, call("Bias", ", 0.5"));
    fetch.register_lod = true;
    const Emitted register_level = EmitFastFetch(fetch);
    REQUIRE(register_level.ok);
    CHECK_STATEMENT(register_level.text, call("Bias", ", 0.5 + asfloat(tfetchLOD)"));
    // A vertex shader without register gradients has no computed and no register LOD.
    const Emitted vertex = EmitFastFetch(fetch, false);
    REQUIRE(vertex.ok);
    CHECK_STATEMENT(vertex.text, call("Level", ", 0.5"));
    fetch.computed_lod = false;
    const Emitted level = EmitFastFetch(fetch);
    REQUIRE(level.ok);
    CHECK_STATEMENT(level.text, call("Level", ", 0.5 + asfloat(tfetchLOD)"));

    fetch.computed_lod = true;
    fetch.register_lod = false;
    fetch.predicated = true;
    fetch.predicate_condition = true;
    const Emitted predicated = EmitFastFetch(fetch);
    REQUIRE(predicated.ok);
    if (c.dimension == 3) {
      CHECK(HasInOrder(predicated.text,
                       {"float4 fetchSample = tfetchCubeBias(s0_TextureCubeDescriptorIndex, "
                        "s0_SamplerDescriptorIndex, r0.xyz, 0.5);",
                        "if (p0)", "r1.xyzw = fetchSample;"}));
      CHECK_LACKS(predicated.text, "fetchGradients");
      CHECK_LACKS(predicated.text, "Grad(");
    } else {
      CHECK(HasInOrder(
          predicated.text,
          {std::format("rexGradients fetchGradients = rexGetHostGradients({});", c.quad_coordinate),
           "if (p0)", call("Grad", ", rexScaleHostGradients(fetchGradients, 0.5)")}));
    }

    fetch.predicated = false;
    fetch.lod_bias = 0;
    fetch.register_gradients = true;
    const std::string_view registers =
        c.dimension == 3 ? ", rexGetHostCubeRegisterGradients(REX_TEXTURE_FETCH(0), r0.xyz, false, "
                           "tfetchGradientH, tfetchGradientV)"
                         : ", rexMakeGradients(tfetchGradientH, tfetchGradientV)";
    for (const bool is_pixel : {false, true}) {
      const Emitted gradients = EmitFastFetch(fetch, is_pixel);
      REQUIRE(gradients.ok);
      CHECK_STATEMENT(gradients.text, call("Grad", registers));
    }

    fetch.register_gradients = false;
    fetch.mip_filter = 2;
    const Emitted base_map = EmitFastFetch(fetch);
    REQUIRE(base_map.ok);
    CHECK_STATEMENT(base_map.text, call("Level", ", 0.0"));
  }
}

REX_TEST_CASE("A predicated cube fetch of a fast slot samples before the predicate test",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 destination;
    bool register_lod;
    bool unnormalized;
    int offset_x;
    std::string_view function;
    std::string_view arguments;
  };
  constexpr Case kCases[] = {
      {1, false, false, 0, "tfetchCube", "r0.xyz"},
      {1, true, false, 0, "tfetchCubeBias", "r0.xyz, asfloat(tfetchLOD)"},
      {1, false, false, 1, "tfetchCube",
       "rexGetHostCoordinateCube(REX_TEXTURE_FETCH(0), r0.xyz, false, uint3(1u, 0u, 0u))"},
      {1, false, true, 0, "tfetchCube",
       "rexGetHostCoordinateCube(REX_TEXTURE_FETCH(0), r0.xyz, true, uint3(0u, 0u, 0u))"},
      {0, false, false, 0, "tfetchCube", "r0.xyz"}};
  for (const Case& c : kCases) {
    CAPTURE(c.destination, c.register_lod, c.unnormalized, c.offset_x);
    TexFetchFields fetch;
    fetch.dimension = 3;
    fetch.destination = c.destination;
    fetch.register_lod = c.register_lod;
    fetch.unnormalized = c.unnormalized;
    fetch.offset_x = c.offset_x;
    fetch.predicated = true;
    fetch.predicate_condition = true;
    const Emitted emitted = EmitFastFetch(fetch);
    REQUIRE(emitted.ok);
    CHECK(HasInOrder(emitted.text,
                     {std::format("float4 fetchSample = {}(s0_TextureCubeDescriptorIndex, "
                                  "s0_SamplerDescriptorIndex, {});",
                                  c.function, c.arguments),
                      "if (p0)", std::format("r{}.xyzw = fetchSample;", c.destination)}));
    CHECK_LACKS(emitted.text, "fetchGradients");
    CHECK_LACKS(emitted.text, "Grad(");
  }

  TexFetchFields constants;
  constants.dimension = 3;
  constants.destination = 1;
  constants.destination_swizzle = FetchSwizzle(4, 5, 4, 5);
  constants.predicated = true;
  constants.predicate_condition = true;
  const Emitted emitted = EmitFastFetch(constants);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "if (p0)");
  CHECK_LACKS(emitted.text, "tfetchCube");
  CHECK_LACKS(emitted.text, "fetchSample");
}

REX_TEST_CASE("A fast slot reads a 2D texture with the filter of the instruction",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 1;
  fetch.destination = 1;
  struct Filter {
    rex::u32 value;
    std::string_view name;
  };
  for (const Filter filter : {Filter{0, "Point"}, Filter{1, "Linear"}}) {
    CAPTURE(filter.name);
    fetch.mag_filter = filter.value;
    fetch.min_filter = filter.value;
    const auto call = [&filter](std::string_view ending, std::string_view argument) {
      return std::format(
          "r1.xyzw = tfetch2D{}{}(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
          "r0.xy{});",
          filter.name, ending, argument);
    };
    const Emitted computed = EmitFastFetch(fetch);
    REQUIRE(computed.ok);
    CHECK_STATEMENT(computed.text, call("", ""));

    TexFetchFields biased_fetch = fetch;
    biased_fetch.lod_bias = 8;
    const Emitted biased = EmitFastFetch(biased_fetch);
    REQUIRE(biased.ok);
    CHECK_STATEMENT(biased.text, call("Bias", ", 0.5"));

    TexFetchFields base_map = fetch;
    base_map.mip_filter = 2;
    const Emitted level = EmitFastFetch(base_map);
    REQUIRE(level.ok);
    CHECK_STATEMENT(level.text, call("Level", ", 0.0"));

    const Emitted fetch_constant = EmitFetchConstantSlot(fetch);
    REQUIRE(fetch_constant.ok);
    CHECK_HAS(fetch_constant.text, std::format("uint4({0}u, {0}u, 3u, 7u)", filter.value));
  }

  std::array<TexFetchFields, 5> refused_fetches;
  refused_fetches.fill(fetch);
  refused_fetches[0].min_filter = 0;
  refused_fetches[1].mag_filter = 3;
  refused_fetches[2].mip_filter = 1;
  refused_fetches[3].aniso_filter = 1;
  refused_fetches[4].dimension = 3;
  for (const TexFetchFields& refused_fetch : refused_fetches) {
    const Emitted refused = EmitFastFetch(refused_fetch);
    CHECK_FALSE(refused.ok);
    CHECK_HAS(refused.error, "with a filter or an anisotropy that the instruction sets");
  }
}

REX_TEST_CASE("A fetch of a fast slot normalizes a coordinate with an offset or in texels",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 dimension;
    std::string_view function;
    std::string_view coordinate;
    std::string_view offset;
  };
  constexpr Case kCases[] = {{0, "1D", "r0.x", "1u"},
                             {1, "2D", "r0.xy", "uint2(1u, 0u)"},
                             {2, "3D", "r0.xyz", "uint3(1u, 0u, 0u)"},
                             {3, "Cube", "r0.xyz", "uint3(1u, 0u, 0u)"}};
  for (const Case& c : kCases) {
    CAPTURE(c.dimension);
    TexFetchFields fetch;
    fetch.dimension = c.dimension;
    fetch.destination = 1;
    fetch.offset_x = 1;
    const Emitted offset = EmitFastFetch(fetch);
    REQUIRE(offset.ok);
    CHECK_HAS(offset.text,
              std::format("rexGetHostCoordinate{}(REX_TEXTURE_FETCH(0), {}, false, {}))",
                          c.function, c.coordinate, c.offset));

    fetch.offset_x = 0;
    fetch.unnormalized = true;
    fetch.register_gradients = true;
    const Emitted texels = EmitFastFetch(fetch);
    REQUIRE(texels.ok);
    CHECK_HAS(texels.text, std::format("rexGetHostCoordinate{}(REX_TEXTURE_FETCH(0), {}, true, ",
                                       c.function, c.coordinate));
    CHECK_HAS(
        texels.text,
        c.dimension == 3
            ? std::string("rexGetHostCubeRegisterGradients(REX_TEXTURE_FETCH(0), r0.xyz, true, ")
            : std::format("rexGetHostTexelGradients{}(REX_TEXTURE_FETCH(0), tfetchGradientH, "
                          "tfetchGradientV)",
                          c.function));
  }
}

REX_TEST_CASE("A fetch of a fast slot needs no fetch constants", "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == rex::xenos::kTextureFetchConstantsName;
  });
  TexFetchFields fetch;
  fetch.destination = 1;
  for (const u32 dimension : {0u, 1u, 3u}) {
    CAPTURE(dimension);
    fetch.dimension = dimension;
    const Emitted emitted = EmitWithLayout(fetch, true, layout);
    REQUIRE(emitted.ok);
    CHECK_LACKS(emitted.text, "REX_TEXTURE_FETCH");
  }
  fetch.dimension = 2;
  const Emitted volume = EmitWithLayout(fetch, true, layout);
  CHECK_FALSE(volume.ok);
  CHECK_HAS(volume.error, "the layout has no shared constant g_TextureFetchConstants");
}

REX_TEST_CASE("A slot that the shader reads with getWeights is a fetch constant slot",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  TexFetchFields other = fetch;
  other.constant = 2;
  other.destination = 2;
  TexFetchFields weights = fetch;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 3;
  const Program program = MakeFetchProgram({fetch, other, weights});
  const Emitted emitted = Emit(program, Pixel(), MakeReferenceLayout());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = tfetch2DFetchConstant(s3_Texture2DDescriptorIndex, ");
  CHECK_HAS(emitted.text, "r2.xyzw = tfetch2D(s2_Texture2DDescriptorIndex, ");
}

REX_TEST_CASE("The slots of the fetch constant texture rules apply the fetch constant",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  TexFetchFields other = fetch;
  other.constant = 2;
  other.destination = 2;
  const Program program = MakeFetchProgram({fetch, other});
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.fetch_constant_texture_rules.push_back({{}, {3}, false});
  layout.fetch_constant_texture_rules.push_back({{}, {4}, true});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = tfetch2DFetchConstant(s3_Texture2DDescriptorIndex, ");
  CHECK_HAS(emitted.text, "r2.xyzw = tfetch2D(s2_Texture2DDescriptorIndex, ");
  CHECK(report.fetch_constant_texture == std::vector<u32>{1, 0});
  CHECK(emitted.fetch_constant_textures == 1u << 3);

  layout.exact_texture_rules.push_back({{}, {3}, false});
  const Emitted exact = EmitRules(program, Pixel(), layout, report);
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "r1.xyzw = tfetch2DExact(s3_Texture2DDescriptorIndex, ");
  CHECK(exact.fetch_constant_textures == 0);
}

namespace {

constexpr std::string_view kValueFunction =
    "float4 rexGetTextureValue(float4 value, float4 scale, float4 offset, float4 limit)\n"
    "{\n"
    "\tfloat4 scaled = value * scale + offset;\n"
    "\treturn select(limit >= scaled, limit, scaled);\n"
    "}\n\n";

/** A layout with a value texture rule and the rows of its slots. */
ShaderBindingLayout MakeValueLayout(ShaderBindingLayout layout, rex::xenos::ValueTextureRule rule) {
  layout.value_texture_rules.push_back(std::move(rule));
  rex::xenos::AddTextureValueConstant(layout);
  return layout;
}

/** The rows that the fetch of a value slot passes after its call. */
std::string GetValueRows(u32 slot) {
  return std::format(
      ", REX_TEXTURE_VALUE({0}u, 0u), REX_TEXTURE_VALUE({0}u, 1u), REX_TEXTURE_VALUE({0}u, 2u))",
      slot);
}

/** The text without every copy of a part. */
std::string Remove(std::string text, std::string_view part) {
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at)) {
    text.erase(at, part.size());
  }
  return text;
}

/** The text of a shader with the fetches of a value slot as they are without the rule. */
std::string RemoveValueRows(const std::string& text, u32 slot) {
  return Remove(Remove(Remove(text, kValueFunction), "rexGetTextureValue("), GetValueRows(slot));
}

}  // namespace

REX_TEST_CASE("The slots of the value texture rules scale the fetch by the rows of the slot",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  TexFetchFields other = fetch;
  other.constant = 2;
  other.destination = 2;
  const Program program = MakeFetchProgram({fetch, other});
  ShaderBindingLayout layout = MakeValueLayout(MakeReferenceLayout(), {{}, {3}, false});
  layout.value_texture_rules.push_back({{}, {4}, true});
  REQUIRE(rex::xenos::GetTextureValueSlotCount(layout) == 4);
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, Pixel(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = rexGetTextureValue(tfetch2D(s3_Texture2DDescriptorIndex, "
            "s3_SamplerDescriptorIndex, r0.xy), REX_TEXTURE_VALUE(3u, 0u), "
            "REX_TEXTURE_VALUE(3u, 1u), REX_TEXTURE_VALUE(3u, 2u));");
  CHECK_HAS(emitted.text, "r2.xyzw = tfetch2D(s2_Texture2DDescriptorIndex, ");
  CHECK(CountText(emitted.text, kValueFunction) == 1);
  CHECK(CountText(emitted.text, "rexGetTextureValue(") == 2);
  CHECK(HasInOrder(emitted.text, {"\tREX_SHARED_CONSTANT_MEMBERS\n};\n", "#endif\n\n",
                                  kValueFunction, "void main("}));
  CHECK(report.value_texture == std::vector<u32>{1, 0});
  CHECK(emitted.fetch_constant_textures == 0);

  // Two fetches of the slot count twice and share the function.
  other.constant = 3;
  const Emitted twice = EmitRules(MakeFetchProgram({fetch, other}), Pixel(), layout, report);
  REQUIRE(twice.ok);
  CHECK(CountText(twice.text, kValueFunction) == 1);
  CHECK(CountText(twice.text, "rexGetTextureValue(") == 3);
  CHECK(report.value_texture == std::vector<u32>{2, 0});
}

REX_TEST_CASE("Every fast fetch form of a value slot holds the call of an unmarked slot",
              "[gpu][shader][hlsl]") {
  const ShaderBindingLayout base = MakeReferenceLayout();
  const ShaderBindingLayout marked = MakeValueLayout(base, {});
  std::vector<TexFetchFields> fetches;
  for (const u32 dimension : {0u, 1u, 2u, 3u}) {
    TexFetchFields fetch;
    fetch.dimension = dimension;
    fetch.destination = 1;
    fetches.push_back(fetch);
    TexFetchFields form = fetch;
    form.lod_bias = 8;
    fetches.push_back(form);
    form.register_lod = true;
    fetches.push_back(form);
    form.computed_lod = false;
    fetches.push_back(form);
    form = fetch;
    form.lod_bias = 8;
    form.predicated = true;
    form.predicate_condition = true;
    fetches.push_back(form);
    form.lod_bias = 0;
    fetches.push_back(form);
    form = fetch;
    form.register_gradients = true;
    fetches.push_back(form);
    form.lod_bias = 8;
    fetches.push_back(form);
    form = fetch;
    form.mip_filter = 2;
    fetches.push_back(form);
    form = fetch;
    form.offset_x = 1;
    fetches.push_back(form);
    form = fetch;
    form.unnormalized = true;
    fetches.push_back(form);
    form.register_gradients = true;
    fetches.push_back(form);
  }
  for (const u32 filter : {0u, 1u}) {
    TexFetchFields fetch;
    fetch.destination = 1;
    fetch.mag_filter = filter;
    fetch.min_filter = filter;
    fetches.push_back(fetch);
    fetch.lod_bias = 8;
    fetches.push_back(fetch);
    fetch.mip_filter = 2;
    fetches.push_back(fetch);
  }
  size_t statements = 0, samples = 0;
  for (size_t i = 0; i < fetches.size(); ++i) {
    for (const bool is_pixel : {false, true}) {
      CAPTURE(i, is_pixel);
      HLSLShaderTranslator::RuleReport report;
      Program program;
      program.Add(Exec(0, 1, Sequence({true}), true));
      program.AddBody(fetches[i]);
      const Fixture fixture = is_pixel ? Pixel() : Fixture{};
      const Emitted plain = Emit(program, fixture, base);
      const Emitted value = EmitRules(program, fixture, marked, report);
      REQUIRE(plain.ok);
      REQUIRE(value.ok);
      CHECK(report.value_texture == std::vector<u32>{1});
      CHECK(CountText(value.text, kValueFunction) == 1);
      CHECK(CountText(value.text, "rexGetTextureValue(") == 2);
      CHECK(CountText(value.text, GetValueRows(0)) == 1);
      CHECK(RemoveValueRows(value.text, 0) == plain.text);
      const bool is_sample =
          CountText(value.text, "float4 fetchSample = rexGetTextureValue(tfetch") == 1;
      samples += is_sample;
      statements += !is_sample && CountText(value.text, "r1.xyzw = rexGetTextureValue(tfetch") == 1;
    }
  }
  CHECK(samples == 2);
  CHECK(statements + samples == 2 * fetches.size());
}

REX_TEST_CASE("A fetch constant slot of a value texture rule scales the fetch constant call",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  ShaderBindingLayout base = MakeReferenceLayout();
  base.fetch_constant_texture_rules.push_back({{}, {3}, false});
  const ShaderBindingLayout marked = MakeValueLayout(base, {{}, {3}, false});
  HLSLShaderTranslator::RuleReport report;
  const Program program = MakeFetchProgram({fetch});
  const Emitted plain = Emit(program, Pixel(), base);
  const Emitted value = EmitRules(program, Pixel(), marked, report);
  REQUIRE(plain.ok);
  REQUIRE(value.ok);
  CHECK_HAS(value.text,
            "r1.xyzw = rexGetTextureValue(tfetch2DFetchConstant("
            "s3_Texture2DDescriptorIndex, s3_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(3), ");
  CHECK_HAS(value.text, "0u)" + GetValueRows(3) + ";");
  CHECK(RemoveValueRows(value.text, 3) == plain.text);
  CHECK(report.value_texture == std::vector<u32>{1});
  CHECK(report.fetch_constant_texture == std::vector<u32>{1});
  CHECK(value.fetch_constant_textures == 1u << 3);

  // getWeights makes the slot a fetch constant slot, and only its fetch applies the rows.
  TexFetchFields weights = fetch;
  weights.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 3;
  TexFetchFields level = fetch;
  level.opcode = GetOpcode(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  level.destination = 4;
  const Program with_weights = MakeFetchProgram({fetch, weights, level});
  const ShaderBindingLayout every = MakeValueLayout(MakeReferenceLayout(), {});
  const Emitted unmarked = Emit(with_weights, Pixel(), MakeReferenceLayout());
  const Emitted read = EmitRules(with_weights, Pixel(), every, report);
  REQUIRE(unmarked.ok);
  REQUIRE(read.ok);
  CHECK_HAS(read.text, "r1.xyzw = rexGetTextureValue(tfetch2DFetchConstant(");
  CHECK_HAS(read.text, "r3.xyzw = getWeights2D(");
  CHECK(CountText(read.text, "rexGetTextureValue(") == 2);
  CHECK(RemoveValueRows(read.text, 3) == unmarked.text);
  CHECK(report.value_texture == std::vector<u32>{1});
}

REX_TEST_CASE("A value texture rule does not change an exact slot", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  const Program program = MakeFetchProgram({fetch});
  for (const bool is_rule : {false, true}) {
    CAPTURE(is_rule);
    ShaderBindingLayout base = MakeReferenceLayout();
    if (is_rule) {
      base.exact_texture_rules.push_back({{}, {3}, false});
    } else {
      base.accuracy.textures = rex::xenos::Accuracy::kExact;
    }
    const ShaderBindingLayout marked = MakeValueLayout(base, {});
    HLSLShaderTranslator::RuleReport report;
    const Emitted plain = Emit(program, Pixel(), base);
    const Emitted value = EmitRules(program, Pixel(), marked, report);
    REQUIRE(plain.ok);
    REQUIRE(value.ok);
    CHECK_HAS(value.text, "r1.xyzw = tfetch2DExact(s3_Texture2DDescriptorIndex, ");
    CHECK(value.text == plain.text);
    CHECK_LACKS(value.text, "rexGetTextureValue");
    CHECK(report.value_texture == std::vector<u32>{0});
  }
}

REX_TEST_CASE("A shader outside the value texture rules has the text of a layout without them",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  const Program program = MakeFetchProgram({fetch});
  for (const bool is_xd3d : {false, true}) {
    for (const bool is_pixel : {false, true}) {
      CAPTURE(is_xd3d, is_pixel);
      const ShaderBindingLayout base =
          is_xd3d ? rex::xenos::MakeXD3DLayout() : MakeReferenceLayout();
      const Fixture fixture = is_pixel ? Pixel() : Fixture{};
      const Emitted plain = Emit(program, fixture, base);
      REQUIRE(plain.ok);
      CHECK_LACKS(plain.text, "rexGetTextureValue");
      CHECK_LACKS(plain.text, "REX_TEXTURE_VALUE");
      // A rule for another shader and a rule for another slot.
      for (const rex::xenos::ValueTextureRule& rule :
           {rex::xenos::ValueTextureRule{{0x0123456789ABCDEFull}, {}, true},
            rex::xenos::ValueTextureRule{{}, {2}, true}}) {
        HLSLShaderTranslator::RuleReport report;
        const Emitted other = EmitRules(program, fixture, MakeValueLayout(base, rule), report);
        REQUIRE(other.ok);
        CHECK(other.text == plain.text);
        CHECK(report.value_texture == std::vector<u32>{0});
      }
      HLSLShaderTranslator::RuleReport report;
      const Emitted value = EmitRules(program, fixture, MakeValueLayout(base, {}), report);
      REQUIRE(value.ok);
      CHECK(value.text != plain.text);
      CHECK(RemoveValueRows(value.text, 3) == plain.text);
      CHECK(report.value_texture == std::vector<u32>{1});
    }
  }
}

REX_TEST_CASE("A fetch from a value slot past the rows of the shared constant is refused",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 3;
  fetch.destination = 1;
  const Program program = MakeFetchProgram({fetch});
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.value_texture_rules.push_back({});
  const Emitted missing = Emit(program, Pixel(), layout);
  CHECK_FALSE(missing.ok);
  CHECK_HAS(missing.error,
            "texture fetch from fetch constant 3, the shared constant g_TextureValues holds 0 "
            "slots");

  layout.shared_constants.push_back({std::string(rex::xenos::kTextureValuesName),
                                     rex::xenos::SharedConstantType::kFloat4, 1168, 9});
  const Emitted small = Emit(program, Pixel(), layout);
  CHECK_FALSE(small.ok);
  CHECK_HAS(small.error,
            "texture fetch from fetch constant 3, the shared constant g_TextureValues holds 3 "
            "slots");

  layout.shared_constants.back().count = 12;
  CHECK(Emit(program, Pixel(), layout).ok);
  // A slot that the rules leave out needs no rows.
  layout.shared_constants.back().count = 9;
  layout.value_texture_rules = {{{}, {0, 2}, true}};
  CHECK(Emit(program, Pixel(), layout).ok);
}
