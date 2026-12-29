/**
 * @file        tests/unit/gpu/hlsl_translator_test.cpp
 * @brief       Layout, header names, constants, literals and trimming of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

#include <set>

#include "reference_shader.h"

using namespace hlsl_translator_test;

REX_TEST_CASE("The shader file names its type, its hash and the arithmetic mode",
              "[gpu][shader][hlsl]") {
  const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "// vertex shader hash=0x");
  CHECK_HAS(vertex.text, "arithmetic=exact");
  // A shader without a texture instruction takes no texture function.
  CHECK_HAS(vertex.text, "#include \"rexglue_shader_arithmetic.hlsli\"");
  const Emitted pixel = EmitExact(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "// pixel shader hash=0x");
  CHECK_HAS(pixel.text, "arithmetic=exact");
  ShaderBindingLayout layout = MakeTestLayout();
  layout.accuracy.vertex_math = rex::xenos::Accuracy::kFast;
  const Emitted fast = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(fast.ok);
  CHECK_HAS(fast.text, "arithmetic=fast");
}

REX_TEST_CASE("The layout names the header the file includes", "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.header = "title_shader.hlsli";
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "#include \"title_shader.hlsli\"");
}

REX_TEST_CASE("A file defines the macros that its header lacks", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(emitted.ok);
  for (const char* macro : {"REX_OUT", "REX_BRANCH", "REX_LOOP", "REX_NOINLINE", "REX_TABLE"}) {
    CAPTURE(macro);
    CHECK_HAS(emitted.text, std::format("#ifndef {}\n#define {}", macro, macro));
  }
  CHECK(emitted.text.find("#ifndef REX_OUT") > emitted.text.find("#include \""));
}

REX_TEST_CASE("The reference header defines every name the translator documents",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  const ShaderBindingLayout layout = MakeTestLayout();
  for (const char* name : {"REX_FLT_MAX",
                           "g_PushConstants",
                           "g_Booleans",
                           "g_BooleansArray",
                           "rexAlphaTest",
                           "g_AlphaTestFunction",
                           "g_AlphaTestReference",
                           "shared_constants.hlsli",
                           "BOOL_BIT",
                           "g_ExactTexture2DDescriptorHeap",
                           "g_ExactTexture3DDescriptorHeap",
                           "g_ExactTextureCubeDescriptorHeap",
                           "g_ExactTexture2DArrayDescriptorHeap",
                           "g_Texture2DDescriptorHeap",
                           "g_Texture3DDescriptorHeap",
                           "g_TextureCubeDescriptorHeap",
                           "g_Texture2DArrayDescriptorHeap",
                           "g_SamplerDescriptorHeap",
                           "float4 tfetch1D(",
                           "float4 tfetch2D(",
                           "float4 tfetch3D(",
                           "float4 tfetchCube(",
                           "float4 tfetch2DBias(",
                           "float4 tfetch2DLevel(",
                           "float4 tfetch2DGrad(",
                           "float4 tfetch2DPoint(",
                           "float4 tfetch2DPointBias(",
                           "float4 tfetch2DPointLevel(",
                           "float4 tfetch2DPointGrad(",
                           "float4 tfetch2DLinear(",
                           "float4 tfetch2DLinearBias(",
                           "float4 tfetch2DLinearLevel(",
                           "float4 tfetch2DLinearGrad(",
                           "float4 tfetch1DFetchConstant(",
                           "float4 tfetch2DFetchConstant(",
                           "float4 tfetch3DFetchConstant(",
                           "float4 tfetchCubeFetchConstant(",
                           "float4 getCompTexLOD1D(",
                           "float4 getCompTexLOD2D(",
                           "float4 getCompTexLOD3D(",
                           "float4 getCompTexLODCube(",
                           "rexGradients rexGetHostGradients(",
                           "rexGradients rexGetHostCubeGradients(",
                           "rexGradients rexGetHostCubeRegisterGradients(",
                           "float rexGetHostWeightsCoordinate1D(",
                           "float2 rexGetHostWeightsCoordinate2D(",
                           "float3 rexGetHostWeightsCoordinate3D(",
                           "float3 rexGetHostWeightsCoordinateCube(",
                           "float4 tfetch1DExact(",
                           "float4 tfetch2DExact(",
                           "float4 getWeights1D(",
                           "float4 getWeights2D(",
                           "float4 getCompTexLOD1DExact(",
                           "float4 getCompTexLOD2DExact(",
                           "float4 getGradients(",
                           "cube(",
                           "rexMul",
                           "rexMulNormal",
                           "rexMax",
                           "rexMin",
                           "uint rexFlushBits(",
                           "uint4 rexFlushBits(",
                           "float rexFlush(",
                           "float4 rexFlush(",
                           "uint rexFrcBits(",
                           "uint4 rexFrcBits(",
                           "float rexSaturate(",
                           "float4 rexSaturate(",
                           "float rexRcp(",
                           "float rexRcpc(",
                           "float rexRcpf(",
                           "float rexRsq(",
                           "float rexRsqc(",
                           "float rexRsqf(",
                           "float rexLog(",
                           "float rexLogc(",
                           "float rexExp(",
                           "uint rexRcpBits(",
                           "uint rexRsqBits(",
                           "uint rexSqrtBits(",
                           "uint rexLogBits(",
                           "uint rexExpBits(",
                           "uint4 rexAddBits(",
                           "uint4 rexMulBits(",
                           "uint4 rexMadBits(",
                           "uint rexDot2Bits(",
                           "uint rexDot3Bits(",
                           "uint rexDot4Bits(",
                           "rexAddress",
                           "struct rexTextureFetch",
                           "#define REX_TEXTURE_FETCH(slot)",
                           "uint rexGetTextureSign(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureClampMode(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureFormat(rexTextureFetch fetch)",
                           "uint3 rexGetTextureSize(rexTextureFetch fetch)",
                           "uint rexGetTextureNumberMode(rexTextureFetch fetch)",
                           "uint rexGetTextureSwizzle(rexTextureFetch fetch, uint index)",
                           "int rexGetTextureExponentBias(rexTextureFetch fetch)",
                           "uint rexGetTextureFilter(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureVolumeFilter(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureMipLimit(rexTextureFetch fetch, uint index)",
                           "int rexGetTextureLODBias(rexTextureFetch fetch)",
                           "int rexGetTextureGradientBias(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureBorder(rexTextureFetch fetch, uint index)",
                           "uint rexGetTextureDimension(rexTextureFetch fetch)"}) {
    INFO(name);
    CHECK_HAS(header, name);
  }
  CHECK_HAS(header, layout.vertex_constants.push_member);
  CHECK_HAS(header, layout.pixel_constants.push_member);
  CHECK_HAS(header, layout.shared_push_member);
  CHECK_HAS(header, layout.bool_macro);
}

REX_TEST_CASE("The reference header text of the alpha test compares the float bits in integers",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK_HAS(header, "max(alphaBits & 0x7FFFFFFFu, referenceBits & 0x7FFFFFFFu) > 0x7F800000u;");
  CHECK_HAS(header,
            "alphaBits == referenceBits || ((alphaBits | referenceBits) & 0x7FFFFFFFu) == "
            "0u;");
  CHECK_HAS(header, "(int)(alphaBits & referenceBits) < 0 || (int)alphaBits < (int)referenceBits;");
  CHECK_HAS(header, "unordered ? function == 5u : (function & relation) != 0u;");
  CHECK_HAS(header, "if (function == 7u)");
  CHECK_LACKS(header, "alpha < reference");
  CHECK_LACKS(header, "alpha == reference");
  CHECK_LACKS(header, "0.001");
}

REX_TEST_CASE("A float constant takes the name and the register of the constant table",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 4;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = asfloat(rexAddBits(asuint(g_Color), asuint(r1)));");
  CHECK_HAS(emitted.text,
            "#define g_Color vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + "
            "64, 0x10)");
  CHECK_HAS(emitted.text, "cbuffer VertexShaderConstants : register(b0, space4)");
  CHECK_HAS(emitted.text, "float4 g_Color : packoffset(c4);");
}

REX_TEST_CASE("The pixel stage reads its own constant block", "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"g_Tint", ConstantRegisterSet::kFloat, 2, 1}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 2;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "g_PushConstants.PixelShaderConstants + 32, 0x10)");
  CHECK_HAS(emitted.text, "cbuffer PixelShaderConstants : register(b1, space4)");
}

REX_TEST_CASE("An element of a constant array reads by its offset from the first register",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 4}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 12;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = asfloat(rexMulBits(asuint(g_Matrix(2)), asuint(r1)));");
  CHECK_STATEMENT(emitted.text,
                  "#define g_Matrix(INDEX) vk::RawBufferLoad<float4>(g_PushConstants."
                  "VertexShaderConstants + (10 + (INDEX)) * 16, 0x10)");
  CHECK_STATEMENT(emitted.text, "float4 g_Matrix[4] : packoffset(c10);");
  CHECK_STATEMENT(emitted.text, "#define g_Matrix(INDEX) g_Matrix[INDEX]");
  CHECK_LACKS(emitted.text, "g_ConstantFile");
  CHECK_LACKS(emitted.text, "rexReadConstantFile");
}

REX_TEST_CASE("A relative constant read indexes the whole constant file of the stage",
              "[gpu][shader][hlsl]") {
  for (const bool pixel : {false, true}) {
    INFO(pixel);
    Fixture fixture = pixel ? Pixel() : Fixture{};
    fixture.constants = {{"g_Pair", ConstantRegisterSet::kFloat, 20, 2}};
    ALU alu = VectorOp(ALUVectorOpcode::kMul);
    alu.src1_register = 20;
    alu.src1_temp = false;
    alu.const_0_relative = true;
    alu.const_address_register_relative = true;
    const Emitted emitted = Emit(One(alu), fixture);
    REQUIRE(emitted.ok);
    const std::string_view member = pixel ? "PixelShaderConstants" : "VertexShaderConstants";
    CHECK_STATEMENT(emitted.text,
                    pixel ? "v = rexMul(rexReadConstantFile(a0 + 20), r1);"
                          : "v = asfloat(rexMulBits(asuint(rexReadConstantFile(a0 + 20)), "
                            "asuint(r1)));");
    CHECK_LACKS(emitted.text, "g_Pair");
    const std::string_view entry_256 =
        pixel ? "\tif (entry == 256u)\n"
                "\t{\n"
                "#ifdef __spirv__\n"
                "\t\treturn vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants, "
                "0x10);\n"
                "#else\n"
                "\t\treturn g_VertexConstant0;\n"
                "#endif\n"
                "\t}\n"
              : "\tentry = entry == 256u ? 0u : entry;\n";
    const std::string_view vertex_block = pixel ? "cbuffer VertexShaderConstants : register(b0, "
                                                  "space4)\n"
                                                  "{\n"
                                                  "\tfloat4 g_VertexConstant0 : packoffset(c0);\n"
                                                  "};\n"
                                                : "";
    CHECK_HAS(emitted.text,
              std::format("#ifdef __spirv__\n"
                          "#else\n"
                          "cbuffer {0} : register({1}, space4)\n"
                          "{{\n"
                          "\tfloat4 g_ConstantFile[256] : packoffset(c0);\n"
                          "}};\n"
                          "{3}"
                          "#endif\n"
                          "\n"
                          "float4 rexReadConstantFile(int index)\n"
                          "{{\n"
                          "\tuint entry = min((uint)index, 256u);\n"
                          "{2}"
                          "#ifdef __spirv__\n"
                          "\treturn vk::RawBufferLoad<float4>(g_PushConstants.{0} + entry * 16, "
                          "0x10);\n"
                          "#else\n"
                          "\treturn g_ConstantFile[entry];\n"
                          "#endif\n"
                          "}}\n",
                          member, pixel ? "b1" : "b0", entry_256, vertex_block));
  }
}

REX_TEST_CASE(
    "A pixel shader with a relative constant read is refused when the vertex and pixel blocks "
    "have the same register or the same name",
    "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 20;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  ShaderBindingLayout layout = MakeTestLayout();
  layout.pixel_constants.cbuffer_register = " B0,space4 ";
  const Emitted refused = Emit(One(alu), Pixel(), layout);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error ==
        "a relative constant read in a pixel shader needs the vertex block VertexShaderConstants "
        "and the pixel block PixelShaderConstants at different registers");
  CHECK(Emit(One(alu), Fixture{}, layout).ok);
  alu.const_0_relative = false;
  alu.const_address_register_relative = false;
  CHECK(Emit(One(alu), Pixel(), layout).ok);
  layout.vertex_constants.cbuffer_register = "b0";
  layout.pixel_constants.cbuffer_register = "b0, space0";
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  const Emitted same_register = Emit(One(alu), Pixel(), layout);
  CHECK_FALSE(same_register.ok);
  CHECK(same_register.error ==
        "a relative constant read in a pixel shader needs the vertex block VertexShaderConstants "
        "and the pixel block PixelShaderConstants at different registers");
  layout = MakeTestLayout();
  layout.pixel_constants.block_name = layout.vertex_constants.block_name;
  const Emitted same_name = Emit(One(alu), Pixel(), layout);
  CHECK_FALSE(same_name.ok);
  CHECK(same_name.error ==
        "a relative constant read in a pixel shader needs the vertex block VertexShaderConstants "
        "and the pixel block VertexShaderConstants to have different names");
  CHECK(Emit(One(alu), Fixture{}, layout).ok);
}

REX_TEST_CASE("The named constants of a shader with a relative read are entries of the file",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1},
                       {"g_Matrix", ConstantRegisterSet::kFloat, 10, 4}};
  ALU relative = VectorOp(ALUVectorOpcode::kAdd, 2);
  relative.src1_register = 10;
  relative.src1_temp = false;
  relative.const_0_relative = true;
  relative.const_address_register_relative = true;
  ALU named = VectorOp(ALUVectorOpcode::kMul, 3);
  named.src1_register = 4;
  named.src1_temp = false;
  named.src2_register = 12;
  named.src2_temp = false;
  ALU raw = VectorOp(ALUVectorOpcode::kAdd, 4);
  raw.src1_register = 30;
  raw.src1_temp = false;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(relative);
  program.AddBody(named);
  program.AddBody(raw);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(asuint(rexReadConstantFile(a0 + 10)), asuint(r1)));");
  CHECK_STATEMENT(emitted.text, "v = asfloat(rexMulBits(asuint(g_Color), asuint(g_Matrix(2))));");
  CHECK_STATEMENT(emitted.text, "v = asfloat(rexAddBits(asuint(c30), asuint(r1)));");
  CHECK_STATEMENT(emitted.text, "float4 g_ConstantFile[256] : packoffset(c0);");
  CHECK_STATEMENT(emitted.text, "#define g_Color g_ConstantFile[4]");
  CHECK_STATEMENT(emitted.text, "#define g_Matrix(INDEX) g_ConstantFile[10 + (INDEX)]");
  CHECK_STATEMENT(emitted.text, "#define c30 g_ConstantFile[30]");
  CHECK_LACKS(emitted.text, "packoffset(c4)");
  CHECK_LACKS(emitted.text, "packoffset(c10)");
  CHECK_LACKS(emitted.text, "packoffset(c30)");
  CHECK_STATEMENT(emitted.text,
                  "#define g_Color vk::RawBufferLoad<float4>(g_PushConstants."
                  "VertexShaderConstants + 64, 0x10)");
}

REX_TEST_CASE("A pixel constant array in the last registers of the file is read",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"g_Far", ConstantRegisterSet::kFloat, 230, 2}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 231;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = rexMul(g_Far(1), r1);");
  CHECK_STATEMENT(emitted.text,
                  "#define g_Far(INDEX) vk::RawBufferLoad<float4>(g_PushConstants."
                  "PixelShaderConstants + (230 + (INDEX)) * 16, 0x10)");
  CHECK_STATEMENT(emitted.text, "float4 g_Far[2] : packoffset(c230);");
  CHECK_STATEMENT(emitted.text, "#define g_Far(INDEX) g_Far[INDEX]");
  CHECK_LACKS(emitted.text, "(float4)0.0");
}

REX_TEST_CASE("Every relative operand indexes with the address register", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 10;
  alu.src1_temp = false;
  alu.src2_register = 13;
  alu.src2_temp = false;
  alu.const_0_relative = true;
  alu.const_1_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(asuint(rexReadConstantFile(a0 + 10)), "
                  "asuint(rexReadConstantFile(a0 + 13))));");
}

REX_TEST_CASE("A loop relative constant indexes with the loop counter", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 11;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  // Outside any loop the loop address is zero.
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexMulBits(asuint(rexReadConstantFile(0 + 11)), asuint(r1)));");
  CHECK_LACKS(emitted.text, "loopAddress");
}

REX_TEST_CASE("A literal from the container is a local constant", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.floats = {{20, {0x3F800000, 0x40000000, 0x40400000, 0x40800000}}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src1_register = 20;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "float4 c20 = asfloat(uint4(0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u));");
  CHECK_HAS(emitted.text, "v = asfloat(rexMulBits(asuint(c20), asuint(r1)));");
}

REX_TEST_CASE("A pixel literal uses the register the microcode reads", "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.floats = {{256 + 7, {0x3F800000, 0, 0, 0}}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 7;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float4 c7 = asfloat(");
  CHECK_HAS(emitted.text, "v = c7 + r1;");
}

REX_TEST_CASE("A register with no table entry and no literal reads the stage block by index",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 30;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = asfloat(rexAddBits(asuint(c30), asuint(r1)));");
  CHECK_HAS(emitted.text, "float4 c30 : packoffset(c30);");
  CHECK_HAS(emitted.text,
            "#define c30 vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 480");
}

REX_TEST_CASE("A relative read needs no entry in the constant table", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.floats = {{30, {0x3F800000, 0x40000000, 0x40400000, 0x40800000}}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 30;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  for (const Fixture& test : {Fixture{}, fixture}) {
    const Emitted emitted = Emit(One(alu), test);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text,
                    "v = asfloat(rexAddBits(asuint(rexReadConstantFile(a0 + 30)), asuint(r1)));");
    CHECK_LACKS(emitted.text, "#define c30");
    CHECK_LACKS(emitted.text, "packoffset(c30)");
  }
}

REX_TEST_CASE("A relative read at register 0 adds no offset", "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 0;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(asuint(rexReadConstantFile(a0)), asuint(r1)));");
}

REX_TEST_CASE("Dynamic register indexing is refused", "[gpu][shader][hlsl]") {
  ALU destination = VectorOp(ALUVectorOpcode::kAdd);
  destination.vector_dest_relative = true;
  const Emitted written = Emit(One(destination));
  CHECK_FALSE(written.ok);
  CHECK(written.error == "dynamic register indexing");

  ALU source = VectorOp(ALUVectorOpcode::kAdd);
  source.src1_register = 0x40 | 1;
  const Emitted read = Emit(One(source));
  CHECK_FALSE(read.ok);
  CHECK(read.error == "dynamic register indexing");
}

namespace {

/** An instruction that exports the position from a register, which makes the register live. */
ALU ReadToPosition(u32 reg, u32 swizzle = kIdentitySwizzle) {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  alu.export_data = true;
  alu.src1_register = reg;
  alu.src1_swizzle = swizzle;
  alu.src2_register = 1;
  return alu;
}

