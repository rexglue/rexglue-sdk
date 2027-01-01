/**
 * @file        tests/unit/gpu/hlsl_translator_metal_test.cpp
 * @brief       The Metal dialect of the files of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

#include <format>
#include <string>
#include <vector>

#include "gpu/hlsl_metal_run.h"
#include "reference_shader.h"

using namespace hlsl_translator_test;

namespace {

size_t CountText(std::string_view text, std::string_view needle) {
  size_t count = 0;
  for (size_t at = text.find(needle); at != std::string_view::npos;
       at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

Program OneTextureFetch() {
  TexFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return program;
}

}  // namespace

REX_TEST_CASE("A layout with a table offset takes one block with the addresses of the tables",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.metal.address_buffer = 2;
  layout.metal.table_offset = 120;
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "#define REX_VERTEX_SHADER\n#define REX_METAL_TABLE_OFFSET 120\n#endif");
  CHECK_HAS(emitted.text, "constant rexRootData& root [[buffer(2)]]");
  CHECK_HAS(emitted.text, "program.g_PushConstants = root.constants;");
  CHECK(emitted.text.find("pushConstants [[buffer(") == std::string::npos);
  CHECK(emitted.text.find("[[sample_mask]]") == std::string::npos);

  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel(), layout);
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "\tuint rexSampleMask [[sample_mask]];\n");
  CHECK_HAS(pixel.text, "\toutput.rexSampleMask = NriPipelineSampleMask;\n");
}

REX_TEST_CASE("A vertex function of the XD3D layout writes the user clip distances of Metal",
              "[gpu][shader][hlsl]") {
  const Emitted emitted =
      Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, rex::xenos::MakeXD3DLayout());
  REQUIRE(emitted.ok);
  CHECK(CountText(emitted.text, "\tfloat rexClipDistances [[clip_distance]] [6];\n") == 2);
  CHECK(CountText(emitted.text,
                  "output.rexClipDistances[i] = program.rexGetClipDistance(output.oPos, i);") ==
        2);
  const Emitted reference = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(reference.ok);
  CHECK(reference.text.find("clip_distance") == std::string::npos);
}

REX_TEST_CASE("A vertex shader ends with the struct end and the vertex function of Metal",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "#ifdef __METAL_VERSION__\n#define REX_VERTEX_SHADER\n#endif\n#include \"");
  CHECK_HAS(emitted.text,
            "struct rexPointSizeOutput\n{\n#ifdef __METAL_VERSION__\n\tfloat size;\n"
            "#else\n\t[[vk::builtin(\"PointSize\")]] float size : PSIZE;\n#endif\n");
  // The Metal form of main is inlined into the stage functions.
  CHECK(CountText(emitted.text,
                  "#ifdef __METAL_VERSION__\n[[clang::always_inline]] void main(\n") == 1);
  CHECK(CountText(emitted.text, "always_inline") == 1);
  CHECK(InOrder(
      emitted.text,
      {"#ifdef __METAL_VERSION__", "[[clang::always_inline]] void main(", "uint iVertexIndex,",
       "REX_OUT(float4) oPos,", "REX_OUT(float4) oTexCoord0,", "REX_OUT(float4) oColor1,",
       "REX_OUT(rexPointSizeOutput) oPointSize", ")", "#else", "#ifndef __spirv__",
       "[shader(\"vertex\")]", "#endif", "void main(", ")", "#endif", "{"}));
  CHECK(InOrder(emitted.text, {"}",
                               "#ifdef __METAL_VERSION__",
                               "};",
                               "struct rexVertexOutput",
                               "{",
                               "float4 oPos [[position, invariant]];",
                               "float4 oTexCoord0 [[user(TEXCOORD0)]];",
                               "float4 oColor1 [[user(COLOR1)]];",
                               "};",
                               "struct rexVertexPointOutput",
                               "{",
                               "float4 oPos [[position, invariant]];",
                               "float4 oTexCoord0 [[user(TEXCOORD0)]];",
                               "float4 oColor1 [[user(COLOR1)]];",
                               "float oPointSize [[point_size]];",
                               "};",
                               "vertex rexVertexOutput shaderMain(",
                               "uint iVertexIndex [[vertex_id]],",
                               "constant PushConstants& pushConstants [[buffer(0)]]",
                               ")",
                               "{",
                               "rexProgram program;",
                               "program.g_PushConstants = pushConstants;",
                               "rexVertexOutput output;",
                               "rexProgram::rexPointSizeOutput pointSize;",
                               "return output;",
                               "}",
                               "vertex rexVertexPointOutput shaderMainPoints(",
                               "uint iVertexIndex [[vertex_id]],",
                               "constant PushConstants& pushConstants [[buffer(0)]]",
                               ")",
                               "{",
                               "rexProgram program;",
                               "program.g_PushConstants = pushConstants;",
                               "rexVertexPointOutput output;",
                               "rexProgram::rexPointSizeOutput pointSize;",
                               "output.oPointSize = pointSize.size;",
                               "return output;",
                               "}",
                               "#endif"}));
  CHECK(CountText(emitted.text, "\tprogram.main(iVertexIndex, output.oPos, output.oTexCoord0, ") ==
        2);
  CHECK(CountText(emitted.text, ", output.oColor1, pointSize);\n") == 2);
  // Only the function for points has the point size among its outputs.
  CHECK(CountText(emitted.text, "[[point_size]]") == 1);
  CHECK(CountText(emitted.text, "output.oPointSize = pointSize.size;") == 1);
  // A shader without a texture instruction takes no heap.
  CHECK_LACKS(emitted.text, "HeapBuffer");
  CHECK_LACKS(emitted.text, "rexVertexInput");
}

REX_TEST_CASE("A pixel shader ends with the fragment function of Metal and the heaps it reads",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.accuracy.textures = rex::xenos::Accuracy::kFast;
  const Emitted fast = Emit(OneTextureFetch(), Pixel(), layout);
  REQUIRE(fast.ok);
  CHECK_HAS(fast.text, "#ifdef __METAL_VERSION__\n#define REX_PIXEL_SHADER\n#endif\n#include \"");
  CHECK(CountText(fast.text, "#ifdef __METAL_VERSION__\n[[clang::always_inline]] void main(\n") ==
        1);
  CHECK(InOrder(fast.text,
                {"#ifdef __METAL_VERSION__", "[[clang::always_inline]] void main(", "float4 iPos,",
                 "float4 iTexCoord0,", "bool iFace,", "REX_OUT(float4) oC0", ")"}));
  CHECK(InOrder(fast.text,
                {"struct rexPixelInput", "float4 iPos [[position]];",
                 "float4 iTexCoord0 [[user(TEXCOORD0)]];",
                 "float4 iColor0 [[user(COLOR0), centroid_perspective]];", "struct rexPixelOutput",
                 "float4 oC0 [[color(0)]];", "fragment rexPixelOutput shaderMain(",
                 "rexPixelInput input [[stage_in]],", "bool iFace [[front_facing]],",
                 "constant PushConstants& pushConstants [[buffer(0)]],",
                 "const device rexTexture2DHeapBuffer& texture2DHeap [[buffer(1)]],",
                 "const device rexTexture3DHeapBuffer& texture3DHeap [[buffer(2)]],",
                 "const device rexTextureCubeHeapBuffer& textureCubeHeap [[buffer(3)]],",
                 "const device rexTexture2DArrayHeapBuffer& texture2DArrayHeap [[buffer(4)]],",
                 "const device rexSamplerHeapBuffer& samplerHeap [[buffer(5)]]",
                 "program.g_Texture2DDescriptorHeap.buffer = &texture2DHeap;",
                 "program.g_SamplerDescriptorHeap.buffer = &samplerHeap;", "rexPixelOutput output;",
                 "return output;"}));
  CHECK_HAS(fast.text, "\tprogram.main(input.iPos, input.iTexCoord0, ");
  CHECK_HAS(fast.text, ", input.iColor1, iFace, output.oC0);\n");
  CHECK_LACKS(fast.text, "rexExactTexture2DHeapBuffer");

  // An exact slot reads the heaps of integer views too.
  const Emitted exact = Emit(OneTextureFetch(), Pixel());
  REQUIRE(exact.ok);
  CHECK(InOrder(
      exact.text,
      {"const device rexSamplerHeapBuffer& samplerHeap [[buffer(5)]],",
       "const device rexExactTexture2DHeapBuffer& exactTexture2DHeap [[buffer(6)]],",
       "const device rexExactTexture3DHeapBuffer& exactTexture3DHeap [[buffer(7)]],",
       "const device rexExactTexture2DArrayHeapBuffer& exactTextureCubeHeap [[buffer(8)]],",
       "const device rexExactTexture2DArrayHeapBuffer& exactTexture2DArrayHeap [[buffer(9)]]",
       "program.g_ExactTextureCubeDescriptorHeap.buffer = &exactTextureCubeHeap;"}));

  Fixture depth_only = Pixel();
  depth_only.pixel_outputs = kPixelOutputDepth;
  const Emitted depth = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), depth_only);
  REQUIRE(depth.ok);
  CHECK(InOrder(depth.text, {"struct rexPixelOutput", "{", "float oDepth [[depth(any)]];", "};"}));
}

REX_TEST_CASE("The Metal function takes its name and its buffers from the layout",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.metal.entry = "titleMain";
  layout.metal.address_buffer = 7;
  layout.metal.texture_2d_heap = 11;
  layout.metal.sampler_heap = 12;
  layout.metal.exact_texture_2d_array_heap = 20;
  const Emitted emitted = Emit(OneTextureFetch(), Pixel(), layout);
  REQUIRE(emitted.ok);
  CHECK(InOrder(
      emitted.text,
      {"fragment rexPixelOutput titleMain(", "constant PushConstants& pushConstants [[buffer(7)]],",
       "const device rexTexture2DHeapBuffer& texture2DHeap [[buffer(11)]],",
       "const device rexSamplerHeapBuffer& samplerHeap [[buffer(12)]],",
       "const device rexExactTexture2DArrayHeapBuffer& exactTexture2DArrayHeap [[buffer(20)]]"}));
  CHECK_LACKS(emitted.text, "shaderMain");
}

REX_TEST_CASE("The point function of a Metal vertex shader takes its name from the layout",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.metal.entry = "titleMain";
  layout.metal.point_entry = "titlePoints";
  const Emitted named = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(named.ok);
  CHECK(InOrder(named.text,
                {"struct rexVertexOutput", "struct rexVertexPointOutput",
                 "vertex rexVertexOutput titleMain(", "vertex rexVertexPointOutput titlePoints("}));
  CHECK_LACKS(named.text, "shaderMain");

  // An empty name leaves the function and its outputs out.
  layout.metal.point_entry.clear();
  const Emitted single = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(single.ok);
  CHECK_HAS(single.text, "vertex rexVertexOutput titleMain(");
  CHECK(CountText(single.text, "\nvertex ") == 1);
  CHECK_LACKS(single.text, "rexVertexPointOutput");
  CHECK_LACKS(single.text, "[[point_size]]");
  CHECK_HAS(single.text, "\trexProgram::rexPointSizeOutput pointSize;\n");

  // A pixel shader has one function.
  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel(), MakeTestLayout());
  REQUIRE(pixel.ok);
  CHECK(CountText(pixel.text, "\nfragment ") == 1);
  CHECK_LACKS(pixel.text, "shaderMainPoints");
  CHECK_LACKS(pixel.text, "pointSize");
}

REX_TEST_CASE("The reference header opens the struct of the Metal dialect before its first name",
              "[gpu][shader][hlsl]") {
  const auto files = rex::xenos::GetReferenceShaderFiles();
  const auto arithmetic = std::ranges::find(files, rex::xenos::kReferenceShaderArithmeticName,
                                            &rex::xenos::ReferenceShaderFile::name);
  REQUIRE(arithmetic != files.end());
  const std::string text(arithmetic->text);
  const size_t metal = text.find("#ifdef __METAL_VERSION__");
  const size_t program = text.find("struct rexProgram\n{");
  const size_t other = text.find("\n#else\n\n#define REX_OUT(type) out type\n");
  const size_t shared = text.find("#include \"shared_constants.hlsli\"");
  REQUIRE(metal != std::string::npos);
  REQUIRE(program != std::string::npos);
  REQUIRE(other != std::string::npos);
  REQUIRE(shared != std::string::npos);
  CHECK(metal < program);
  CHECK(program < other);
  CHECK(other < shared);
  // The HLSL spellings that Metal has no form of go through macros of both branches.
  for (const std::string_view name :
       {"REX_OUT(type)", "REX_INOUT(type)", "REX_BRANCH", "REX_FLATTEN", "REX_UNROLL", "REX_LOOP",
        "REX_NOINLINE", "REX_TABLE"}) {
    INFO(name);
    const std::string define = std::format("#define {}", name);
    CHECK(CountText(text.substr(0, other), define) == 1);
    CHECK(CountText(text.substr(other), define) == 1);
  }
  // The defaults for a project header without the macros are HLSL and stand in the texture files.
  std::string all;
  for (const rex::xenos::ReferenceShaderFile& file : files) {
    if (file.name != rex::xenos::kReferenceShaderXD3DName) {
      all += file.text;
    }
  }
  const std::string_view defaults = rex::xenos::kShaderMacroDefaults;
  CHECK(CountText(all, defaults) == 2);
  for (size_t at = all.find(defaults, text.size()); at != std::string::npos;
       at = all.find(defaults, at)) {
    all.erase(at, defaults.size());
  }
  for (const std::string_view spelling :
       {"[branch] ", "[loop] ", "[noinline]\n", ", out ", "(out ", ", inout ", "static const "}) {
    INFO(spelling);
    CHECK(CountText(all.substr(text.size()), spelling) == 0);
  }
}

REX_TEST_CASE("A vertex element of Metal is an attribute at the location of the layout",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  const rex::xenos::VertexInputBinding* position =
      layout.FindVertexInput(0, rex::xenos::ShaderUsage::kPosition, 0);
  REQUIRE(position != nullptr);
  const rex::u32 location = position->location;
  Fixture fixture;
  fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture, layout);
  REQUIRE(emitted.ok);
  INFO(emitted.text);
  const std::string attribute = std::format("float4 iPosition0 [[attribute({})]];", location);
  CHECK(InOrder(emitted.text,
                {"#ifdef __METAL_VERSION__", "};", "struct rexVertexInput", "{", attribute, "};",
                 "struct rexVertexOutput", "vertex rexVertexOutput shaderMain(",
                 "rexVertexInput input [[stage_in]],", "uint iVertexIndex [[vertex_id]],",
                 "constant PushConstants& pushConstants [[buffer(0)]]"}));
  CHECK_HAS(emitted.text, "\tprogram.main(input.iPosition0, iVertexIndex, output.oPos, ");
  CHECK(CountText(emitted.text, "[[attribute(") == 1);

  // The attribute follows the location of the layout entry.
  for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
    if (input.usage == rex::xenos::ShaderUsage::kPosition && input.usage_index == 0) {
      input.location = 13;
    }
  }
  const Emitted moved = Emit(program, fixture, layout);
  REQUIRE(moved.ok);
  CHECK_HAS(moved.text, "\tfloat4 iPosition0 [[attribute(13)]];\n");
  CHECK(CountText(moved.text, "[[attribute(") == 1);
}

REX_TEST_CASE(
    "An unsigned 2_10_10_10 vertex element of Metal is one word that the entry point "
    "takes apart",
    "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
    if (input.usage == rex::xenos::ShaderUsage::kPosition && input.usage_index == 0) {
      input.format = rex::xenos::VertexFormat::k_2_10_10_10;
      input.is_integer = true;
      input.location = 5;
    }
  }
  Fixture fixture;
  fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields fetch;
  fetch.destination = 1;
  fetch.format = static_cast<rex::u32>(rex::xenos::VertexFormat::k_2_10_10_10);
  fetch.is_integer = true;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture, layout);
  REQUIRE(emitted.ok);
  INFO(emitted.text);
  // The other targets and main read four components.
  CHECK_HAS(emitted.text, "\t[[vk::location(5)]] in uint4 iPosition0 : POSITION0");
  CHECK(InOrder(emitted.text, {"[[clang::always_inline]] void main(", "uint4 iPosition0,",
                               "struct rexVertexInput", "uint iPosition0 [[attribute(5)]];"}));
  CHECK(CountText(emitted.text,
                  "\tprogram.main(uint4(input.iPosition0 & 0x3FFu, (input.iPosition0 >> 10u) & "
                  "0x3FFu, (input.iPosition0 >> 20u) & 0x3FFu, input.iPosition0 >> 30u), ") == 2);

  // The signed form is a word on every target, which main takes apart.
  for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
    if (input.usage == rex::xenos::ShaderUsage::kPosition && input.usage_index == 0) {
      input.is_signed = true;
    }
  }
  fetch.is_signed = true;
  Program signed_program;
  signed_program.Add(Exec(0, 1, Sequence({true}), true));
  signed_program.AddBody(fetch);
  const Emitted packed = Emit(signed_program, fixture, layout);
  REQUIRE(packed.ok);
  CHECK_HAS(packed.text, "\tuint iPosition0 [[attribute(5)]];");
  CHECK_HAS(packed.text, "\tprogram.main(input.iPosition0, ");
}

REX_TEST_CASE("A cube map sample of Metal with gradients takes them through rexCubeGradient",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  const std::string_view result =
      "return isX ? gradientcube(d.xxy, d.zzw) : (isY ? gradientcube(d.xyy, d.zww) : "
      "gradientcube(d.xyx, d.zwz));";
  CHECK(InOrder(
      header,
      {"inline gradientcube rexCubeGradient(float3 location, float3 gradientH, float3 gradientV)",
       "bool isX = size.x >= max(size.y, size.z);", "bool isY = size.y >= size.z;",
       "float4 d = float4(h.xy, v.xy) - (q.xy / q.z).xyxy * float4(h.zz, v.zz);", result,
       "struct rexTextureCube"}));
  CHECK_HAS(header,
            "return view.sample(state, location, rexCubeGradient(location, gradientH, "
            "gradientV)); }");
  CHECK(CountText(header, "gradientcube(gradientH, gradientV)") == 0);
}

REX_TEST_CASE("The large functions of an exact fetch are out of line in a Metal library",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  const std::string_view outline =
      "#ifdef __METAL_VERSION__\n[[clang::noinline, clang::minsize]]\n#endif\n";
  for (const std::string_view function :
       {"uint4 rexAddLevel(", "uint4 rexGetLevelChannelsDXT1(", "uint4 rexGetLevelComponentDXT1(",
        "uint4 rexGetLevelComponentFixed(", "uint rexConvertLevelPacked(", "void rexGetLevelTaps(",
        "void rexGetLayerTaps("}) {
    INFO(function);
    CHECK_HAS(header, std::format("{}{}", outline, function));
  }
  CHECK(CountText(header, outline) == 28);
  CHECK_HAS(header, "\n\nuint4 rexGetFetchBits(");
}

REX_TEST_CASE("A Metal shader loads its constants through the addresses of the entry point",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  // The load of the Vulkan branch is a read through a pointer of the device address space.
  CHECK_HAS(header,
            "template <typename T> inline T RawBufferLoad(ulong address, uint alignment = "
            "4) { return *reinterpret_cast<const device T*>(address); }");
  CHECK_HAS(header, "return *reinterpret_cast<const device packed_float4*>(address); }");
  CHECK(InOrder(header, {"struct PushConstants", "ulong VertexShaderConstants;",
                         "ulong PixelShaderConstants;", "ulong SharedConstants;", "};",
                         "struct rexProgram", "{", "PushConstants g_PushConstants;"}));
  CHECK(InOrder(header, {"#ifdef __METAL_VERSION__", "#define __spirv__ 1", "#else"}));

  // A float constant of either stage and a shared constant are loads from one of the addresses.
  ALU add = VectorOp(ALUVectorOpcode::kAdd);
  add.src1_temp = false;
  add.src1_register = 3;
  const Emitted vertex = Emit(One(add));
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + ");
  CHECK_HAS(vertex.text, "\tprogram.g_PushConstants = pushConstants;\n");
  const Emitted pixel = Emit(One(add), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + ");
  CHECK_LACKS(pixel.text, "g_PushConstants.VertexShaderConstants");
  const auto shared = rexglue::cli::RenderSharedConstantsShader(MakeTestLayout());
  REQUIRE(shared);
  CHECK_HAS(*shared, "(g_PushConstants.SharedConstants + ");
}

REX_TEST_CASE("A kill of a Metal pixel shader is the deferred kill of the Vulkan branch",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kKillGt)), Pixel());
  REQUIRE(emitted.ok);
  INFO(emitted.text);
  // Metal reads the branch of __spirv__, which the header defines for it.
  CHECK(InOrder(emitted.text,
                {"bool pixelKilled = false;", "#ifdef __spirv__", "pixelKilled = true;", "#else",
                 "discard;", "#endif", "if (pixelKilled)", "discard;", "#ifdef __METAL_VERSION__",
                 "};", "fragment rexPixelOutput shaderMain("}));
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK_HAS(header, "#define discard discard_fragment()\n");
}

REX_TEST_CASE("The alpha test of a Metal pixel shader is inside the guard of the variant",
              "[gpu][shader][hlsl]") {
  ALU color = VectorOp(ALUVectorOpcode::kAdd, 0);
  color.export_data = true;
  ShaderBindingLayout layout = MakeTestLayout();
  layout.alpha_test_variants = true;
  const Emitted guarded = Emit(One(color), Pixel(), layout);
  REQUIRE(guarded.ok);
  INFO(guarded.text);
  CHECK(InOrder(guarded.text,
                {"#ifndef REX_NO_ALPHA_TEST", "rexAlphaTest(oC0.w);", "#endif", "}",
                 "#ifdef __METAL_VERSION__", "};", "fragment rexPixelOutput shaderMain("}));
  // The guard is around the call alone, so both variants have the same function and outputs.
  CHECK(CountText(guarded.text, "REX_NO_ALPHA_TEST") == 1);

  layout.alpha_test_variants = false;
  const Emitted plain = Emit(One(color), Pixel(), layout);
  REQUIRE(plain.ok);
  CHECK_HAS(plain.text, "rexAlphaTest(oC0.w);");
  CHECK_LACKS(plain.text, "REX_NO_ALPHA_TEST");
}

REX_TEST_CASE("Apple's compiler reads the emitted files as Metal Shading Language",
              "[gpu][shader][hlsl][metal]") {
  ShaderBindingLayout fast = MakeTestLayout();
  fast.accuracy.vertex_math = rex::xenos::Accuracy::kFast;
  fast.accuracy.textures = rex::xenos::Accuracy::kFast;
  ShaderBindingLayout exact = MakeTestLayout();
  exact.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  ALU point_size = VectorOp(ALUVectorOpcode::kAdd, kExportPointSize, 0b0001);
  point_size.export_data = true;
  ALU color = VectorOp(ALUVectorOpcode::kDp4, 0);
  color.export_data = true;
  Fixture position;
  position.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields vertex_fetch;
  vertex_fetch.destination = 1;
  Program position_program;
  position_program.Add(Exec(0, 1, Sequence({true}), true));
  position_program.AddBody(vertex_fetch);
  struct Case {
    std::string_view name;
    Program program;
    Fixture fixture;
    ShaderBindingLayout layout;
  };
  const Case cases[] = {
      {"vertex_fast", One(VectorOp(ALUVectorOpcode::kMad)), Fixture{}, fast},
      {"vertex_fast_element", position_program, position, fast},
      {"vertex_exact_point_size", One(point_size), Fixture{}, exact},
      {"pixel_fast_color", One(color), Pixel(), fast},
      {"pixel_exact_color", One(color), Pixel(), exact},
      {"pixel_fast_kill", One(VectorOp(ALUVectorOpcode::kKillGt)), Pixel(), fast},
      {"pixel_fast_fetch", OneTextureFetch(), Pixel(), fast},
      {"pixel_exact_fetch", OneTextureFetch(), Pixel(), exact},
  };
  for (const Case& c : cases) {
    INFO(c.name);
    // The arguments of a build of the layout, and every warning as an error.
    rex::test::HLSLMetalCompiler compiler(c.layout);
    const Emitted emitted = EmitWith(c.program, c.fixture, c.layout);
    REQUIRE(emitted.ok);
    const std::vector<rex::u8> library =
        compiler.Compile(emitted.text,
                         c.fixture.vertex ? rex::xenos::ShaderContainerType::kVertex
                                          : rex::xenos::ShaderContainerType::kPixel,
                         rexglue::cli::ShaderTarget::kMetal, {"-Werror"});
    CHECK(rex::test::IsMetalLibrary(library));
    // The library holds the stage functions by name, and main only inside them.
    const std::string_view bytes(reinterpret_cast<const char*>(library.data()), library.size());
    CHECK(bytes.find(c.layout.metal.entry) != std::string_view::npos);
    CHECK((bytes.find(c.layout.metal.point_entry) != std::string_view::npos) == c.fixture.vertex);
    CHECK(bytes.find("rexProgram4main") == std::string_view::npos);
  }
}

REX_TEST_CASE("The define of the variant gives a Metal library without the alpha test",
              "[gpu][shader][hlsl][metal]") {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.alpha_test_variants = true;
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kFast;
  rex::test::HLSLMetalCompiler compiler(layout);
  ALU color = VectorOp(ALUVectorOpcode::kAdd, 0);
  color.export_data = true;
  const Emitted emitted = EmitWith(One(color), Pixel(), layout);
  REQUIRE(emitted.ok);
  const auto pixel = rex::xenos::ShaderContainerType::kPixel;
  const auto metal = rexglue::cli::ShaderTarget::kMetal;
  const std::vector<rex::u8> tested = compiler.Compile(emitted.text, pixel, metal, {"-Werror"});
  const std::vector<rex::u8> untested =
      compiler.Compile(emitted.text, pixel, metal, {"-Werror", "-D", "REX_NO_ALPHA_TEST"});
  CHECK(rex::test::IsMetalLibrary(tested));
  CHECK(rex::test::IsMetalLibrary(untested));
  CHECK(tested != untested);
  CHECK(untested.size() < tested.size());
}