Program Two(const ALU& first, const ALU& second) {
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(first);
  program.AddBody(second);
  return program;
}

}  // namespace

REX_TEST_CASE("Only the registers the shader uses are declared", "[gpu][shader][hlsl][trim]") {
  ALU write = VectorOp(ALUVectorOpcode::kAdd, 2);
  const Emitted emitted = EmitTrimmed(Two(write, ReadToPosition(2)));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 r0 = 0.0;");
  CHECK_STATEMENT(emitted.text, "float4 r1 = 0.0;");
  CHECK_STATEMENT(emitted.text, "float4 r2 = 0.0;");
  CHECK_LACKS(emitted.text, "float4 r3");
  // The predicate, the address register and the previous scalar are declared when used.
  CHECK_LACKS(emitted.text, "bool p0");
  CHECK_LACKS(emitted.text, "int a0");
  CHECK_LACKS(emitted.text, "float ps");

  // Every register is declared when trimming is off.
  const Emitted full = Emit(Two(write, ReadToPosition(2)));
  REQUIRE(full.ok);
  CHECK_STATEMENT(full.text, "bool p0 = false;");
  CHECK_STATEMENT(full.text, "int a0 = 0;");
  CHECK_STATEMENT(full.text, "float ps = 0.0;");
}

REX_TEST_CASE("An interpolator register nothing uses is not declared",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture = Pixel();
  fixture.interpolators = {{ShaderUsage::kTexCoord, 2, 0}, {ShaderUsage::kColor, 0, 1}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd, 3);
  alu.src1_register = 1;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(alu);
  ALU out = VectorOp(ALUVectorOpcode::kAdd, 0);
  out.export_data = true;
  out.src1_register = 3;
  program.AddBody(out);
  const Emitted emitted = EmitTrimmed(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 r1 = iColor0;");
  CHECK_LACKS(emitted.text, "float4 r0 = iTexCoord2;");
  // The input stays in the signature, which the paired vertex shader fixes.
  CHECK_HAS(emitted.text, "in float4 iTexCoord2 : TEXCOORD2");
}

REX_TEST_CASE("Only the literals the shader uses are declared", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.floats = {{20, {0x3F800000, 0x40000000, 0x40400000, 0x7FC00000}}};
  fixture.ints = {{8992 + 7 * 4, {0x00000004}}};
  // The NaN is read whole, so the literal is declared.
  ALU nan = VectorOp(ALUVectorOpcode::kAdd, 2);
  nan.src1_register = 20;
  nan.src1_temp = false;
  const Emitted used = EmitTrimmed(Two(nan, ReadToPosition(2)), fixture);
  REQUIRE(used.ok);
  CHECK_HAS(used.text, "float4 c20 = asfloat(uint4(0x3F800000u");
  // Nothing reads the loop constant, so it is not declared.
  CHECK_LACKS(used.text, "int4 i7");
  const Emitted unused =
      EmitTrimmed(Two(VectorOp(ALUVectorOpcode::kAdd, 2), ReadToPosition(2)), fixture);
  REQUIRE(unused.ok);
  CHECK_LACKS(unused.text, "c20");
}

REX_TEST_CASE("A constant is loaded once at the top on Vulkan", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1},
                       {"g_Matrix", ConstantRegisterSet::kFloat, 10, 4}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul, 2);
  alu.src1_register = 4;
  alu.src1_temp = false;
  alu.src2_register = 11;
  alu.src2_temp = false;
  ALU raw = VectorOp(ALUVectorOpcode::kAdd, 3);
  raw.src1_register = 30;
  raw.src1_temp = false;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(alu);
  program.AddBody(raw);
  ALU both = ReadToPosition(2);
  both.src2_register = 3;
  program.AddBody(both);
  const Emitted emitted = EmitTrimmed(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"#ifdef __spirv__",
                               "float4 g_Color = vk::RawBufferLoad<float4>(g_PushConstants."
                               "VertexShaderConstants + 64, 0x10);",
                               "float4 c30 = vk::RawBufferLoad<float4>(g_PushConstants."
                               "VertexShaderConstants + 480, 0x10);",
                               "#endif"}));
  CHECK_LACKS(emitted.text, "#define g_Color");
  CHECK_LACKS(emitted.text, "#define c30");
  CHECK_STATEMENT(emitted.text,
                  "#define g_Matrix(INDEX) vk::RawBufferLoad<float4>(g_PushConstants."
                  "VertexShaderConstants + (10 + (INDEX)) * 16, 0x10)");
  CHECK_STATEMENT(emitted.text, "float4 g_Color : packoffset(c4);");
  CHECK_STATEMENT(emitted.text, "float4 c30 : packoffset(c30);");
}

REX_TEST_CASE("A result nothing reads is not computed", "[gpu][shader][hlsl][trim]") {
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(ALUVectorOpcode::kMul, 4));
  program.AddBody(ReadToPosition(4));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "r2");
  CHECK_STATEMENT(emitted.text, "r4.xyzw = asfloat(rexMulBits(asuint(r0), asuint(r1)));");
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = asfloat(rexAddBits(asuint(r4), asuint(r1)));");
}

REX_TEST_CASE("Only the components something reads are written", "[gpu][shader][hlsl][trim]") {
  ALU write = VectorOp(ALUVectorOpcode::kAdd, 2);
  const Emitted emitted = EmitTrimmed(Two(write, ReadToPosition(2, ALUSwizzle(kY, kZ, kZ, kY))));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.yz = asfloat(rexAddBits(asuint(r0), asuint(r1))).yz;");
  CHECK_LACKS(emitted.text, "r2.xyzw");
  CHECK_LACKS(emitted.text, "r2.x ");
}

REX_TEST_CASE("A fetch nothing reads is not emitted and its sampler is not declared",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"STex", ConstantRegisterSet::kSampler, 0, 1}};
  TexFetchFields fetch;
  fetch.destination = 1;
  Program dead;
  dead.Add(Exec(0, 1, Sequence({true}), true));
  dead.AddBody(fetch);
  const Emitted unused = EmitTrimmed(dead, fixture);
  REQUIRE(unused.ok);
  CHECK_LACKS(unused.text, "tfetch2DExact");
  CHECK_LACKS(unused.text, "STex");

  Program live;
  live.Add(Exec(0, 2, Sequence({true, false}), true));
  live.AddBody(fetch);
  ALU out = VectorOp(ALUVectorOpcode::kAdd, 0);
  out.export_data = true;
  out.src1_register = 1;
  live.AddBody(out);
  const Emitted used = EmitTrimmed(live, fixture);
  REQUIRE(used.ok);
  CHECK_HAS(used.text, "r1.xyzw = tfetch2DExact(STex_Texture2DDescriptorIndex");
}

REX_TEST_CASE("One half that writes one value assigns it", "[gpu][shader][hlsl][trim]") {
  const Emitted vector = EmitTrimmed(Two(VectorOp(ALUVectorOpcode::kAdd, 2), ReadToPosition(2)));
  REQUIRE(vector.ok);
  CHECK_STATEMENT(vector.text, "r2.xyzw = asfloat(rexAddBits(asuint(r0), asuint(r1)));");
  CHECK_LACKS(vector.text, "float4 v;");

  // A scalar result into a component other than x, with nothing reading the previous scalar.
  ALU scalar = ScalarOp(ALUScalarOpcode::kAdds, 2, 0b0100);
  const Emitted one = EmitTrimmed(Two(scalar, ReadToPosition(2, ALUSwizzle(kZ, kZ, kZ, kZ))));
  REQUIRE(one.ok);
  CHECK_STATEMENT(one.text, "r2.z = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));");
  CHECK_LACKS(one.text, "float s;");
  CHECK_LACKS(one.text, "ps");

  // The previous scalar is kept when a later instruction reads it.
  ALU reader = ScalarOp(ALUScalarOpcode::kAddsPrev, 3, 0b0001);
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(scalar);
  program.AddBody(reader);
  ALU both = ReadToPosition(2, ALUSwizzle(kZ, kZ, kZ, kZ));
  both.src2_register = 3;
  program.AddBody(both);
  const Emitted kept = EmitTrimmed(program);
  REQUIRE(kept.ok);
  CHECK_STATEMENT(kept.text, "float ps = 0.0;");
  CHECK_STATEMENT(kept.text, "ps = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));");
  CHECK_STATEMENT(kept.text, "r2.z = ps;");
  CHECK_STATEMENT(kept.text, "ps = asfloat(rexAddBits(asuint(r1.x), asuint(ps)));");
  CHECK_STATEMENT(kept.text, "r3.x = ps;");
}

REX_TEST_CASE("Two halves of one instruction keep their temporaries", "[gpu][shader][hlsl][trim]") {
  ALU pair = VectorOp(ALUVectorOpcode::kMul, 1, 0b1111);
  pair.scalar_opcode = ALUScalarOpcode::kAdds;
  pair.scalar_dest = 3;
  pair.scalar_mask = 0b0001;
  pair.src3_register = 1;
  pair.src3_swizzle = ScalarSwizzle(kX, kY);
  ALU read_both = ReadToPosition(1);
  read_both.src2_register = 3;
  const Emitted emitted = EmitTrimmed(Two(pair, read_both));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"{", "float4 v;", "v = asfloat(rexMulBits(asuint(r0), asuint(r1)));",
                               "float s;", "s = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));",
                               "r1.xyzw = v;", "r3.x = s;", "}"}));
}

REX_TEST_CASE("Host arithmetic of a fast vertex shader keeps its precise temporary",
              "[gpu][shader][hlsl][trim]") {
  auto layout = MakeTestLayout();
  layout.accuracy.vertex_math = rex::xenos::Accuracy::kFast;
  const Emitted vertex =
      EmitWith(Two(VectorOp(ALUVectorOpcode::kMul, 2), ReadToPosition(2)), Fixture{}, layout);
  REQUIRE(vertex.ok);
  CHECK(
      InOrder(vertex.text, {"{", "precise float4 v;", "v = rexMul(r0, r1);", "r2.xyzw = v;", "}"}));
}

REX_TEST_CASE("A fast pixel shader stores a product from its expression",
              "[gpu][shader][hlsl][trim]") {
  ALU out = VectorOp(ALUVectorOpcode::kMax, 0);
  out.export_data = true;
  out.src1_register = 2;
  out.src2_register = 2;
  const Emitted emitted = EmitTrimmed(Two(VectorOp(ALUVectorOpcode::kMul, 2), out), Pixel());
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.xyzw = rexMul(r0, r1);");
  CHECK_LACKS(emitted.text, "precise ");
}

REX_TEST_CASE("An operand that is a literal is written as the number",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  // 0.5, 0.25, 2.0 and -3.0.
  fixture.floats = {{20, {0x3F000000, 0x3E800000, 0x40000000, 0xC0400000}}};
  ALU whole = VectorOp(ALUVectorOpcode::kMax, 2);
  whole.src1_register = 20;
  whole.src1_temp = false;
  const Emitted all = EmitTrimmed(Two(whole, ReadToPosition(2)), fixture);
  REQUIRE(all.ok);
  CHECK_STATEMENT(all.text, "float4 va = float4(0.5f, 0.25f, 2.0f, -3.0f);");
  CHECK_LACKS(all.text, "c20");

  // A swizzle, a negate and an absolute value are applied to the number.
  ALU one = ScalarOp(ALUScalarOpcode::kMaxs, 2, 0b0001);
  one.src3_register = 20;
  one.src3_temp = false;
  one.src3_swizzle = ScalarSwizzle(kW, kY);
  one.src3_negate = true;
  const Emitted scalar = EmitTrimmed(Two(one, ReadToPosition(2)), fixture);
  REQUIRE(scalar.ok);
  CHECK_STATEMENT(scalar.text, "float sa = 3.0f;");
  CHECK_STATEMENT(scalar.text, "float sb = -0.25f;");
  CHECK_LACKS(scalar.text, "c20");
}

REX_TEST_CASE("A relative read declares the constant file and the address register",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1},
                       {"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd, 2);
  alu.src1_register = 10;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  alu.src2_register = 4;
  alu.src2_temp = false;
  const Emitted emitted = EmitTrimmed(Two(alu, ReadToPosition(2)), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 g_ConstantFile[256] : packoffset(c0);");
  CHECK_STATEMENT(emitted.text, "#define g_Color g_ConstantFile[4]");
  CHECK_STATEMENT(emitted.text,
                  "float4 g_Color = vk::RawBufferLoad<float4>(g_PushConstants."
                  "VertexShaderConstants + 64, 0x10);");
  CHECK_LACKS(emitted.text, "g_Matrix");
  CHECK_STATEMENT(emitted.text,
                  "r2.xyzw = "
                  "asfloat(rexAddBits(asuint(rexReadConstantFile(a0 + 10)), asuint(g_Color)));");
  CHECK_STATEMENT(emitted.text, "int a0 = 0;");
}

REX_TEST_CASE("The predicate is declared only when something tests or sets it",
              "[gpu][shader][hlsl][trim]") {
  Program program;
  program.Add(PredExec(true, 0, 1, Sequence({false})));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 2));
  program.AddBody(ReadToPosition(2));
  const Emitted tested = EmitTrimmed(program);
  REQUIRE(tested.ok);
  CHECK_STATEMENT(tested.text, "bool p0 = false;");
  CHECK_STATEMENT(tested.text, "if (p0)");
  CHECK_LACKS(tested.text, "int a0");

  ALU set = ScalarOp(ALUScalarOpcode::kSetpEq, 2, 0b0001);
  const Emitted written = EmitTrimmed(Two(set, ReadToPosition(2)));
  REQUIRE(written.ok);
  CHECK_STATEMENT(written.text, "bool p0 = false;");
  CHECK_STATEMENT(written.text, "p0 = sp;");
}

REX_TEST_CASE("A folded literal is a 32 bit float in every helper", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  // 0.5, 0.25, 2.0 and -3.0 in register 20, and 2^-10 in register 21.
  fixture.floats = {{20, {0x3F000000, 0x3E800000, 0x40000000, 0xC0400000}},
                    {21, {0x3A800000, 0x3A800000, 0x3A800000, 0x3A800000}}};
  struct Case {
    ALUVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kMul,
       "r2.xyzw = asfloat(rexMulBits(asuint(float4(0.5f, 0.25f, 2.0f, -3.0f)), asuint(r1)));"},
      {ALUVectorOpcode::kMax, "float4 va = float4(0.5f, 0.25f, 2.0f, -3.0f);"},
      {ALUVectorOpcode::kMin, "float4 va = float4(0.5f, 0.25f, 2.0f, -3.0f);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    ALU alu = VectorOp(test.opcode, 2);
    alu.src1_register = 20;
    alu.src1_temp = false;
    const Emitted emitted = EmitTrimmed(Two(alu, ReadToPosition(2)), fixture, true);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_LACKS(emitted.text, "0.5,");
  }

  // A scalar helper with the literal on the left and a register on the right.
  ALU scalar = ScalarOp(ALUScalarOpcode::kMulsc0);
  scalar.src3_register = 21;
  scalar.src3_temp = false;
  scalar.src3_swizzle = 4u | kY | (((kX - 3) & 3u) << 6);
  const Emitted helper = EmitTrimmed(Two(scalar, ReadToPosition(2)), fixture, true);
  REQUIRE(helper.ok);
  CHECK_STATEMENT(helper.text, "r2.x = asfloat(rexMulBits(asuint(0.0009765625f), asuint(r4.y)));");
}

REX_TEST_CASE("An expression of two folded literals is computed in 32 bit floats",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.floats = {{20, {0x3F000000, 0x3E800000, 0x40000000, 0xC0400000}}};
  ALU both = ScalarOp(ALUScalarOpcode::kMuls, 2, 0b0001);
  both.src3_register = 20;
  both.src3_temp = false;
  both.src3_swizzle = ScalarSwizzle(kW, kY);
  const Emitted plain = EmitTrimmed(Two(both, ReadToPosition(2)), fixture);
  REQUIRE(plain.ok);
  CHECK_STATEMENT(plain.text, "r2.x = asfloat(rexMulBits(asuint(-3.0f), asuint(0.25f)));");
  const Emitted exact = EmitTrimmed(Two(both, ReadToPosition(2)), fixture, true);
  REQUIRE(exact.ok);
  CHECK_STATEMENT(exact.text, "r2.x = asfloat(rexMulBits(asuint(-3.0f), asuint(0.25f)));");
  CHECK_LACKS(exact.text, "-3.0,");
}

REX_TEST_CASE("Awkward numbers keep their value and their suffix", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  // The smallest denormal, the largest float, the smallest normal float and 0.1.
  fixture.floats = {{20, {0x00000001, 0x7F7FFFFF, 0x00800000, 0x3DCCCCCD}}};
  ALU alu = VectorOp(ALUVectorOpcode::kMul, 2);
  alu.src1_register = 20;
  alu.src1_temp = false;
  const Emitted emitted = EmitTrimmed(Two(alu, ReadToPosition(2)), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "rexMulBits(asuint(float4(1e-45f, 3.4028235e+38f, 1.1754944e-38f, 0.1f)), asuint(r1))");
}

REX_TEST_CASE("An instruction read only by a removed instruction is removed too",
              "[gpu][shader][hlsl][trim]") {
  Program program;
  program.Add(Exec(0, 4, 0, true));
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 2));
  ALU second = VectorOp(ALUVectorOpcode::kAdd, 3);
  second.src1_register = 2;
  program.AddBody(second);
  ALU third = VectorOp(ALUVectorOpcode::kAdd, 4);
  third.src1_register = 3;
  program.AddBody(third);
  program.AddBody(ReadToPosition(0));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = asfloat(rexAddBits(asuint(r0), asuint(r1)));");
  CHECK_LACKS(emitted.text, "r2");
  CHECK_LACKS(emitted.text, "r3");
  CHECK_LACKS(emitted.text, "r4");

  // Untrimmed, all of them stay.
  const Emitted full = Emit(program);
  REQUIRE(full.ok);
  CHECK_STATEMENT(full.text, "r4.xyzw = v;");
}

REX_TEST_CASE("A chain of dead instructions longer than the round cap translates",
              "[gpu][shader][hlsl][trim]") {
  constexpr u32 kChain = 14;
  // An exec holds a few instructions, so the chain is spread over several.
  constexpr u32 kPerExec = 4;
  constexpr u32 kTotal = kChain + 1;
  Program program;
  for (u32 first = 0; first < kTotal; first += kPerExec) {
    const u32 count = kTotal - first < kPerExec ? kTotal - first : kPerExec;
    program.Add(Exec(first, count, 0, first + count == kTotal));
  }
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 2));
  for (u32 i = 1; i < kChain; ++i) {
    ALU link = VectorOp(ALUVectorOpcode::kAdd, 2 + i);
    link.src1_register = 1 + i;
    program.AddBody(link);
  }
  program.AddBody(ReadToPosition(0));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  // Each round removes the end of the chain, so the head remains when the rounds run out.
  CHECK_STATEMENT(emitted.text, "r2.xyzw = asfloat(rexAddBits(asuint(r0), asuint(r1)));");
  CHECK_LACKS(emitted.text, "r15");
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = asfloat(rexAddBits(asuint(r0), asuint(r1)));");
}

namespace {

constexpr u32 kKernelStride = 0x3A800000;
constexpr u32 kNearHalf = 0x3F004000;
constexpr u32 kHalf = 0x3F000000;
constexpr u32 kTwo = 0x40000000;

Fixture MakeLiteralFixture() {
  Fixture fixture = Pixel();
  fixture.floats = {{256 + 7, {kKernelStride, kNearHalf, kHalf, kTwo}}};
  return fixture;
}

ALU ReadLiteral() {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd, 0);
  alu.export_data = true;
  alu.src1_register = 7;
  alu.src1_temp = false;
  alu.src2_register = 1;
  return alu;
}

/** A layout with a rule for component x and one for component y of register 7. */
ShaderBindingLayout MakeLiteralLayout(const Program& program) {
  ShaderBindingLayout layout = MakeTestLayout();
  const u64 hash = GetShaderHashOf(program, MakeLiteralFixture());
  layout.literal_rules.push_back({{hash}, {{7, 0}}, "({value} * g_Scale)", false});
  layout.literal_rules.push_back({{hash}, {{7, 1}}, "({value} + g_Scale)", false});
  return layout;
}

}  // namespace

REX_TEST_CASE("A literal rule rewrites the component of the register it names",
              "[gpu][shader][hlsl]") {
  const Program program = One(ReadLiteral());
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeLiteralFixture(), MakeLiteralLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "float4 c7 = float4((asfloat(0x3A800000u) * g_Scale), (asfloat(0x3F004000u) + "
                  "g_Scale), asfloat(0x3F000000u), asfloat(0x40000000u));");
  REQUIRE(report.literal_rule.size() == 2);
  CHECK(report.literal_rule[0].size() == 1);
  CHECK(report.literal_rule[1].size() == 1);
}

REX_TEST_CASE("A literal rule rewrites each literal it lists and leaves the others alone",
              "[gpu][shader][hlsl]") {
  Fixture fixture = MakeLiteralFixture();
  fixture.floats.push_back({256 + 8, {kKernelStride, kNearHalf, kHalf, kTwo}});
  ALU other = ReadLiteral();
  other.src1_register = 8;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(ReadLiteral());
  program.AddBody(other);
  ShaderBindingLayout layout = MakeTestLayout();
  layout.literal_rules.push_back(
      {{GetShaderHashOf(program, fixture)}, {{7, 2}, {8, 0}, {9, 0}}, "({value} * 2.0)", false});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, fixture, layout, report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "float4 c7 = float4(asfloat(0x3A800000u), asfloat(0x3F004000u), "
                  "(asfloat(0x3F000000u) * 2.0), asfloat(0x40000000u));");
  CHECK_STATEMENT(emitted.text,
                  "float4 c8 = float4((asfloat(0x3A800000u) * 2.0), asfloat(0x3F004000u), "
                  "asfloat(0x3F000000u), asfloat(0x40000000u));");
  CHECK(report.literal_rule[0] == std::set<u32>{7 * 4 + 2, 8 * 4});
}

REX_TEST_CASE("A trimmed shader rewrites the literal where it is folded into the code",
              "[gpu][shader][hlsl]") {
  const Program program = One(ReadLiteral());
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitWith(program, MakeLiteralFixture(), MakeLiteralLayout(program), &report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "(asfloat(0x3A800000u) * g_Scale)");
  CHECK_HAS(emitted.text, "(asfloat(0x3F004000u) + g_Scale)");
  CHECK_HAS(emitted.text, "0.5f");
  CHECK(report.literal_rule[0].size() == 1);
  CHECK(report.literal_rule[1].size() == 1);
}

REX_TEST_CASE("A rewritten literal keeps the negation of the operand", "[gpu][shader][hlsl]") {
  ALU alu = ReadLiteral();
  alu.src1_negate = true;
  const Program program = One(alu);
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitWith(program, MakeLiteralFixture(), MakeLiteralLayout(program), &report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "-(asfloat(0x3A800000u) * g_Scale)");
  CHECK_HAS(emitted.text, "-0.5f");
}

REX_TEST_CASE("A literal read twice counts once for each component", "[gpu][shader][hlsl]") {
  ALU again = ReadLiteral();
  again.vector_dest = 1;
  again.export_data = false;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(again);
  program.AddBody(ReadLiteral());
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitWith(program, MakeLiteralFixture(), MakeLiteralLayout(program), &report);
  REQUIRE(emitted.ok);
  CHECK(report.literal_rule[0].size() == 1);
  CHECK(report.literal_rule[1].size() == 1);
}

REX_TEST_CASE("A literal rule applies only to the shaders it lists", "[gpu][shader][hlsl]") {
  const Program program = One(ReadLiteral());
  ShaderBindingLayout layout = MakeLiteralLayout(program);
  for (rex::xenos::LiteralRule& rule : layout.literal_rules) {
    rule.shaders[0] ^= 1;
  }
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, MakeLiteralFixture(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "g_Scale");
  CHECK(report.literal_rule[0].empty());
  CHECK(report.literal_rule[1].empty());
}
