/**
 * @file        tests/unit/gpu/hlsl_translator_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace {

using namespace shader_test;
using rex::gpu::HLSLShaderTranslator;
using rex::xenos::MakeReferenceLayout;
using rex::xenos::ShaderBindingLayout;

constexpr u32 kExportPosition = 62;
constexpr u32 kExportPointSize = 63;
constexpr u32 kExportDepth = 61;
constexpr u32 kExportAddress = 32;

struct Emitted {
  bool ok = false;
  std::string text;
  std::string error;
};

Emitted EmitWith(const Program& program, Fixture fixture, const ShaderBindingLayout& layout,
                 HLSLShaderTranslator::RuleReport* report = nullptr) {
  fixture.microcode = program.Words();
  const Built built = Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  auto result = HLSLShaderTranslator::Translate(*container, layout, report);
  Emitted emitted;
  emitted.ok = result.has_value();
  if (result) {
    emitted.text = *result;
  } else {
    emitted.error = result.error().message;
  }
  INFO(emitted.text);
  INFO(emitted.error);
  return emitted;
}

/** Emits with every instruction in the form the hardware executes it. */
Emitted Emit(const Program& program, Fixture fixture, ShaderBindingLayout layout) {
  layout.trim_output = false;
  return EmitWith(program, std::move(fixture), layout);
}

/** Emits with every instruction in the form the hardware executes it and counts the rule rewrites.
 */
Emitted EmitRules(const Program& program, Fixture fixture, ShaderBindingLayout layout,
                  HLSLShaderTranslator::RuleReport& report) {
  layout.trim_output = false;
  return EmitWith(program, std::move(fixture), layout, &report);
}

Emitted Emit(const Program& program, Fixture fixture = Fixture{}) {
  return Emit(program, std::move(fixture), MakeReferenceLayout());
}

/** Emits with what the shader does not need left out. */
Emitted EmitTrimmed(const Program& program, Fixture fixture = Fixture{}, bool exact = false) {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.exact_arithmetic = exact;
  return EmitWith(program, std::move(fixture), layout);
}

Emitted EmitExact(const Program& program, Fixture fixture = Fixture{}) {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.exact_arithmetic = true;
  return Emit(program, std::move(fixture), layout);
}

/** A program with one exec that ends the shader, holding the given ALU instruction. */
Program One(const Alu& alu) {
  Program program;
  program.Add(Exec(0, 1, Sequence({false}), true));
  program.AddBody(alu);
  return program;
}

Fixture Pixel() {
  Fixture fixture;
  fixture.vertex = false;
  fixture.pixel_outputs = kPixelOutputColor0;
  return fixture;
}

Alu VectorOp(AluVectorOpcode opcode, u32 destination = 2, u32 mask = 0b1111) {
  Alu alu;
  alu.vector_opcode = opcode;
  alu.vector_dest = destination;
  alu.vector_mask = mask;
  alu.src1_register = 0;
  alu.src2_register = 1;
  alu.src3_register = 2;
  return alu;
}

/** The scalar operand swizzle that selects a as the component a and b as the component b. */
u32 ScalarSwizzle(u32 a, u32 b) {
  return AluSwizzle(b, kY, kZ, a);
}

Alu ScalarOp(AluScalarOpcode opcode, u32 destination = 2, u32 mask = 0b0001) {
  Alu alu;
  alu.scalar_opcode = opcode;
  alu.scalar_dest = destination;
  alu.scalar_mask = mask;
  alu.src3_register = 1;
  alu.src3_swizzle = ScalarSwizzle(kX, kY);
  return alu;
}

bool Has(const std::string& text, std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

/** True when a whole line of the text, without its indent, is the statement. */
bool HasStatement(const std::string& text, std::string_view statement) {
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    size_t first = start;
    while (first < end && (text[first] == '\t' || text[first] == ' ')) {
      ++first;
    }
    if (std::string_view(text).substr(first, end - first) == statement) {
      return true;
    }
    start = end + 1;
  }
  return false;
}

/** True when the statements appear as whole lines of the text in this order. */
bool InOrder(const std::string& text, std::initializer_list<std::string_view> statements) {
  auto wanted = statements.begin();
  size_t start = 0;
  while (start < text.size() && wanted != statements.end()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    size_t first = start;
    while (first < end && (text[first] == '\t' || text[first] == ' ')) {
      ++first;
    }
    if (std::string_view(text).substr(first, end - first) == *wanted) {
      ++wanted;
    }
    start = end + 1;
  }
  return wanted == statements.end();
}

#define CHECK_STATEMENT(text, statement) CHECK(HasStatement((text), (statement)))
#define CHECK_HAS(text, needle) CHECK(Has((text), (needle)))
#define CHECK_LACKS(text, needle) CHECK_FALSE(Has((text), (needle)))

}  // namespace

REX_TEST_CASE("The shader file names its type, its hash and the arithmetic mode",
              "[gpu][shader][hlsl]") {
  const Emitted vertex = Emit(One(VectorOp(AluVectorOpcode::kAdd)));
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "// vertex shader hash=0x");
  CHECK_HAS(vertex.text, "arithmetic=plain");
  CHECK_HAS(vertex.text, "#include \"rexglue_shader.hlsli\"");
  const Emitted pixel = EmitExact(One(VectorOp(AluVectorOpcode::kAdd)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "// pixel shader hash=0x");
  CHECK_HAS(pixel.text, "arithmetic=exact");
}

REX_TEST_CASE("The layout names the header the file includes", "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.header = "title_shader.hlsli";
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "#include \"title_shader.hlsli\"");
}

REX_TEST_CASE("The reference header defines every name the translator documents",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  const ShaderBindingLayout layout = MakeReferenceLayout();
  for (const char* name : {"REX_FLT_MAX",
                           "g_PushConstants",
                           "g_Booleans",
                           "g_BooleansArray",
                           "rexAlphaTest",
                           "g_AlphaTestFunction",
                           "g_AlphaTestReference",
                           "shared_constants.hlsli",
                           "BOOL_BIT",
                           "g_Texture2DDescriptorHeap",
                           "g_Texture3DDescriptorHeap",
                           "g_TextureCubeDescriptorHeap",
                           "g_Texture2DArrayDescriptorHeap",
                           "g_SamplerDescriptorHeap",
                           "tfetch2D",
                           "tfetch3D",
                           "tfetchCube",
                           "getWeights2D",
                           "getWeights3D",
                           "cube(",
                           "rexMul",
                           "rexMax",
                           "rexMin",
                           "float rexMaxNum(",
                           "float rexReduceFloatPrecision(",
                           "float rexLogc(",
                           "float rexRcpc(",
                           "float rexRcpf(",
                           "float rexRsq(",
                           "float rexRsqc(",
                           "float rexRsqf(",
                           "uint4 rexAddBits(",
                           "uint4 rexMulBits(",
                           "uint4 rexMadBits(",
                           "uint rexDot2Bits(",
                           "uint rexDot3Bits(",
                           "uint rexDot4Bits(",
                           "rexAddress"}) {
    INFO(name);
    CHECK_HAS(header, name);
  }
  CHECK_HAS(header, layout.vertex_constants.push_member);
  CHECK_HAS(header, layout.pixel_constants.push_member);
  CHECK_HAS(header, layout.shared_push_member);
  CHECK_HAS(header, layout.bool_macro);
}

REX_TEST_CASE(
    "The reference header text of the alpha test holds the exact compares and the not equal case",
    "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_HAS(header, "bool less = alpha < reference;");
  CHECK_HAS(header, "bool equal = alpha == reference;");
  CHECK_HAS(header, "bool greater = alpha > reference;");
  CHECK_HAS(header, "function == 5u ? !equal :");
  CHECK_HAS(header, "if (function == 7u)");
  CHECK_LACKS(header, "0.001");
}

REX_TEST_CASE("A vector add writes the components of its write mask", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd, 2, 0b0011)));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = r0 + r1;");
  CHECK_HAS(emitted.text, "r2.xy = v.xy;");
  CHECK_LACKS(emitted.text, "r2.z");
}

REX_TEST_CASE("Operand swizzle, negate and absolute value are applied", "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 0x80 | 3;
  alu.src1_swizzle = AluSwizzle(kW, kZ, kY, kX);
  alu.src1_negate = true;
  alu.src2_swizzle = AluSwizzle(kX, kX, kX, kX);
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = -abs(r3.wzyx) + r1.xxxx;");
}

REX_TEST_CASE("Saturation clamps the stored components only", "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.vector_clamp = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r2.xyzw = saturate(v);");
}

REX_TEST_CASE("The vector operations take their plain forms", "[gpu][shader][hlsl]") {
  struct Case {
    AluVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluVectorOpcode::kMul, "v = r0 * r1;"},
      {AluVectorOpcode::kMax, "v = max(r0, r1);"},
      {AluVectorOpcode::kMin, "v = min(r0, r1);"},
      {AluVectorOpcode::kSeq, "v = float4(r0 == r1);"},
      {AluVectorOpcode::kSgt, "v = float4(r0 > r1);"},
      {AluVectorOpcode::kSge, "v = float4(r0 >= r1);"},
      {AluVectorOpcode::kSne, "v = float4(r0 != r1);"},
      {AluVectorOpcode::kFrc, "v = frac(r0);"},
      {AluVectorOpcode::kTrunc, "v = trunc(r0);"},
      {AluVectorOpcode::kFloor, "v = floor(r0);"},
      {AluVectorOpcode::kMad, "v = r0 * r1 + r2;"},
      {AluVectorOpcode::kCndEq, "v = select(r0 == 0.0, r1, r2);"},
      {AluVectorOpcode::kCndGe, "v = select(r0 >= 0.0, r1, r2);"},
      {AluVectorOpcode::kCndGt, "v = select(r0 > 0.0, r1, r2);"},
      {AluVectorOpcode::kDp4, "v = dot(r0, r1).xxxx;"},
      {AluVectorOpcode::kDp3, "v = dot(r0.xyz, r1.xyz).xxxx;"},
      {AluVectorOpcode::kDp2Add, "v = (dot(r0.xy, r1.xy) + r2.x).xxxx;"},
      {AluVectorOpcode::kMax4, "v = max(max(va.x, va.y), max(va.z, va.w)).xxxx;"},
      {AluVectorOpcode::kDst, "v = float4(1.0, va.y * vb.y, va.z, vb.w);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(VectorOp(test.opcode)));
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, test.expected);
    CHECK_HAS(emitted.text, "float4 v;");
    CHECK_LACKS(emitted.text, "precise");
  }
}

REX_TEST_CASE("The exact vector operations of a pixel shader are host operations never fused",
              "[gpu][shader][hlsl]") {
  struct Case {
    AluVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluVectorOpcode::kAdd, "v = r0 + r1;"},
      {AluVectorOpcode::kMul, "v = rexMul(r0, r1);"},
      {AluVectorOpcode::kMax, "v = rexMax(r0, r1);"},
      {AluVectorOpcode::kMin, "v = rexMin(r0, r1);"},
      {AluVectorOpcode::kDst, "v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);"},
      {AluVectorOpcode::kDp4, "precise float4 p = rexMul(r0, r1);"},
      {AluVectorOpcode::kDp4, "v = (p.x + p.y + p.z + p.w).xxxx;"},
      {AluVectorOpcode::kDp3, "v = (p.x + p.y + p.z).xxxx;"},
      {AluVectorOpcode::kDp2Add, "v = (p.x + p.y + r2.x).xxxx;"},
      {AluVectorOpcode::kMad, "precise float4 m = rexMul(r0, r1);"},
      {AluVectorOpcode::kMad, "v = m + r2;"},
      {AluVectorOpcode::kMax4, "v = rexMaxNum(rexMaxNum(rexMaxNum(va.x, va.y), va.z), va.w).xxxx;"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = EmitExact(One(VectorOp(test.opcode)), Pixel());
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_STATEMENT(emitted.text, "precise float4 v;");
    CHECK_LACKS(emitted.text, "asuint");
  }
}

REX_TEST_CASE("The exact sums and products of a vertex shader are the integer functions",
              "[gpu][shader][hlsl]") {
  struct Case {
    AluVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluVectorOpcode::kAdd, "v = asfloat(rexAddBits(asuint(r0), asuint(r1)));"},
      {AluVectorOpcode::kMul, "v = asfloat(rexMulBits(asuint(r0), asuint(r1)));"},
      {AluVectorOpcode::kMad, "v = asfloat(rexMadBits(asuint(r0), asuint(r1), asuint(r2)));"},
      {AluVectorOpcode::kDp4, "v = asfloat(rexDot4Bits(asuint(r0), asuint(r1))).xxxx;"},
      {AluVectorOpcode::kDp3, "v = asfloat(rexDot3Bits(asuint(r0.xyz), asuint(r1.xyz))).xxxx;"},
      {AluVectorOpcode::kDp2Add,
       "v = asfloat(rexDot2Bits(asuint(r0.xy), asuint(r1.xy), asuint(r2.x))).xxxx;"},
      {AluVectorOpcode::kMax, "v = rexMax(r0, r1);"},
      {AluVectorOpcode::kMin, "v = rexMin(r0, r1);"},
      {AluVectorOpcode::kDst, "v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = EmitExact(One(VectorOp(test.opcode)));
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_STATEMENT(emitted.text, "precise float4 v;");
  }
}

REX_TEST_CASE("The integer functions take the operand modifiers on the float bits",
              "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 0x80 | 3;
  alu.src1_swizzle = AluSwizzle(kW, kZ, kY, kX);
  alu.src1_negate = true;
  alu.src2_negate = true;
  const Emitted emitted = EmitExact(One(alu));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(((asuint(r3.wzyx) & 0x7FFFFFFFu) ^ 0x80000000u), "
                  "(asuint(r1) ^ 0x80000000u)));");
}

REX_TEST_CASE("The exact max4 takes each source component once in component order",
              "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kMax4);
  alu.src1_swizzle = AluSwizzle(kZ, kZ, kX, kZ);
  const Emitted emitted = EmitExact(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 va = r0.zzxz;");
  CHECK_STATEMENT(emitted.text, "v = rexMaxNum(va.z, va.x).xxxx;");
  alu.src1_swizzle = AluSwizzle(kY, kY, kY, kY);
  const Emitted one = EmitExact(One(alu), Pixel());
  REQUIRE(one.ok);
  CHECK_STATEMENT(one.text, "v = va.x.xxxx;");
}

REX_TEST_CASE("The set predicate operations store the predicate and the pushed value",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kSetpGtPush)));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "bool vp = va.w == 0.0 && vb.w > 0.0;");
  CHECK_HAS(emitted.text, "v = (((va.x == 0.0 && vb.x > 0.0) ? -1.0 : va.x) + 1.0).xxxx;");
  CHECK_HAS(emitted.text, "p0 = vp;");
}

REX_TEST_CASE("The maxa operation sets the address register", "[gpu][shader][hlsl]") {
  const Emitted plain = Emit(One(VectorOp(AluVectorOpcode::kMaxA)));
  REQUIRE(plain.ok);
  CHECK_HAS(plain.text, "v = max(va, vb);");
  CHECK_STATEMENT(
      plain.text,
      "a0 = (int)(floor(va.w + 0.5) >= -256.0 ? min(floor(va.w + 0.5), 256.0) : -256.0);");
  const Emitted exact = EmitExact(One(VectorOp(AluVectorOpcode::kMaxA)));
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "v = rexMax(va, vb);");
  CHECK_STATEMENT(exact.text, "a0 = rexAddress(floor(va.w + 0.5));");
}

REX_TEST_CASE("The address register is limited to -256 and 256 and is -256 for a NaN",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_HAS(
      header,
      "int rexAddress(float value)\n{\n    return (int)(value >= -256.0 ? min(value, 256.0) : "
      "-256.0);\n}\n");
  CHECK_LACKS(header, "255.0");
  for (const bool exact : {false, true}) {
    for (const bool pixel : {false, true}) {
      ShaderBindingLayout layout = MakeReferenceLayout();
      layout.exact_arithmetic = exact;
      const Emitted emitted =
          Emit(One(ScalarOp(AluScalarOpcode::kMaxAsf)), pixel ? Pixel() : Fixture{}, layout);
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text,
                      exact ? "a0 = rexAddress(floor(sa));"
                            : "a0 = (int)(floor(sa) >= -256.0 ? min(floor(sa), 256.0) : -256.0);");
      CHECK_LACKS(emitted.text, "255.0");
      CHECK_LACKS(emitted.text, "clamp(");
    }
  }
}

REX_TEST_CASE("A cube operation calls the cube function with the direction",
              "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kCube);
  alu.src1_swizzle = AluSwizzle(kZ, kZ, kX, kY);
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(alu);
  program.AddBody(VectorOp(AluVectorOpcode::kCube, 3));
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = cube(float4((r0.zzxy).zwx, 0.0));");
  CHECK_HAS(emitted.text, "v = cube(float4((r0).zwx, 0.0));");
  CHECK_LACKS(emitted.text, "cubeMapData");
  CHECK_LACKS(emitted.text, "CubeMapData");
  CHECK_LACKS(emitted.text, "REX_MAX_CUBE_MAP_DIRECTIONS");
}

REX_TEST_CASE(
    "The reference header text of the cube function holds the face rule and the doubled major axis",
    "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_LACKS(header, "CubeMapData");
  CHECK_LACKS(header, "REX_MAX_CUBE_MAP_DIRECTIONS");
  CHECK_HAS(header, "float4 cube(float4 value)\n{\n");
  CHECK(InOrder(header, {
                            "if (abs(z) >= abs(x) && abs(z) >= abs(y))",
                            "t = -y;",
                            "s = z < 0.0 ? -x : x;",
                            "major = z;",
                            "face = z < 0.0 ? 5.0 : 4.0;",
                            "else if (abs(y) >= abs(x))",
                            "t = y < 0.0 ? -z : z;",
                            "s = x;",
                            "major = y;",
                            "face = y < 0.0 ? 3.0 : 2.0;",
                            "else",
                            "t = -y;",
                            "s = x < 0.0 ? z : -z;",
                            "major = x;",
                            "face = x < 0.0 ? 1.0 : 0.0;",
                            "float doubled = max(min(2.0 * major, REX_FLT_MAX), -REX_FLT_MAX);",
                            "doubled = abs(major) <= REX_FLT_MAX ? doubled : major;",
                            "doubled = major == 0.0 ? 0.0 : doubled;",
                            "return float4(t, s, doubled, face);",
                        }));
}

REX_TEST_CASE(
    "The reference header text of the cube fetch holds the direction rebuild and the signatures",
    "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  const std::string_view direction_signature =
      "float3 getCubeDirection(float3 texCoord, float3 offset, float2 dimensions)";
  CHECK(InOrder(header, {
                            direction_signature,
                            "float2 st = (texCoord.xy + offset.xy / dimensions - 1.0) * 2.0 - 1.0;",
                            "float face = floor(abs(texCoord.z + offset.z));",
                            "face = face < 6.0 ? face : 0.0;",
                            "uint index = (uint)face;",
                            "float side = (index & 1u) != 0u ? -1.0 : 1.0;",
                            "uint axis = index >> 1u;",
                            "if (axis == 0u)",
                            "return float3(side, -st.y, -side * st.x);",
                            "if (axis == 1u)",
                            "return float3(st.x, side, side * st.y);",
                            "return float3(side * st.x, -st.y, side);",
                        }));
  for (const char* signature :
       {"float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
        "texCoord, float3 offset)",
        "float4 tfetchCubeLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
        "texCoord, float3 offset, float lod)",
        "float4 tfetchCubeBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
        "texCoord, float3 offset, float bias)"}) {
    INFO(signature);
    CHECK_STATEMENT(header, signature);
  }
}

REX_TEST_CASE("A cube fetch passes its offset in texels and in faces", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 3;
  fetch.destination = 1;
  fetch.offset_x = 1;
  fetch.offset_y = -1;
  fetch.offset_z = 2;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetchCubeBias(s0_TextureCubeDescriptorIndex, s0_SamplerDescriptorIndex, "
            "r0.xyz, float3(0.5, -0.5, 1.0), 1.0);");
}

REX_TEST_CASE("A kill discards in place on Direct3D 12 and at the end of the shader on Vulkan",
              "[gpu][shader][hlsl]") {
  const Emitted vector = Emit(One(VectorOp(AluVectorOpcode::kKillGt)), Pixel());
  REQUIRE(vector.ok);
  CHECK(InOrder(vector.text,
                {"#ifdef __spirv__", "bool pixelKilled = false;", "#endif",
                 "bool vk = any(r0 > r1);", "v = (vk ? 1.0 : 0.0).xxxx;", "if (vk)", "{",
                 "#ifdef __spirv__", "pixelKilled = true;", "#else", "discard;", "#endif", "}",
                 "#ifdef __spirv__", "if (pixelKilled)", "{", "discard;", "}", "#endif"}));
  const Emitted scalar = Emit(One(ScalarOp(AluScalarOpcode::kKillsOne)), Pixel());
  REQUIRE(scalar.ok);
  CHECK(InOrder(scalar.text,
                {"#ifdef __spirv__", "bool pixelKilled = false;", "#endif",
                 "bool sk = r1.x == 1.0;", "s = sk ? 1.0 : 0.0;", "if (sk)", "{",
                 "#ifdef __spirv__", "pixelKilled = true;", "#else", "discard;", "#endif", "}",
                 "#ifdef __spirv__", "if (pixelKilled)", "{", "discard;", "}", "#endif"}));
  const Emitted none = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Pixel());
  REQUIRE(none.ok);
  CHECK_LACKS(none.text, "pixelKilled");
  CHECK_LACKS(none.text, "discard;");
}

REX_TEST_CASE("A killed pixel is discarded at an end in the middle of the shader on Vulkan",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(CondExec(5, true, 0, 1, Sequence({false}), true));
  program.Add(CondExec(130, false, 1, 1, Sequence({false})));
  program.AddBody(VectorOp(AluVectorOpcode::kKillNe));
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (BOOL_BIT(5))", "{", "pixelKilled = true;", "#ifdef __spirv__",
                               "if (pixelKilled)", "{", "discard;", "}", "#endif", "return;", "}",
                               "if (!BOOL_BIT(130))", "#ifdef __spirv__", "if (pixelKilled)", "{",
                               "discard;", "}", "#endif"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A kill in a vertex shader computes its result and discards nothing",
              "[gpu][shader][hlsl]") {
  const Emitted vector = Emit(One(VectorOp(AluVectorOpcode::kKillGt)));
  REQUIRE(vector.ok);
  CHECK_STATEMENT(vector.text, "bool vk = any(r0 > r1);");
  CHECK_STATEMENT(vector.text, "v = (vk ? 1.0 : 0.0).xxxx;");
  CHECK_LACKS(vector.text, "if (vk)");
  CHECK_LACKS(vector.text, "discard;");
  CHECK_LACKS(vector.text, "pixelKilled");
  const Emitted scalar = Emit(One(ScalarOp(AluScalarOpcode::kKillsOne)));
  REQUIRE(scalar.ok);
  CHECK_STATEMENT(scalar.text, "bool sk = r1.x == 1.0;");
  CHECK_STATEMENT(scalar.text, "s = sk ? 1.0 : 0.0;");
  CHECK_LACKS(scalar.text, "if (sk)");
  CHECK_LACKS(scalar.text, "discard;");
  CHECK_LACKS(scalar.text, "pixelKilled");
}

REX_TEST_CASE("The scalar operations take their plain forms", "[gpu][shader][hlsl]") {
  struct Case {
    AluScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluScalarOpcode::kAdds, "s = r1.x + r1.y;"},
      {AluScalarOpcode::kSubs, "s = r1.x - r1.y;"},
      {AluScalarOpcode::kAddsPrev, "s = r1.x + ps;"},
      {AluScalarOpcode::kSubsPrev, "s = r1.x - ps;"},
      {AluScalarOpcode::kMuls, "s = r1.x * r1.y;"},
      {AluScalarOpcode::kMulsPrev, "s = r1.x * ps;"},
      {AluScalarOpcode::kMulsPrev2, "s = r1.x * ps;"},
      {AluScalarOpcode::kMaxs, "s = max(r1.x, r1.y);"},
      {AluScalarOpcode::kMins, "s = min(r1.x, r1.y);"},
      {AluScalarOpcode::kSeqs, "s = (r1.x == 0.0) ? 1.0 : 0.0;"},
      {AluScalarOpcode::kSgts, "s = (r1.x > 0.0) ? 1.0 : 0.0;"},
      {AluScalarOpcode::kSges, "s = (r1.x >= 0.0) ? 1.0 : 0.0;"},
      {AluScalarOpcode::kSnes, "s = (r1.x != 0.0) ? 1.0 : 0.0;"},
      {AluScalarOpcode::kFrcs, "s = frac(r1.x);"},
      {AluScalarOpcode::kTruncs, "s = trunc(r1.x);"},
      {AluScalarOpcode::kFloors, "s = floor(r1.x);"},
      {AluScalarOpcode::kExp, "s = exp2(r1.x);"},
      {AluScalarOpcode::kLogc, "s = clamp(log2(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kLog, "s = clamp(log2(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kRcp, "s = clamp(rcp(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kRcpc, "s = clamp(rcp(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kRsq, "s = clamp(rsqrt(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kRsqc, "s = clamp(rsqrt(r1.x), -REX_FLT_MAX, REX_FLT_MAX);"},
      {AluScalarOpcode::kSqrt, "s = sqrt(r1.x);"},
      {AluScalarOpcode::kSin, "s = sin(r1.x);"},
      {AluScalarOpcode::kCos, "s = cos(r1.x);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(ScalarOp(test.opcode)));
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, test.expected);
    CHECK_HAS(emitted.text, "float s;");
    CHECK_HAS(emitted.text, "ps = s;");
  }
}

REX_TEST_CASE("The plain rcpf and rsqf operations give a zero of its sign for an infinity",
              "[gpu][shader][hlsl]") {
  const Emitted rcpf = Emit(One(ScalarOp(AluScalarOpcode::kRcpf)));
  REQUIRE(rcpf.ok);
  CHECK(InOrder(rcpf.text, {"float s;", "float st = rcp(r1.x);",
                            "s = abs(st) > REX_FLT_MAX ? asfloat(asuint(st) & 0x80000000u) : st;",
                            "ps = s;"}));
  CHECK_LACKS(rcpf.text, "clamp(");
  const Emitted rsqf = Emit(One(ScalarOp(AluScalarOpcode::kRsqf)), Pixel());
  REQUIRE(rsqf.ok);
  CHECK(InOrder(rsqf.text, {"float s;", "float st = rsqrt(r1.x);",
                            "s = abs(st) > REX_FLT_MAX ? asfloat(asuint(st) & 0x80000000u) : st;",
                            "ps = s;"}));
  CHECK_LACKS(rsqf.text, "clamp(");
}

REX_TEST_CASE("The exact scalar operations follow the console rules in both stages",
              "[gpu][shader][hlsl]") {
  struct Case {
    AluScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluScalarOpcode::kMaxs, "s = rexMax(r1.x, r1.y);"},
      {AluScalarOpcode::kMins, "s = rexMin(r1.x, r1.y);"},
      {AluScalarOpcode::kExp, "s = rexReduceFloatPrecision(exp2(r1.x));"},
      {AluScalarOpcode::kLogc, "s = rexLogc(r1.x);"},
      {AluScalarOpcode::kLog, "s = rexReduceFloatPrecision(log2(r1.x));"},
      {AluScalarOpcode::kRcpc, "s = rexRcpc(r1.x);"},
      {AluScalarOpcode::kRcpf, "s = rexRcpf(r1.x);"},
      {AluScalarOpcode::kRcp, "s = rexReduceFloatPrecision(1.0 / r1.x);"},
      {AluScalarOpcode::kRsqc, "s = rexRsqc(r1.x);"},
      {AluScalarOpcode::kRsqf, "s = rexRsqf(r1.x);"},
      {AluScalarOpcode::kRsq, "s = rexRsq(r1.x);"},
      {AluScalarOpcode::kSqrt, "s = rexReduceFloatPrecision(sqrt(r1.x));"},
      {AluScalarOpcode::kSin, "s = sin(r1.x);"},
      {AluScalarOpcode::kCos, "s = cos(r1.x);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    for (const bool pixel : {false, true}) {
      const Emitted emitted = EmitExact(One(ScalarOp(test.opcode)), pixel ? Pixel() : Fixture{});
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text, test.expected);
      CHECK_STATEMENT(emitted.text, "precise float s;");
    }
  }
}

REX_TEST_CASE("The exact scalar sums and products are integer functions in a vertex shader only",
              "[gpu][shader][hlsl]") {
  struct Case {
    AluScalarOpcode opcode;
    const char* vertex;
    const char* pixel;
  };
  const Case cases[] = {
      {AluScalarOpcode::kAdds, "s = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));",
       "s = r1.x + r1.y;"},
      {AluScalarOpcode::kSubs,
       "s = asfloat(rexAddBits(asuint(r1.x), (asuint(r1.y) ^ 0x80000000u)));", "s = r1.x - r1.y;"},
      {AluScalarOpcode::kAddsPrev, "s = asfloat(rexAddBits(asuint(r1.x), asuint(ps)));",
       "s = r1.x + ps;"},
      {AluScalarOpcode::kSubsPrev,
       "s = asfloat(rexAddBits(asuint(r1.x), (asuint(ps) ^ 0x80000000u)));", "s = r1.x - ps;"},
      {AluScalarOpcode::kMuls, "s = asfloat(rexMulBits(asuint(r1.x), asuint(r1.y)));",
       "s = rexMul(r1.x, r1.y);"},
      {AluScalarOpcode::kMulsPrev, "s = asfloat(rexMulBits(asuint(r1.x), asuint(ps)));",
       "s = rexMul(r1.x, ps);"},
      {AluScalarOpcode::kMulsPrev2,
       "s = (ps > -REX_FLT_MAX && r1.y > 0.0 && (asuint(r1.y) & 0x7F800000u) != 0u) ? "
       "asfloat(rexMulBits(asuint(r1.x), asuint(ps))) : -REX_FLT_MAX;",
       "s = (ps > -REX_FLT_MAX && r1.y > 0.0 && (asuint(r1.y) & 0x7F800000u) != 0u) ? "
       "rexMul(r1.x, ps) : -REX_FLT_MAX;"},
  };
  for (const Case& test : cases) {
    INFO(test.vertex);
    const Emitted vertex = EmitExact(One(ScalarOp(test.opcode)));
    REQUIRE(vertex.ok);
    CHECK_STATEMENT(vertex.text, test.vertex);
    const Emitted pixel = EmitExact(One(ScalarOp(test.opcode)), Pixel());
    REQUIRE(pixel.ok);
    CHECK_STATEMENT(pixel.text, test.pixel);
  }
}

REX_TEST_CASE(
    "The reference header text of the exact functions holds the multiply, max, reciprocal and "
    "logarithm code",
    "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_HAS(header,
            "select(min(asuint(a) & 0x7F800000u, asuint(b) & 0x7F800000u) == 0u, (T)0.0, a * b)");
  CHECK_LACKS(header, "min(abs(a), abs(b))");
  CHECK_HAS(header, "return (a >= b || (asuint(b) & 0x7FFFFFFFu) > 0x7F800000u) ? a : b;");
  CHECK_LACKS(header, "rsqrt");
  CHECK_HAS(header,
            "float rexRsq(float a)\n{\n\tprecise float root = sqrt(a);\n\tprecise float result = "
            "1.0 / root;\n\treturn rexReduceFloatPrecision(result);\n}\n");
  CHECK_HAS(header,
            "float rexRcpc(float a)\n{\n\tprecise float result = 1.0 / a;\n\treturn "
            "asfloat(rexLimitInfinityBits(rexReduceFloatPrecisionBits(asuint(result))));\n}\n");
  CHECK_HAS(header,
            "float rexRcpf(float a)\n{\n\tprecise float result = 1.0 / a;\n\treturn "
            "asfloat(rexZeroInfinityBits(rexReduceFloatPrecisionBits(asuint(result))));\n}\n");
  CHECK_HAS(header, "return asfloat(rexLimitInfinityBits(asuint(rexRsq(a))));");
  CHECK_HAS(header, "return asfloat(rexZeroInfinityBits(asuint(rexRsq(a))));");
  CHECK_HAS(header,
            "asfloat(rexLimitNegativeInfinityBits(rexReduceFloatPrecisionBits(asuint(log2(a)))))");
}

REX_TEST_CASE("The scalar set predicate operations store the predicate", "[gpu][shader][hlsl]") {
  struct Case {
    AluScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluScalarOpcode::kSetpEq, "bool sp = r1.x == 0.0;"},
      {AluScalarOpcode::kSetpNe, "bool sp = r1.x != 0.0;"},
      {AluScalarOpcode::kSetpGt, "bool sp = r1.x > 0.0;"},
      {AluScalarOpcode::kSetpGe, "bool sp = r1.x >= 0.0;"},
      {AluScalarOpcode::kSetpInv, "s = sp ? 0.0 : ((sa == 0.0) ? 1.0 : sa);"},
      {AluScalarOpcode::kSetpPop, "float st = r1.x - 1.0;"},
      {AluScalarOpcode::kSetpRstr, "s = sp ? 0.0 : sa;"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(ScalarOp(test.opcode)));
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, test.expected);
    CHECK_HAS(emitted.text, "p0 = sp;");
  }
  const Emitted clear = Emit(One(ScalarOp(AluScalarOpcode::kSetpClr)));
  REQUIRE(clear.ok);
  CHECK_HAS(clear.text, "s = REX_FLT_MAX;");
  CHECK_HAS(clear.text, "p0 = false;");
}

REX_TEST_CASE("The scalar maxas operations set the address register", "[gpu][shader][hlsl]") {
  const Emitted rounded = Emit(One(ScalarOp(AluScalarOpcode::kMaxAs)));
  REQUIRE(rounded.ok);
  CHECK_STATEMENT(rounded.text,
                  "a0 = (int)(floor(sa + 0.5) >= -256.0 ? min(floor(sa + 0.5), 256.0) : -256.0);");
  const Emitted floored = Emit(One(ScalarOp(AluScalarOpcode::kMaxAsf)));
  REQUIRE(floored.ok);
  CHECK_STATEMENT(floored.text,
                  "a0 = (int)(floor(sa) >= -256.0 ? min(floor(sa), 256.0) : -256.0);");
  const Emitted exact = EmitExact(One(ScalarOp(AluScalarOpcode::kMaxAs)));
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "a0 = rexAddress(floor(sa + 0.5));");
}

REX_TEST_CASE("A scalar operation with a constant takes the constant as its left operand",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Scale", ConstantRegisterSet::kFloat, 4, 1}};
  Alu alu = ScalarOp(AluScalarOpcode::kMulsc0);
  alu.src3_register = 4;
  alu.src3_temp = false;
  // The temporary register 4 sits in bits 2 to 5 of the swizzle field, and the constant uses W.
  alu.src3_swizzle = (4u << 0) | (((kX - 3) & 3u) << 6);
  const Emitted plain = Emit(One(alu), fixture);
  REQUIRE(plain.ok);
  CHECK_HAS(plain.text, "s = g_Scale.x * r");
  const Emitted exact = EmitExact(One(alu), fixture);
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "s = asfloat(rexMulBits(asuint(g_Scale.x), asuint(r");
  Fixture pixel_fixture = Pixel();
  pixel_fixture.constants = fixture.constants;
  const Emitted pixel = EmitExact(One(alu), pixel_fixture);
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "s = rexMul(g_Scale.x, r");
}

REX_TEST_CASE("Both halves of a paired instruction compute before either is stored",
              "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kMul, 1, 0b1111);
  alu.scalar_opcode = AluScalarOpcode::kAdds;
  alu.scalar_dest = 3;
  alu.scalar_mask = 0b0001;
  alu.src3_register = 1;
  alu.src3_swizzle = ScalarSwizzle(kX, kY);
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  const size_t scalar = emitted.text.find("s = r1.x + r1.y;");
  const size_t vector_store = emitted.text.find("r1.xyzw = v;");
  REQUIRE(scalar != std::string::npos);
  REQUIRE(vector_store != std::string::npos);
  CHECK(scalar < vector_store);
  CHECK_HAS(emitted.text, "r3.x = s;");
  CHECK_HAS(emitted.text, "ps = s;");
}

REX_TEST_CASE("A half that writes nothing is skipped, so register 0 filler reads nothing",
              "[gpu][shader][hlsl]") {
  // The compiler pairs a real scalar operation with a vector max on r0 with an empty mask.
  Alu alu = ScalarOp(AluScalarOpcode::kMuls);
  alu.vector_opcode = AluVectorOpcode::kMax;
  alu.vector_mask = 0;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "s = r1.x * r1.y;");
  CHECK_LACKS(emitted.text, "float4 v;");
  CHECK_LACKS(emitted.text, "v = ");
}

REX_TEST_CASE("A float constant takes the name and the register of the constant table",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 4;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = g_Color + r1;");
  CHECK_HAS(emitted.text,
            "#define g_Color vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + "
            "64, 0x10)");
  CHECK_HAS(emitted.text, "cbuffer VertexShaderConstants : register(b0, space4)");
  CHECK_HAS(emitted.text, "float4 g_Color : packoffset(c4);");
}

REX_TEST_CASE("The pixel stage reads its own constant block", "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"g_Tint", ConstantRegisterSet::kFloat, 2, 1}};
  Alu alu = VectorOp(AluVectorOpcode::kMul);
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
  Alu alu = VectorOp(AluVectorOpcode::kMul);
  alu.src1_register = 12;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = g_Matrix(2) * r1;");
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
    Alu alu = VectorOp(AluVectorOpcode::kMul);
    alu.src1_register = 20;
    alu.src1_temp = false;
    alu.const_0_relative = true;
    alu.const_address_register_relative = true;
    const Emitted emitted = Emit(One(alu), fixture);
    REQUIRE(emitted.ok);
    const std::string_view member = pixel ? "PixelShaderConstants" : "VertexShaderConstants";
    CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0 + 20) * r1;");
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
  Alu alu = VectorOp(AluVectorOpcode::kMul);
  alu.src1_register = 20;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  ShaderBindingLayout layout = MakeReferenceLayout();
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
  layout = MakeReferenceLayout();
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
  Alu relative = VectorOp(AluVectorOpcode::kAdd, 2);
  relative.src1_register = 10;
  relative.src1_temp = false;
  relative.const_0_relative = true;
  relative.const_address_register_relative = true;
  Alu named = VectorOp(AluVectorOpcode::kMul, 3);
  named.src1_register = 4;
  named.src1_temp = false;
  named.src2_register = 12;
  named.src2_temp = false;
  Alu raw = VectorOp(AluVectorOpcode::kAdd, 4);
  raw.src1_register = 30;
  raw.src1_temp = false;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(relative);
  program.AddBody(named);
  program.AddBody(raw);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0 + 10) + r1;");
  CHECK_STATEMENT(emitted.text, "v = g_Color * g_Matrix(2);");
  CHECK_STATEMENT(emitted.text, "v = c30 + r1;");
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
  Alu alu = VectorOp(AluVectorOpcode::kMul);
  alu.src1_register = 231;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = g_Far(1) * r1;");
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
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 10;
  alu.src1_temp = false;
  alu.src2_register = 13;
  alu.src2_temp = false;
  alu.const_0_relative = true;
  alu.const_1_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0 + 10) + rexReadConstantFile(a0 + 13);");
}

REX_TEST_CASE("A loop relative constant indexes with the loop counter", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  Alu alu = VectorOp(AluVectorOpcode::kMul);
  alu.src1_register = 11;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  // Outside any loop the loop address is zero.
  CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(0 + 11) * r1;");
  CHECK_LACKS(emitted.text, "loopAddress");
}

REX_TEST_CASE("A literal from the container is a local constant", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.floats = {{20, {0x3F800000, 0x40000000, 0x40400000, 0x40800000}}};
  Alu alu = VectorOp(AluVectorOpcode::kMul);
  alu.src1_register = 20;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "float4 c20 = asfloat(uint4(0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u));");
  CHECK_HAS(emitted.text, "v = c20 * r1;");
}

REX_TEST_CASE("A pixel literal uses the register the microcode reads", "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.floats = {{256 + 7, {0x3F800000, 0, 0, 0}}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 7;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float4 c7 = asfloat(");
  CHECK_HAS(emitted.text, "v = c7 + r1;");
}

REX_TEST_CASE("A register with no table entry and no literal reads the stage block by index",
              "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 30;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = c30 + r1;");
  CHECK_HAS(emitted.text, "float4 c30 : packoffset(c30);");
  CHECK_HAS(emitted.text,
            "#define c30 vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 480");
}

REX_TEST_CASE("A relative read needs no entry in the constant table", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.floats = {{30, {0x3F800000, 0x40000000, 0x40400000, 0x40800000}}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 30;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  for (const Fixture& test : {Fixture{}, fixture}) {
    const Emitted emitted = Emit(One(alu), test);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0 + 30) + r1;");
    CHECK_LACKS(emitted.text, "#define c30");
    CHECK_LACKS(emitted.text, "packoffset(c30)");
  }
}

REX_TEST_CASE("A relative read at register 0 adds no offset", "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 0;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0) + r1;");
}

REX_TEST_CASE("An instruction predicate wraps the instruction", "[gpu][shader][hlsl]") {
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.predicated = true;
  alu.predicate_condition = true;
  const Emitted taken = Emit(One(alu));
  REQUIRE(taken.ok);
  CHECK_HAS(taken.text, "if (p0)");
  alu.predicate_condition = false;
  const Emitted not_taken = Emit(One(alu));
  REQUIRE(not_taken.ok);
  CHECK_HAS(not_taken.text, "if (!p0)");
}

REX_TEST_CASE("A conditional exec tests its bool constant", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(CondExec(5, true, 0, 1, Sequence({false}), true));
  program.Add(CondExec(130, false, 1, 1, Sequence({false})));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd));
  program.AddBody(VectorOp(AluVectorOpcode::kMul));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "if (BOOL_BIT(5))");
  CHECK_STATEMENT(emitted.text, "if (!BOOL_BIT(130))");
  // An exec that ends the shader ends it inside its condition. The shader goes on past this end,
  // so the end finishes the shader itself.
  CHECK(InOrder(emitted.text, {"if (BOOL_BIT(5))", "{", "r2.xyzw = v;",
                               "oPos.xy += g_HalfPixelOffset * oPos.w;", "return;", "}"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A predicated exec tests the predicate", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(PredExec(true, 0, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (p0)", "{", "r2.xyzw = v;", "}"}));
  // The last end of the program falls out of the body into the epilogue.
  CHECK_LACKS(emitted.text, "return;");
  CHECK_LACKS(emitted.text, "break;");
}

REX_TEST_CASE("A program without jumps is plain statements", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd)));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"r2.xyzw = v;", "oPos.xy += g_HalfPixelOffset * oPos.w;", "}"}));
  CHECK_LACKS(emitted.text, "do");
  CHECK_LACKS(emitted.text, "while");
  CHECK_LACKS(emitted.text, "switch (pc)");
  CHECK_LACKS(emitted.text, "return;");
}

REX_TEST_CASE("A conditional jump over code becomes an if on the opposite test",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Jump(2, false, false, 7, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(7))", "{", "r2.xyzw = v;", "}", "r3.xyzw = v;"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
  CHECK_LACKS(emitted.text, "pc");

  // A jump on the predicate, taken when the predicate is clear.
  Program predicated;
  predicated.Add(Jump(2, false, true, 0, false));
  predicated.Add(Exec(0, 1, Sequence({false})));
  predicated.Add(Exec(1, 1, Sequence({false}), true));
  predicated.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  predicated.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted on_predicate = Emit(predicated);
  REQUIRE(on_predicate.ok);
  CHECK(InOrder(on_predicate.text, {"if (p0)", "{", "r2.xyzw = v;", "}", "r3.xyzw = v;"}));
}

REX_TEST_CASE("A jump that ends a then block and goes to the next instruction does nothing",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Jump(3, false, false, 7, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(3, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(7))", "{", "r2.xyzw = v;", "}", "r3.xyzw = v;"}));
  CHECK_FALSE(HasStatement(emitted.text, "else"));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A then block that ends in a jump over an else block gets an else",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Jump(3, false, false, 7, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(4, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Exec(2, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 4));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(7))", "{", "r2.xyzw = v;", "}", "else", "{",
                               "r3.xyzw = v;", "}", "r4.xyzw = v;"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("An exit jump retargeted at an enclosing merge point is structured",
              "[gpu][shader][hlsl]") {
  // The inner then block jumps to the merge point of the outer diamond.
  Program program;
  program.Add(Jump(7, false, false, 1, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(5, false, false, 2, true));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Jump(9, true, false, 0, false));
  program.Add(Exec(2, 1, Sequence({false})));
  program.Add(Jump(9, true, false, 0, false));
  program.Add(Exec(3, 1, Sequence({false})));
  program.Add(Exec(4, 1, Sequence({false})));
  program.Add(Exec(5, 1, Sequence({false}), true));
  for (u32 i = 0; i < 6; ++i) {
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2 + i));
  }
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(1))", "{", "r2.xyzw = v;", "if (!BOOL_BIT(2))", "{",
                               "r3.xyzw = v;", "}", "else", "{", "r4.xyzw = v;", "}", "}", "else",
                               "{", "r5.xyzw = v;", "r6.xyzw = v;", "}", "r7.xyzw = v;"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("Nested diamonds are structured", "[gpu][shader][hlsl]") {
  // A diamond in the then block and another in the else block of an outer diamond.
  Program program;
  program.Add(Jump(6, false, false, 1, true));
  program.Add(Jump(4, false, false, 2, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(5, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Jump(10, true, false, 0, false));
  program.Add(Jump(9, false, false, 3, true));
  program.Add(Exec(2, 1, Sequence({false})));
  program.Add(Jump(10, true, false, 0, false));
  program.Add(Exec(3, 1, Sequence({false})));
  program.Add(Exec(4, 1, Sequence({false}), true));
  for (u32 i = 0; i < 5; ++i) {
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2 + i));
  }
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "switch (pc)");
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(1))",
                               "{",
                               "if (!BOOL_BIT(2))",
                               "{",
                               "r2.xyzw = v;",
                               "}",
                               "else",
                               "{",
                               "r3.xyzw = v;",
                               "}",
                               "}",
                               "else",
                               "{",
                               "if (!BOOL_BIT(3))",
                               "{",
                               "r4.xyzw = v;",
                               "}",
                               "else",
                               "{",
                               "r5.xyzw = v;",
                               "}",
                               "}",
                               "r6.xyzw = v;"}));
}

REX_TEST_CASE("A jump to the merge point from inside a then block is an early exit",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Jump(4, false, false, 1, true));
  program.Add(Jump(5, false, false, 2, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(5, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Exec(2, 1, Sequence({false}), true));
  for (u32 i = 0; i < 3; ++i) {
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2 + i));
  }
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "switch (pc)");
  CHECK(InOrder(emitted.text, {"if (!BOOL_BIT(1))", "{", "if (!BOOL_BIT(2))", "{", "r2.xyzw = v;",
                               "}", "}", "else", "{", "r3.xyzw = v;", "}", "r4.xyzw = v;"}));
}

REX_TEST_CASE("An end that is not the last instruction finishes the shader itself",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Jump(3, false, false, 1, true));
  program.Add(Exec(0, 1, Sequence({false}), true));
  program.Add(Jump(4, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Exec(2, 1, Sequence({false}), true));
  for (u32 i = 0; i < 3; ++i) {
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2 + i));
  }
  const Emitted vertex = Emit(program);
  REQUIRE(vertex.ok);
  CHECK(InOrder(vertex.text,
                {"if (!BOOL_BIT(1))", "{", "r2.xyzw = v;", "oPos.xy += g_HalfPixelOffset * oPos.w;",
                 "return;", "}", "else", "{", "r3.xyzw = v;", "}", "r4.xyzw = v;",
                 "oPos.xy += g_HalfPixelOffset * oPos.w;"}));
  CHECK_LACKS(vertex.text, "switch (pc)");

  Fixture fixture = Pixel();
  const Emitted pixel = Emit(program, fixture);
  REQUIRE(pixel.ok);
  CHECK(InOrder(pixel.text, {"if (!BOOL_BIT(1))", "{", "r2.xyzw = v;", "rexAlphaTest(oC0.w);",
                             "return;", "}"}));
}

REX_TEST_CASE("A jump backwards has no structured form and runs in the program counter loop",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(0, false, false, 1, true));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"uint pc = 0u;", "while (true)", "switch (pc)", "case 0:",
                               "r2.xyzw = v;", "if (BOOL_BIT(1))", "pc = 0u;", "continue;"}));
}

REX_TEST_CASE("A jump over code that is not an if has no structured form", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(Jump(3, true, false, 0, false));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Exec(2, 1, Sequence({false}), true));
  for (u32 i = 0; i < 3; ++i) {
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2 + i));
  }
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "while (true)");
  CHECK_HAS(emitted.text, "switch (pc)");
  CHECK_HAS(emitted.text, "case 0:");
  CHECK_HAS(emitted.text, "case 3:");
  CHECK_HAS(emitted.text, "pc = 3u;");
  CHECK_HAS(emitted.text, "continue;");
  // An end in the program counter loop leaves the loop.
  CHECK_HAS(emitted.text, "break;");
}

REX_TEST_CASE("A loop is a for over the count of its loop constant", "[gpu][shader][hlsl]") {
  Fixture fixture;
  // Count 4, start 2, step 3, in the bytes of the loop constant from the lowest up.
  fixture.ints = {{8992 + 7 * 4, {0x00030204}}};
  Program program;
  program.Add(LoopStart(7, 3));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(7, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "int4 i7 = int4(4, 2, 3, 0);");
  CHECK(InOrder(emitted.text,
                {"for (uint loopIndex1 = 0u; loopIndex1 < (uint(i7.x) & 0xFFu); ++loopIndex1)", "{",
                 "r2.xyzw = v;", "}", "r3.xyzw = v;"}));
  // Nothing in the body reads the loop address, so the loop declares none.
  CHECK_LACKS(emitted.text, "loopAddress");
  CHECK_LACKS(emitted.text, "loopCount");
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A loop address read gets the start and the step of the loop constant",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  fixture.ints = {{8992 + 7 * 4, {0x00030204}}};
  Alu read = VectorOp(AluVectorOpcode::kAdd, 2);
  read.src1_register = 10;
  read.src1_temp = false;
  read.const_0_relative = true;
  read.const_address_register_relative = false;
  Program program;
  program.Add(LoopStart(7, 3));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(7, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(read);
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text,
                {"{", "int loopBase1 = i7.y & 0xFF;",
                 "for (uint loopIndex1 = 0u; loopIndex1 < (uint(i7.x) & 0xFFu); ++loopIndex1)", "{",
                 "int loopAddress1 = loopBase1 + int(loopIndex1) * i7.z;"}));
  CHECK_HAS(emitted.text, "rexReadConstantFile(loopAddress1 + 10)");
  CHECK_LACKS(emitted.text, "loopAddress.x");
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A repeated loop starts at the loop address of the loop around it",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  fixture.ints = {{8992 + 3 * 4, {0x00010003}}, {8992 + 4 * 4, {0x00010302}}};
  Alu read = VectorOp(AluVectorOpcode::kAdd, 2);
  read.src1_register = 10;
  read.src1_temp = false;
  read.const_0_relative = true;
  read.const_address_register_relative = false;
  Program program;
  program.Add(LoopStart(3, 5));
  program.Add(LoopStart(4, 4, true));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(4, 2));
  program.Add(LoopEnd(3, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(read);
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(InOrder(
      emitted.text,
      {"int loopBase1 = i3.y & 0xFF;",
       "for (uint loopIndex1 = 0u; loopIndex1 < (uint(i3.x) & 0xFFu); ++loopIndex1)",
       "int loopAddress1 = loopBase1 + int(loopIndex1) * i3.z;", "int loopBase2 = loopAddress1;",
       "for (uint loopIndex2 = 0u; loopIndex2 < (uint(i4.x) & 0xFFu); ++loopIndex2)",
       "int loopAddress2 = loopBase2 + int(loopIndex2) * i4.z;", "r2.xyzw = v;"}));
  CHECK_HAS(emitted.text, "rexReadConstantFile(loopAddress2 + 10)");
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A predicated break leaves the loop after the body", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 3 * 4, {0x00010003}}};
  Program program;
  program.Add(LoopStart(3, 3));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(3, 1, true, false));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text,
                {"for (uint loopIndex1 = 0u; loopIndex1 < (uint(i3.x) & 0xFFu); ++loopIndex1)", "{",
                 "r2.xyzw = v;", "if (!p0)", "break;", "}", "r3.xyzw = v;"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A loop inside an if and an if inside a loop are structured", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {0x00000004}}};
  // A loop in the then block of an if.
  Program loop_in_if;
  loop_in_if.Add(Jump(5, false, false, 1, true));
  loop_in_if.Add(LoopStart(7, 4));
  loop_in_if.Add(Exec(0, 1, Sequence({false})));
  loop_in_if.Add(LoopEnd(7, 2));
  loop_in_if.Add(Exec(1, 1, Sequence({false}), true));
  loop_in_if.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  loop_in_if.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted first = Emit(loop_in_if, fixture);
  REQUIRE(first.ok);
  CHECK_LACKS(first.text, "switch (pc)");
  CHECK(InOrder(first.text,
                {"if (!BOOL_BIT(1))", "{",
                 "for (uint loopIndex1 = 0u; loopIndex1 < (uint(i7.x) & 0xFFu); ++loopIndex1)", "{",
                 "r2.xyzw = v;", "}", "}", "r3.xyzw = v;"}));

  // An if in the body of a loop.
  Program if_in_loop;
  if_in_loop.Add(LoopStart(7, 5));
  if_in_loop.Add(Jump(3, false, false, 1, true));
  if_in_loop.Add(Exec(0, 1, Sequence({false})));
  if_in_loop.Add(Exec(1, 1, Sequence({false})));
  if_in_loop.Add(LoopEnd(7, 1));
  if_in_loop.Add(Exec(2, 1, Sequence({false}), true));
  if_in_loop.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  if_in_loop.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  if_in_loop.AddBody(VectorOp(AluVectorOpcode::kAdd, 4));
  const Emitted second = Emit(if_in_loop, fixture);
  REQUIRE(second.ok);
  CHECK_LACKS(second.text, "switch (pc)");
  CHECK(InOrder(
      second.text,
      {"for (uint loopIndex1 = 0u; loopIndex1 < (uint(i7.x) & 0xFFu); ++loopIndex1)", "{",
       "if (!BOOL_BIT(1))", "{", "r2.xyzw = v;", "}", "r3.xyzw = v;", "}", "r4.xyzw = v;"}));
}

REX_TEST_CASE("An end inside a loop finishes the shader itself", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {0x00000004}}};
  Program program;
  program.Add(LoopStart(7, 3));
  program.Add(CondExec(1, true, 0, 1, Sequence({false}), true));
  program.Add(LoopEnd(7, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text,
                {"for (uint loopIndex1 = 0u; loopIndex1 < (uint(i7.x) & 0xFFu); ++loopIndex1)", "{",
                 "if (BOOL_BIT(1))", "{", "r2.xyzw = v;", "oPos.xy += g_HalfPixelOffset * oPos.w;",
                 "return;", "}", "}", "r3.xyzw = v;"}));
}

REX_TEST_CASE("Loops with an address that does not follow the loop run in the program counter loop",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  // Count 4, start 2, step 3, in the bytes of the loop constant from the lowest up.
  fixture.ints = {{8992 + 7 * 4, {0x00030204}}};
  Program program;
  program.Add(LoopStart(7, 4));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(7, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd));
  program.AddBody(VectorOp(AluVectorOpcode::kMul));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "int4 loopAddress = 0;");
  CHECK_HAS(emitted.text, "uint4 loopCount = 0;");
  CHECK_HAS(emitted.text, "int4 i7 = int4(4, 2, 3, 0);");
  CHECK_HAS(emitted.text, "int4 loopConstant = i7;");
  CHECK_HAS(emitted.text, "loopCount = uint4(uint(loopConstant.x) & 0xFFu, loopCount.xyz);");
  CHECK_HAS(emitted.text, "loopAddress = int4(loopConstant.y & 0xFF, loopAddress.xyz);");
  CHECK_HAS(emitted.text, "if (loopCount.x == 0u)");
  CHECK_HAS(emitted.text, "pc = 4u;");
  CHECK_HAS(emitted.text, "uint count = loopCount.x - 1u;");
  CHECK_HAS(emitted.text, "bool breakLoop = count == 0u;");
  CHECK_HAS(emitted.text, "loopAddress.x += loopConstant.z;");
  CHECK_HAS(emitted.text, "pc = 1u;");

  Program repeated;
  repeated.Add(LoopStart(7, 4, true));
  repeated.Add(Exec(0, 1, Sequence({false})));
  repeated.Add(LoopEnd(7, 1, true, false));
  repeated.Add(Exec(1, 1, Sequence({false}), true));
  repeated.AddBody(VectorOp(AluVectorOpcode::kAdd));
  repeated.AddBody(VectorOp(AluVectorOpcode::kMul));
  const Emitted again = Emit(repeated, fixture);
  REQUIRE(again.ok);
  CHECK_HAS(again.text, "loopAddress = int4(loopAddress.x, loopAddress.xyz);");
  CHECK_HAS(again.text, "bool breakLoop = count == 0u || !p0;");
}

REX_TEST_CASE("A loop end with no loop start has no structured form", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {0x00000004}}};
  Program program;
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(7, 0));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 3));
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A loop constant with no literal comes from the layout expression",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(LoopStart(5, 3));
  program.Add(Exec(0, 1, Sequence({false})));
  program.Add(LoopEnd(5, 1));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd));
  program.AddBody(VectorOp(AluVectorOpcode::kMul));
  const Emitted refused = Emit(program);
  CHECK_FALSE(refused.ok);
  CHECK_HAS(refused.error, "loop constant 5 has no literal");
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.loop_constant_expression = "g_LoopConstants[{index}]";
  const Emitted emitted = Emit(program, Fixture{}, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "(uint(g_LoopConstants[5].x) & 0xFFu)");
}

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
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2D(STex_Texture2DDescriptorIndex, STex_SamplerDescriptorIndex, "
            "r0.xy, float2(0.5, -1.0));");
  CHECK_HAS(emitted.text,
            "r2.xyzw = tfetch2D(Mask_Texture2DDescriptorIndex, Mask_SamplerDescriptorIndex, "
            "r0.xy, float2(0.5, -1.0));");
  CHECK_HAS(emitted.text,
            "#define STex_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 0)");
  CHECK_HAS(emitted.text,
            "#define STex_SamplerDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 192)");
  CHECK_HAS(emitted.text,
            "#define Mask_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 12)");
  CHECK_HAS(emitted.text, "uint Mask_SamplerDescriptorIndex : packoffset(c12.w);");
  CHECK_HAS(emitted.text, "REX_SHARED_CONSTANT_MEMBERS");
}

REX_TEST_CASE("A 2D texture fetch passes its offset to the fetch function", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.offset_x = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r0.xy, float2(0.5, 0.0));");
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

REX_TEST_CASE("A 3D and a cube texture fetch use their own tables", "[gpu][shader][hlsl]") {
  TexFetchFields volume;
  volume.dimension = 2;
  volume.destination = 1;
  TexFetchFields cube;
  cube.dimension = 3;
  cube.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(volume);
  program.AddBody(cube);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch3D(s0_Texture3DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xyz, "
            "float3(0.0, 0.0, 0.0), (g_StackedTextureMask & 0x00000001u) != 0u);");
  CHECK_HAS(emitted.text,
            "r2.xyzw = tfetchCube(s0_TextureCubeDescriptorIndex, s0_SamplerDescriptorIndex, "
            "r0.xyz, float3(0.0, 0.0, 0.0));");
  CHECK_HAS(emitted.text, "(g_PushConstants.SharedConstants + 64)");
  CHECK_HAS(emitted.text, "(g_PushConstants.SharedConstants + 128)");
}

REX_TEST_CASE("A 3D fetch passes the stacked texture bit of its fetch constant",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 2;
  fetch.constant = 5;
  fetch.destination = 1;
  fetch.offset_z = 2;
  TexFetchFields weights = fetch;
  weights.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  program.AddBody(weights);
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch3DLod(s5_Texture3DDescriptorIndex, s5_SamplerDescriptorIndex, r0.xyz, "
            "float3(0.0, 0.0, 1.0), (g_StackedTextureMask & 0x00000020u) != 0u, 0.0);");
  CHECK_HAS(
      emitted.text,
      "r2.xyzw = getWeights3D(s5_Texture3DDescriptorIndex, s5_SamplerDescriptorIndex, r0.xyz, "
      "float3(0.0, 0.0, 1.0), (g_StackedTextureMask & 0x00000020u) != 0u);");
}

REX_TEST_CASE("A layout without the stacked texture mask refuses a shader with a 3D fetch",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == HLSLShaderTranslator::kStackedTextureMask;
  });
  TexFetchFields volume;
  volume.dimension = 2;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(volume);
  const Emitted refused = Emit(program, Pixel(), layout);
  CHECK_FALSE(refused.ok);
  CHECK_HAS(refused.error, "the layout has no shared constant g_StackedTextureMask");

  Program flat;
  flat.Add(Exec(0, 1, Sequence({true}), true));
  flat.AddBody(TexFetchFields{});
  CHECK(Emit(flat, Pixel(), layout).ok);
}

REX_TEST_CASE("The 3D fetch of the reference header reads the 2D array heap for a stacked texture",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_STATEMENT(header,
                  "Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, "
                  "space4);");
  CHECK_STATEMENT(header,
                  "return float3(texCoord.xy + offset.xy / dimensions.xy, "
                  "floor(texCoord.z * dimensions.z + offset.z));");
  struct Case {
    const char* signature;
    const char* stacked;
    const char* volume;
  };
  const Case cases[] = {
      {"float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
       "texCoord, float3 offset, bool stacked)",
       "return layers.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)));",
       "return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / "
       "getTexture3DDimensions(texture));"},
      {"float4 tfetch3DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
       "texCoord, float3 offset, bool stacked, float lod)",
       "return layers.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), lod);",
       "return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + "
       "offset / getTexture3DDimensions(texture), lod);"},
      {"float4 tfetch3DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
       "texCoord, float3 offset, bool stacked, float bias)",
       "return layers.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), bias);",
       "return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + "
       "offset / getTexture3DDimensions(texture), bias);"},
  };
  const std::string_view layers =
      "Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];";
  const std::string_view volume =
      "Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];";
  for (const Case& test : cases) {
    INFO(test.signature);
    CHECK(InOrder(header,
                  {test.signature, "if (stacked)", layers, test.stacked, volume, test.volume}));
  }
  const std::string_view weights_signature =
      "float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 "
      "texCoord, float3 offset, bool stacked)";
  const std::string_view stacked_dimensions =
      "dimensions = "
      "getTexture2DArrayDimensions(g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex]);";
  const std::string_view volume_dimensions =
      "dimensions = getTexture3DDimensions(g_Texture3DDescriptorHeap[resourceDescriptorIndex]);";
  CHECK(
      InOrder(header, {weights_signature, "if (stacked)", stacked_dimensions, volume_dimensions}));
}

REX_TEST_CASE("A weights fetch reads the filter weights", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = getWeights2D(s0_Texture2DDescriptorIndex");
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
  CHECK_HAS(emitted.text, "r1.x = tfetch2D(s0_Texture2DDescriptorIndex");
  CHECK_HAS(emitted.text, ").w;");
  CHECK_HAS(emitted.text, "r1.z = 0.0;");
  CHECK_HAS(emitted.text, "r1.w = 1.0;");
  CHECK_LACKS(emitted.text, "r1.y");
}

REX_TEST_CASE("A predicated texture fetch is wrapped in the predicate", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "if (p0)");
}

REX_TEST_CASE("setTexLOD writes the LOD register that a register LOD fetch samples at",
              "[gpu][shader][hlsl]") {
  TexFetchFields set_lod;
  set_lod.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kSetTextureLOD);
  set_lod.source = 2;
  set_lod.source_swizzle = 0b11;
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
  CHECK_HAS(emitted.text, "float tfetchLOD = 0.0;");
  CHECK_HAS(emitted.text, "tfetchLOD = r2.w;");
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.0, 0.0), tfetchLOD);");
}

REX_TEST_CASE("A register LOD fetch without setTexLOD declares and passes the LOD register",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.computed_lod = false;
  fetch.register_lod = true;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  for (const bool pixel : {true, false}) {
    const Emitted emitted = pixel ? Emit(program, Pixel()) : Emit(program);
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, "float tfetchLOD = 0.0;");
    CHECK_HAS(emitted.text,
              "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
              "r0.xy, float2(0.0, 0.0), tfetchLOD);");
  }
}

REX_TEST_CASE("A computed LOD fetch adds the register LOD and the bias as a bias",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_lod = true;
  fetch.lod_bias = -8;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DBias(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.0, 0.0), tfetchLOD + -0.5);");
}

REX_TEST_CASE("A vertex shader fetch with the computed LOD leaves the LOD register out",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_lod = true;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted vertex = Emit(program);
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.0, 0.0), 1.0);");
  CHECK_LACKS(vertex.text, "tfetchLOD");

  const Emitted pixel = Emit(program, Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text,
            "r1.xyzw = tfetch2DBias(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.0, 0.0), tfetchLOD + 1.0);");
}

REX_TEST_CASE("The reference header text of the weights holds the rounding term",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_STATEMENT(header,
                  "float2 weights = frac(texCoord * getTexture2DDimensions(texture) + "
                  "(offset + (1.5 / 1024.0 - 0.5)));");
  CHECK_STATEMENT(
      header, "float3 weights = frac(texCoord * dimensions + (offset + (1.5 / 1024.0 - 0.5)));");
}

REX_TEST_CASE("A usage outside the usage table has no names and refuses the shader",
              "[gpu][shader][hlsl]") {
  std::string_view semantic = "unset";
  std::string_view stem = "unset";
  CHECK(rex::xenos::GetUsageNames(ShaderUsage::kSample, semantic, stem));
  CHECK(semantic == "SAMPLE");
  CHECK(stem == "Sample");
  const auto unknown = static_cast<ShaderUsage>(static_cast<u32>(ShaderUsage::kSample) + 1);
  CHECK_FALSE(rex::xenos::GetUsageNames(unknown, semantic, stem));
  CHECK(semantic.empty());
  CHECK(stem.empty());

  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.interpolators.push_back({unknown, 0, false});
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Fixture{}, layout);
  CHECK_FALSE(emitted.ok);
  CHECK(emitted.error == "the usage 14 of an interpolator of the layout is not a known usage");
}

REX_TEST_CASE("A fetch without a register LOD or bias keeps the plain sample",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex");
  CHECK_LACKS(emitted.text, "tfetchLOD");
}

REX_TEST_CASE("A vertex shader fetch samples at an explicit LOD", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.0, 0.0), 1.0);");
}

REX_TEST_CASE("A 1D texture fetch reads the 2D table at y zero", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 0;
  fetch.destination = 1;
  fetch.source_swizzle = 0b11;
  fetch.offset_x = 1;
  TexFetchFields weights = fetch;
  weights.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  program.AddBody(weights);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "float2(r0.w, 0.0), float2(0.5, 0.0));");
  CHECK_HAS(emitted.text,
            "r2.xyzw = float4(getWeights2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "float2(r0.w, 0.0), float2(0.5, 0.0)).x, 0.0, 0.0, 0.0);");
}

REX_TEST_CASE("A vertex fetch reads the host input the layout names for its usage",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  // The vertex fetch is the first instruction after one control flow pair.
  fixture.elements = {{ShaderUsage::kTexCoord, 1, 1}};
  VtxFetchFields fetch;
  fetch.destination = 3;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  const ShaderBindingLayout layout = MakeReferenceLayout();
  const auto* binding = layout.FindVertexInput(0, ShaderUsage::kTexCoord, 1);
  REQUIRE(binding != nullptr);
  CHECK_HAS(emitted.text, "[[vk::location(" + std::to_string(binding->location) +
                              ")]] in float4 iTexCoord1 : TEXCOORD1");
  CHECK_HAS(emitted.text, "r3.xyzw = iTexCoord1;");
}

REX_TEST_CASE("A shader override replaces the vertex input for one hash only",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);

  fixture.microcode = program.Words();
  const Built built = Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());

  ShaderBindingLayout layout = MakeReferenceLayout();
  rex::xenos::VertexInputOverride override_entry;
  override_entry.shader_hash = container->GetHash();
  rex::xenos::VertexInputBinding input;
  input.usage = ShaderUsage::kPosition;
  input.usage_index = 0;
  input.format = rex::xenos::VertexFormat::k_8_8_8_8;
  input.is_integer = true;
  input.location = 21;
  input.wrapper = "decodePosition({value}, {index})";
  override_entry.inputs.push_back(input);
  layout.vertex_input_overrides.push_back(override_entry);

  const Emitted overridden = Emit(program, fixture, layout);
  REQUIRE(overridden.ok);
  CHECK_HAS(overridden.text, "[[vk::location(21)]] in uint4 iPosition0 : POSITION0");
  CHECK_HAS(overridden.text, "r1.xyzw = decodePosition(((float4)iPosition0), 0);");

  // Another shader keeps the table entry.
  Program other = program;
  other.AddBody(VectorOp(AluVectorOpcode::kAdd));
  const Emitted table = Emit(other, fixture, layout);
  REQUIRE(table.ok);
  CHECK_HAS(table.text, "in float4 iPosition0 : POSITION0");
  CHECK_LACKS(table.text, "decodePosition");
}

namespace {

/** Emits a vertex shader with one fetch of the normal and the layout entry for it. */
Emitted EmitVertexElement(const rex::xenos::VertexInputBinding& element, VtxFetchFields fetch) {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kNormal, 0, 1}};
  ShaderBindingLayout layout = MakeReferenceLayout();
  for (auto& input : layout.vertex_inputs) {
    if (input.usage == ShaderUsage::kNormal) {
      const u32 location = input.location;
      input = element;
      input.usage = ShaderUsage::kNormal;
      input.usage_index = 0;
      input.location = location;
    }
  }
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return Emit(program, fixture, layout);
}

rex::xenos::VertexInputBinding MakeElement(
    rex::xenos::VertexFormat format, bool is_signed, bool is_integer, std::string swizzle = "xyzw",
    rex::xenos::Endian128 endian = rex::xenos::Endian128::k8in32) {
  rex::xenos::VertexInputBinding element;
  element.format = format;
  element.is_signed = is_signed;
  element.is_integer = is_integer;
  element.swizzle = std::move(swizzle);
  element.endian = endian;
  return element;
}

}  // namespace

REX_TEST_CASE("A float element is read as it is", "[gpu][shader][hlsl]") {
  const Emitted emitted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_32_32_32_FLOAT, false, false, "xyz1"), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in float3 iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text, "const float3 element1 = iNormal0;");
  CHECK_HAS(emitted.text, "r1.xyzw = float4(element1.x, element1.y, element1.z, 1.0);");
}

REX_TEST_CASE("An integer element is converted to float by value", "[gpu][shader][hlsl]") {
  const Emitted unsigned_integer =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_8_8_8_8, false, true), {});
  REQUIRE(unsigned_integer.ok);
  CHECK_HAS(unsigned_integer.text, "in uint4 iNormal0 : NORMAL0");
  CHECK_HAS(unsigned_integer.text, "r1.xyzw = ((float4)iNormal0);");

  const Emitted signed_integer =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16_16_16, true, true), {});
  REQUIRE(signed_integer.ok);
  CHECK_HAS(signed_integer.text, "in int4 iNormal0 : NORMAL0");
  CHECK_HAS(signed_integer.text, "r1.xyzw = ((float4)iNormal0);");
}

namespace {

std::string FloatBits(rex::f32 value) {
  return std::format("asfloat(0x{:08X}u)", std::bit_cast<u32>(value));
}

/** The 32 bits written as eight hexadecimal digits after a marker of the text. */
u32 HexAfter(const std::string& text, std::string_view marker) {
  const size_t at = text.find(marker);
  REQUIRE(at != std::string::npos);
  return static_cast<u32>(std::stoul(text.substr(at + marker.size(), 8), nullptr, 16));
}

/** The text from the conversion function of the fetch at address 1 to the entry point. */
std::string ElementFunction(const std::string& text) {
  const size_t begin = text.find(" rexVertexElement1(");
  const size_t end = text.find("void main(");
  REQUIRE(begin != std::string::npos);
  REQUIRE(end != std::string::npos);
  REQUIRE(begin < end);
  return text.substr(begin, end - begin);
}

}  // namespace

REX_TEST_CASE("An unsigned normalized element is read as integers and divided by its largest value",
              "[gpu][shader][hlsl]") {
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_8_8_8_8, false, false), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in uint4 iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text, "r1.xyzw = rexVertexElement1(iNormal0);");
  CHECK_HAS(emitted.text,
            "float4 rexVertexElement1(uint4 input)\n{\n\tuint4 raw = (uint4)input;\n\tfloat x;\n");
  const rex::gpu::fetch::NormConstants constants = rex::gpu::fetch::GetNormConstants(8);
  REQUIRE(constants.rest_mask == 0);
  CHECK_HAS(emitted.text,
            std::format("\t{{\n\t\tuint magnitude = raw.y;\n\t\tfloat value = (float)magnitude;\n"
                        "\t\tvalue = magnitude >= 255u ? 1.0 : value * {};\n\t\ty = value;\n\t}}\n",
                        FloatBits(constants.scale)));
  CHECK_HAS(emitted.text, "\treturn float4(x, y, z, w);\n}\n");
}

REX_TEST_CASE("A signed normalized element follows one rule for both signed fraction modes",
              "[gpu][shader][hlsl]") {
  const auto element = MakeElement(rex::xenos::VertexFormat::k_16_16_16_16, true, false);
  const Emitted emitted = EmitVertexElement(element, {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in int4 iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text, "r1.xyzw = rexVertexElement1(iNormal0);");
  CHECK_HAS(emitted.text, "\t\tuint magnitude = (int)raw.x < 0 ? 0u - raw.x : raw.x;\n");
  CHECK_HAS(emitted.text, "\t\tx = (int)raw.x < 0 ? -value : value;\n");

  VtxFetchFields no_zero;
  no_zero.signed_rf_mode = 1;
  const Emitted other = EmitVertexElement(element, no_zero);
  REQUIRE(other.ok);
  CHECK(ElementFunction(emitted.text) == ElementFunction(other.text));

  const rex::gpu::fetch::NormConstants constants = rex::gpu::fetch::GetNormConstants(15);
  REQUIRE(constants.rest_mask != 0);
  CHECK_HAS(emitted.text,
            std::format(
                "\t\tvalue = magnitude >= 32767u ? 1.0 : value * {} + asfloat(asuint(value) "
                "& 0x{:08X}u) * {};\n",
                FloatBits(constants.scale), constants.rest_mask, FloatBits(constants.rest_scale)));
}

REX_TEST_CASE(
    "The emitted constants of a signed 16 bit fraction give the console value of every "
    "input",
    "[gpu][shader][hlsl]") {
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16_16_16, true, false), {});
  REQUIRE(emitted.ok);
  const std::string_view max_marker = "value = magnitude >= ";
  const size_t max_at = emitted.text.find(max_marker);
  REQUIRE(max_at != std::string::npos);
  const u32 largest =
      static_cast<u32>(std::stoul(emitted.text.substr(max_at + max_marker.size(), 10)));
  const rex::f32 scale =
      std::bit_cast<rex::f32>(HexAfter(emitted.text, "? 1.0 : value * asfloat(0x"));
  const u32 rest_mask = HexAfter(emitted.text, "asuint(value) & 0x");
  const rex::f32 rest_scale = std::bit_cast<rex::f32>(HexAfter(emitted.text, "u) * asfloat(0x"));

  u32 differences = 0;
  for (u32 word = 0; word < 0x10000; ++word) {
    const u32 raw = static_cast<u32>(static_cast<rex::i32>(static_cast<rex::i16>(word)));
    const bool is_negative = static_cast<rex::i32>(raw) < 0;
    const u32 magnitude = is_negative ? 0u - raw : raw;
    rex::f32 value = static_cast<rex::f32>(magnitude);
    value = magnitude >= largest
                ? 1.0f
                : value * scale +
                      std::bit_cast<rex::f32>(std::bit_cast<u32>(value) & rest_mask) * rest_scale;
    value = is_negative ? -value : value;
    const rex::f32 expected = rex::gpu::fetch::FixedToFloat(raw, 16, true, true);
    differences += std::bit_cast<u32>(value) != std::bit_cast<u32>(expected) ? 1 : 0;
  }
  CHECK(differences == 0);
}

REX_TEST_CASE("A 32 bit element loses the bits a float cannot hold by truncation",
              "[gpu][shader][hlsl]") {
  const Emitted integer =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_32_32_32_32, true, true), {});
  REQUIRE(integer.ok);
  CHECK_HAS(integer.text, "in int4 iNormal0 : NORMAL0");
  CHECK_HAS(integer.text,
            "\t\tuint magnitude = (int)raw.w < 0 ? 0u - raw.w : raw.w;\n"
            "\t\tfloat value = (float)(magnitude & ~(magnitude >> 24u));\n"
            "\t\tw = (int)raw.w < 0 ? -value : value;\n");

  const Emitted normalized =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_32_32_32_32, true, false), {});
  REQUIRE(normalized.ok);
  CHECK_HAS(normalized.text,
            "\t\tvalue = magnitude >= 0x7FFFFFFFu ? 1.0 : value * asfloat(0x30000000u);\n");

  const Emitted single =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_32, false, true, "x001"), {});
  REQUIRE(single.ok);
  CHECK_HAS(single.text,
            "float rexVertexElement1(uint input)\n{\n\tuint raw = (uint)input;\n\tfloat x;\n\t{\n"
            "\t\tuint magnitude = raw;\n");
  CHECK_HAS(single.text, "\treturn x;\n}\n");
  CHECK_HAS(single.text, "const float element1 = rexVertexElement1(iNormal0);");
}

REX_TEST_CASE("The exponent adjust of a 32 bit float element adds to the exponent field",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.exp_adjust = -3;
  const Emitted emitted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_32_32_FLOAT, false, false, "xy01"), fetch);
  REQUIRE(emitted.ok);
  std::string steps;
  rex::gpu::HLSLShaderTranslator::ALUCodeEmitter emitter(steps);
  const std::string x(rex::gpu::fetch::EmitVertexExponentBias(emitter, "raw.x", -3));
  const std::string y(rex::gpu::fetch::EmitVertexExponentBias(emitter, "raw.y", -3));
  CHECK_HAS(emitted.text,
            std::format("float2 rexVertexElement1(float2 input)\n{{\n\tuint2 raw = asuint(input);\n"
                        "{}\treturn asfloat(uint2({}, {}));\n}}\n",
                        steps, x, y));
  CHECK_HAS(emitted.text, "const float2 element1 = rexVertexElement1(iNormal0);");

  rex::gpu::fetch::HostCodeEmitter host;
  CHECK(rex::gpu::fetch::EmitVertexExponentBias(host, 0x3F800000u, -3) == 0x3E000000u);
  CHECK(rex::gpu::fetch::EmitVertexExponentBias(host, 0x00800000u, -3) == 0x00000000u);
  CHECK(rex::gpu::fetch::EmitVertexExponentBias(host, 0x7F000000u, 3) == 0x7F000000u);
  CHECK(rex::gpu::fetch::EmitVertexExponentBias(host, 0x7F800000u, -3) == 0x7F800000u);
}

REX_TEST_CASE("The exponent adjust of a fixed point element multiplies the converted value",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.exp_adjust = 2;
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16, true, false, "xy01"), fetch);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float2 rexVertexElement1(int2 input)\n{\n\tuint2 raw = (uint2)input;\n");
  CHECK_HAS(emitted.text, "\tx *= asfloat(0x40800000u);\n");
  CHECK_HAS(emitted.text, "\ty *= asfloat(0x40800000u);\n");
  CHECK_HAS(emitted.text, "\treturn float2(x, y);\n}\n");
}

REX_TEST_CASE("The exponent adjust applies after the conversion of an integer",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.exp_adjust = -3;
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_8_8_8_8, false, true), fetch);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = (((float4)iNormal0) * 1.250000000e-01);");
}

REX_TEST_CASE("A two component float element fetched into xyzw reads x, y, 0, 1",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_32_32_FLOAT, false, false, "xy01"), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in float2 iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text, "r1.xyzw = float4(element1.x, element1.y, 0.0, 1.0);");
}

REX_TEST_CASE("An 8in16 element trades x with y and z with w and keeps the constants",
              "[gpu][shader][hlsl]") {
  const Emitted four = EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16_16_16, false,
                                                     true, "xyzw", rex::xenos::Endian128::k8in16),
                                         {});
  REQUIRE(four.ok);
  CHECK_HAS(four.text, "r1.xyzw = float4(element1.y, element1.x, element1.w, element1.z);");

  const Emitted two = EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16, false, true,
                                                    "xy01", rex::xenos::Endian128::k8in16),
                                        {});
  REQUIRE(two.ok);
  CHECK_HAS(two.text, "r1.xyzw = float4(element1.y, element1.x, 0.0, 1.0);");
}

REX_TEST_CASE("An 8in16 element with components that are not 16 bit is refused",
              "[gpu][shader][hlsl]") {
  for (const rex::xenos::VertexFormat format :
       {rex::xenos::VertexFormat::k_8_8_8_8, rex::xenos::VertexFormat::k_2_10_10_10,
        rex::xenos::VertexFormat::k_32_32_32_32, rex::xenos::VertexFormat::k_32_32_32_32_FLOAT}) {
    const bool is_float = format == rex::xenos::VertexFormat::k_32_32_32_32_FLOAT;
    const Emitted emitted = EmitVertexElement(
        MakeElement(format, false, !is_float, "xyzw", rex::xenos::Endian128::k8in16), {});
    CHECK_FALSE(emitted.ok);
    CHECK_HAS(emitted.error, "the endian 8in16 takes a format with 16 bit components");
    CHECK_HAS(emitted.error, rex::xenos::GetVertexFormatName(format));
  }
  const Emitted half =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT, false, false,
                                    "xyzw", rex::xenos::Endian128::k8in16),
                        {});
  CHECK(half.ok);
}

REX_TEST_CASE("The destination swizzle of the fetch applies after the element swizzle",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.destination_swizzle = FetchSwizzle(1, 0, 4, 5);
  const Emitted emitted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_32_32_FLOAT, false, false, "xy01"), fetch);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float4(element1.x, element1.y, 0.0, 1.0).yx;");
}

namespace {

/**
 * Counts the inputs of one fixed point component whose value by the constants of the emitted
 * conversion differs from fetch::FixedToFloat.
 *
 * @param text The emitted file.
 * @param component The letter of the component.
 * @param width The bits of the component with its sign.
 * @param is_signed The component is signed.
 */
u32 CountNormalizedDifferences(const std::string& text, char component, u32 width, bool is_signed) {
  const size_t begin = text.find(std::format("\tfloat {};\n\t{{\n", component));
  REQUIRE(begin != std::string::npos);
  const size_t end = text.find("\t}\n", begin);
  REQUIRE(end != std::string::npos);
  const std::string block = text.substr(begin, end - begin);
  const std::string_view max_marker = "value = magnitude >= ";
  const size_t max_at = block.find(max_marker);
  REQUIRE(max_at != std::string::npos);
  const u32 largest = static_cast<u32>(std::stoul(block.substr(max_at + max_marker.size(), 10)));
  const rex::f32 scale = std::bit_cast<rex::f32>(HexAfter(block, "? 1.0 : value * asfloat(0x"));
  const bool has_rest = Has(block, "asuint(value) & 0x");
  const u32 rest_mask = has_rest ? HexAfter(block, "asuint(value) & 0x") : 0;
  const rex::f32 rest_scale =
      has_rest ? std::bit_cast<rex::f32>(HexAfter(block, "u) * asfloat(0x")) : 0.0f;

  u32 differences = 0;
  for (u32 field = 0; field < (u32{1} << width); ++field) {
    const u32 raw =
        is_signed ? static_cast<u32>(static_cast<rex::i32>(field << (32 - width)) >> (32 - width))
                  : field;
    const bool is_negative = is_signed && static_cast<rex::i32>(raw) < 0;
    const u32 magnitude = is_negative ? 0u - raw : raw;
    rex::f32 value = static_cast<rex::f32>(magnitude);
    value = magnitude >= largest
                ? 1.0f
                : value * scale +
                      std::bit_cast<rex::f32>(std::bit_cast<u32>(value) & rest_mask) * rest_scale;
    value = is_negative ? -value : value;
    const rex::f32 expected = rex::gpu::fetch::FixedToFloat(raw, width, is_signed, true);
    differences += std::bit_cast<u32>(value) != std::bit_cast<u32>(expected) ? 1 : 0;
  }
  return differences;
}

}  // namespace

REX_TEST_CASE("A packed signed element arrives as one word and is taken apart with sign extension",
              "[gpu][shader][hlsl]") {
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_10_11_11, true, false, "xyz1"), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in uint iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text,
            "float3 rexVertexElement1(uint input)\n{\n\tuint3 raw = uint3((uint)((int)(input << "
            "21u) >> 21), (uint)((int)(input << 10u) >> 21), (uint)((int)(input << 0u) >> 22));\n");
  CHECK_HAS(emitted.text, "\treturn float3(x, y, z);\n}\n");
  CHECK_HAS(emitted.text, "const float3 element1 = rexVertexElement1(iNormal0);");
  CHECK_HAS(emitted.text, "r1.xyzw = float4(element1.x, element1.y, element1.z, 1.0);");
  CHECK(CountNormalizedDifferences(emitted.text, 'x', 11, true) == 0);
  CHECK(CountNormalizedDifferences(emitted.text, 'y', 11, true) == 0);
  CHECK(CountNormalizedDifferences(emitted.text, 'z', 10, true) == 0);

  const Emitted four =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_2_10_10_10, true, false), {});
  REQUIRE(four.ok);
  CHECK_HAS(four.text, "in uint iNormal0 : NORMAL0");
  CHECK_HAS(four.text,
            "\tuint4 raw = uint4((uint)((int)(input << 22u) >> 22), (uint)((int)(input << 12u) >> "
            "22), (uint)((int)(input << 2u) >> 22), (uint)((int)(input << 0u) >> 30));\n");
  CHECK(CountNormalizedDifferences(four.text, 'x', 10, true) == 0);
  CHECK(CountNormalizedDifferences(four.text, 'w', 2, true) == 0);
}

REX_TEST_CASE("A packed unsigned element is taken apart with masks", "[gpu][shader][hlsl]") {
  const Emitted normalized = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_11_11_10, false, false, "xyz1"), {});
  REQUIRE(normalized.ok);
  CHECK_HAS(normalized.text, "in uint iNormal0 : NORMAL0");
  CHECK_HAS(normalized.text,
            "\tuint3 raw = uint3((input >> 0u) & 0x000003FFu, (input >> 10u) & 0x000007FFu, "
            "(input >> 21u) & 0x000007FFu);\n");
  CHECK(CountNormalizedDifferences(normalized.text, 'x', 10, false) == 0);
  CHECK(CountNormalizedDifferences(normalized.text, 'y', 11, false) == 0);

  const Emitted integer =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_11_11_10, false, true, "xyz1"), {});
  REQUIRE(integer.ok);
  CHECK_HAS(integer.text,
            "\t\tuint magnitude = raw.z;\n\t\tfloat value = (float)magnitude;\n"
            "\t\tz = value;\n");

  const Emitted unpacked =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_2_10_10_10, false, false), {});
  REQUIRE(unpacked.ok);
  CHECK_HAS(unpacked.text, "in uint4 iNormal0 : NORMAL0");
  CHECK_HAS(unpacked.text, "\tuint4 raw = (uint4)input;\n");
  CHECK(CountNormalizedDifferences(unpacked.text, 'z', 10, false) == 0);
  CHECK(CountNormalizedDifferences(unpacked.text, 'w', 2, false) == 0);
}

REX_TEST_CASE("An unsigned 32 bit fraction is divided by its largest value",
              "[gpu][shader][hlsl]") {
  const Emitted emitted =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_32, false, false, "x001"), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in uint iNormal0 : NORMAL0");
  CHECK_HAS(
      emitted.text,
      "\t\tuint magnitude = raw;\n\t\tfloat value = (float)(magnitude & ~(magnitude >> 24u));\n"
      "\t\tvalue = magnitude >= 0xFFFFFFFFu ? 1.0 : value * asfloat(0x2F800000u);\n");
}

REX_TEST_CASE("A 16 bit float element arrives as its bits and is read with the extended range",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_16_16_FLOAT, false, false, "xy01"), {});
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in uint2 iNormal0 : NORMAL0");
  CHECK_HAS(emitted.text,
            "float2 rexVertexElement1(uint2 input)\n{\n"
            "\tuint2 raw = uint2(rexFloat16DecodeBits(input.x), rexFloat16DecodeBits(input.y));\n"
            "\treturn asfloat(uint2(raw.x, raw.y));\n}\n");
  CHECK_LACKS(emitted.text, "f16tof32");
  CHECK_HAS(emitted.text, "const float2 element1 = rexVertexElement1(iNormal0);");

  VtxFetchFields fetch;
  fetch.exp_adjust = 1;
  const Emitted adjusted = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT, false, false), fetch);
  REQUIRE(adjusted.ok);
  CHECK_HAS(adjusted.text, "in uint4 iNormal0 : NORMAL0");
  CHECK_HAS(adjusted.text,
            "\tuint4 raw = rexFloat16DecodeBits(input);\n\tuint t0 = raw.x >> 0x00000017u;\n");
  CHECK_HAS(adjusted.text, "\tuint t1 = t0 & 0x000000FFu;\n\tuint t2 = t1 + 0x00000001u;\n");
  CHECK_LACKS(adjusted.text, "f16tof32");
  CHECK_HAS(adjusted.text, "r1.xyzw = rexVertexElement1(iNormal0);");
}

REX_TEST_CASE(
    "The alpha test is added to a pixel shader that writes color 0 and to no other shader",
    "[gpu][shader][hlsl]") {
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
  colour.export_data = true;
  const Emitted with_test = Emit(One(colour), Pixel());
  REQUIRE(with_test.ok);
  CHECK_HAS(with_test.text, "rexAlphaTest(oC0.w);");
  CHECK_LACKS(with_test.text, "g_SpecConstants");

  const Emitted vertex = Emit(One(VectorOp(AluVectorOpcode::kAdd)));
  REQUIRE(vertex.ok);
  CHECK_LACKS(vertex.text, "rexAlphaTest");
}

REX_TEST_CASE("A vertex fetch with no vertex element is refused", "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program);
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "has no vertex element");
}

REX_TEST_CASE("A vertex element the layout lacks is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kFog, 0, 1}};
  VtxFetchFields fetch;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture);
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "the layout has no vertex input for Fog0");
}

REX_TEST_CASE("A pixel shader reads its interpolators into their registers",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.pixel_position_register = 3;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 2, 0}, {ShaderUsage::kColor, 0, 1}};
  Program program;
  program.Add(Exec(0, 1, Sequence({false}), true));
  Alu alu = VectorOp(AluVectorOpcode::kAdd, 3);
  program.AddBody(alu);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "in float4 iTexCoord2 : TEXCOORD2");
  CHECK_HAS(emitted.text, "in centroid float4 iColor0 : COLOR0");
  CHECK_HAS(emitted.text, "float4 r0 = iTexCoord2;");
  CHECK_HAS(emitted.text, "float4 r1 = iColor0;");
  CHECK_HAS(emitted.text,
            "float4 r3 = float4((iPos.xy - 0.5) * float2(iFace ? 1.0 : -1.0, 1.0), 0.0, 0.0);");
  CHECK_HAS(emitted.text, "in bool iFace : SV_IsFrontFace");
  CHECK_HAS(emitted.text, "in uint iFace : SV_IsFrontFace");
}

namespace {

/** The semantics of the parameters of main that go the given way, in declaration order. */
std::vector<std::string> Semantics(const std::string& text, std::string_view direction) {
  const size_t begin = text.find("void main(");
  REQUIRE(begin != std::string::npos);
  const size_t end = text.find(")\n{", begin);
  REQUIRE(end != std::string::npos);
  const std::string way = " " + std::string(direction) + " ";
  std::vector<std::string> semantics;
  size_t line_start = text.find('\n', begin) + 1;
  while (line_start < end) {
    const size_t line_end = text.find('\n', line_start);
    std::string line = text.substr(line_start, line_end - line_start);
    line_start = line_end + 1;
    std::replace(line.begin(), line.end(), '\t', ' ');
    const size_t colon = line.find(" : ");
    if (line.empty() || line.front() == '#' || colon == std::string::npos ||
        line.find(way) == std::string::npos) {
      continue;
    }
    std::string semantic = line.substr(colon + 3);
    if (!semantic.empty() && semantic.back() == ',') {
      semantic.pop_back();
    }
    semantics.push_back(semantic);
  }
  return semantics;
}

}  // namespace

REX_TEST_CASE("The pixel shader inputs equal the vertex shader outputs in order",
              "[gpu][shader][hlsl]") {
  Alu position = VectorOp(AluVectorOpcode::kAdd, kExportPosition);
  position.export_data = true;
  const Emitted vertex = Emit(One(position));
  const Emitted pixel = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Pixel());
  REQUIRE(vertex.ok);
  REQUIRE(pixel.ok);
  const std::vector<std::string> outputs = Semantics(vertex.text, "out");
  std::vector<std::string> inputs = Semantics(pixel.text, "in");
  std::erase(inputs, "SV_IsFrontFace");
  CHECK(outputs.size() == MakeReferenceLayout().interpolators.size() + 1);
  CHECK(inputs == outputs);
}

REX_TEST_CASE("The front face input is the last input of a pixel shader", "[gpu][shader][hlsl]") {
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
  colour.export_data = true;
  const Emitted pixel = Emit(One(colour), Pixel());
  REQUIRE(pixel.ok);
  std::vector<std::string> inputs = Semantics(pixel.text, "in");
  // The SPIR-V and the Direct3D form of the input are two lines of one parameter.
  inputs.erase(std::unique(inputs.begin(), inputs.end()), inputs.end());
  REQUIRE(inputs.size() > 2);
  CHECK(inputs.front() == "SV_Position");
  CHECK(inputs.back() == "SV_IsFrontFace");
  CHECK(std::ranges::count(inputs, "SV_IsFrontFace") == 1);
  const size_t face = pixel.text.find("iFace : SV_IsFrontFace");
  const size_t target = pixel.text.find("out float4 oC0 : SV_Target0");
  REQUIRE(face != std::string::npos);
  REQUIRE(target != std::string::npos);
  CHECK(face < target);
}

REX_TEST_CASE("A pixel shader writes the colour outputs of its output mask and the depth",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.pixel_outputs = kPixelOutputColor0 | kPixelOutputColor2 | kPixelOutputDepth;
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
  colour.export_data = true;
  Alu depth = VectorOp(AluVectorOpcode::kAdd, kExportDepth, 0b0001);
  depth.export_data = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(colour);
  program.AddBody(depth);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "out float4 oC0 : SV_Target0");
  CHECK_HAS(emitted.text, "out float4 oC2 : SV_Target2");
  CHECK_LACKS(emitted.text, "oC1");
  CHECK_HAS(emitted.text, "out float oDepth : SV_Depth");
  CHECK_HAS(emitted.text, "oC0.xyzw = v;");
  CHECK_HAS(emitted.text, "oDepth = v.x;");
  CHECK_HAS(emitted.text, "rexAlphaTest(oC0.w);");
}

REX_TEST_CASE("A layout without the half pixel offset constant refuses a vertex shader",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == HLSLShaderTranslator::kHalfPixelOffset;
  });

  const Emitted vertex = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Fixture{}, layout);
  CHECK_FALSE(vertex.ok);
  CHECK_HAS(vertex.error, "the layout has no shared constant g_HalfPixelOffset");

  layout.half_pixel_offset = false;
  CHECK(Emit(One(VectorOp(AluVectorOpcode::kAdd)), Fixture{}, layout).ok);
}

REX_TEST_CASE("The layout can turn the alpha test off", "[gpu][shader][hlsl]") {
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
  colour.export_data = true;
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.alpha_test = false;
  const Emitted emitted = Emit(One(colour), Pixel(), layout);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "rexAlphaTest");
}

REX_TEST_CASE("A vertex shader exports the position and the interpolators", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 3, 0}, {ShaderUsage::kColor, 1, 1}};
  Alu position = VectorOp(AluVectorOpcode::kAdd, kExportPosition);
  position.export_data = true;
  Alu interpolator = VectorOp(AluVectorOpcode::kMul, 1, 0b0011);
  interpolator.export_data = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(position);
  program.AddBody(interpolator);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "out float4 oPos : SV_Position");
  CHECK_HAS(emitted.text, "out float4 oTexCoord3 : TEXCOORD3");
  CHECK_HAS(emitted.text, "oPos.xyzw = v;");
  CHECK_HAS(emitted.text, "oColor1.xy = v.xy;");
  CHECK_HAS(emitted.text, "oPos.xy += g_HalfPixelOffset * oPos.w;");
}

REX_TEST_CASE("A vertex shader writes the point size", "[gpu][shader][hlsl]") {
  Alu size = VectorOp(AluVectorOpcode::kAdd, kExportPointSize, 0b0001);
  size.export_data = true;
  const Emitted emitted = Emit(One(size));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "[[vk::builtin(\"PointSize\")]] out float oPointSize : PSIZE");
  CHECK_HAS(emitted.text, "oPointSize = v.x;");
}

REX_TEST_CASE("A write to the edge flag or the kill vertex export is refused",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 mask;
    const char* expected;
  };
  const Case cases[] = {
      {0b0010, "a write to the edge flag export"},
      {0b0100, "a write to the kill vertex export"},
      {0b0101, "a write to the kill vertex export"},
      {0b0111, "a write to the edge flag export"},
  };
  for (const Case& test : cases) {
    INFO(test.mask);
    Alu write = VectorOp(AluVectorOpcode::kAdd, kExportPointSize, test.mask);
    write.export_data = true;
    const Emitted emitted = Emit(One(write));
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == test.expected);
  }
}

REX_TEST_CASE("An interpolator the layout lacks is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.interpolators.clear();
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd)), fixture, layout);
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "the layout has no interpolator TexCoord0");
}

REX_TEST_CASE("Memory export is refused", "[gpu][shader][hlsl]") {
  Alu address = VectorOp(AluVectorOpcode::kAdd, kExportAddress);
  address.export_data = true;
  const Emitted emitted = Emit(One(address));
  CHECK_FALSE(emitted.ok);
  CHECK(emitted.error == "memory export");
}

REX_TEST_CASE("A vertex shader starts with the vertex index in r0.x", "[gpu][shader][hlsl]") {
  const Emitted vertex = Emit(One(VectorOp(AluVectorOpcode::kAdd)));
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "in uint iVertexIndex : SV_VertexID");
  const std::string_view index =
      "r0.x = (float)min(max((uint)((int)iVertexIndex + g_VertexIndexOffset) & 0x00FFFFFFu, "
      "g_VertexIndexMin), g_VertexIndexMax);";
  CHECK(InOrder(vertex.text, {"float4 r0 = 0.0;", index, "r2.xyzw = v;"}));

  const Emitted pixel = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_LACKS(pixel.text, "iVertexIndex");
  CHECK_LACKS(pixel.text, "g_VertexIndexOffset");
}

REX_TEST_CASE("A trimmed vertex shader without register 0 takes no vertex index",
              "[gpu][shader][hlsl][trim]") {
  Alu write = VectorOp(AluVectorOpcode::kAdd, 2);
  write.src1_register = 3;
  write.src2_register = 3;
  Alu read = VectorOp(AluVectorOpcode::kAdd, kExportPosition);
  read.export_data = true;
  read.src1_register = 2;
  read.src2_register = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(write);
  program.AddBody(read);
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "float4 r0");
  CHECK_LACKS(emitted.text, "iVertexIndex");
}

REX_TEST_CASE("A layout without a vertex index constant refuses a vertex shader",
              "[gpu][shader][hlsl]") {
  for (const std::string_view name :
       {HLSLShaderTranslator::kVertexIndexOffset, HLSLShaderTranslator::kVertexIndexMin,
        HLSLShaderTranslator::kVertexIndexMax}) {
    INFO(name);
    ShaderBindingLayout layout = MakeReferenceLayout();
    std::erase_if(layout.shared_constants, [name](const rex::xenos::SharedConstant& constant) {
      return constant.name == name;
    });
    const Emitted vertex = Emit(One(VectorOp(AluVectorOpcode::kAdd)), Fixture{}, layout);
    CHECK_FALSE(vertex.ok);
    CHECK(vertex.error == std::format("the layout has no shared constant {}", name));
    CHECK(Emit(One(VectorOp(AluVectorOpcode::kAdd)), Pixel(), layout).ok);
  }
}

REX_TEST_CASE("A vertex fetch with an index other than r0.x is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields other_register;
  other_register.source = 1;
  other_register.destination = 2;
  VtxFetchFields other_component;
  other_component.source_swizzle = kY;
  other_component.destination = 2;
  for (const VtxFetchFields& fetch : {other_register, other_component}) {
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(fetch);
    const Emitted emitted = Emit(program, fixture);
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == "a vertex fetch with an index other than r0.x");
  }
}

REX_TEST_CASE("A vertex fetch after a write to r0.x is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 2}};
  VtxFetchFields fetch;
  fetch.destination = 2;
  const auto emit = [&](u32 mask) {
    Program program;
    program.Add(Exec(0, 2, Sequence({false, true}), true));
    program.AddBody(VectorOp(AluVectorOpcode::kAdd, 0, mask));
    program.AddBody(fetch);
    return Emit(program, fixture);
  };
  const Emitted written = emit(0b0001);
  CHECK_FALSE(written.ok);
  CHECK(written.error == "a vertex fetch after a write to r0.x");
  CHECK(emit(0b1110).ok);
}

REX_TEST_CASE("A mini fetch after a write to r0.x reads at the index of its full fetch",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 3}};
  VtxFetchFields full;
  full.destination = 1;
  VtxFetchFields mini;
  mini.destination = 2;
  mini.mini = true;
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, true}), true));
  program.AddBody(full);
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 0, 0b0001));
  program.AddBody(mini);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r2.xyzw = iTexCoord1;");
}

REX_TEST_CASE("A vertex fetch in a loop that writes r0.x is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {0x00030204}}};
  fixture.elements = {{ShaderUsage::kPosition, 0, 2}};
  VtxFetchFields fetch;
  fetch.destination = 2;
  const Alu write = VectorOp(AluVectorOpcode::kAdd, 0, 0b0001);
  const Alu other = VectorOp(AluVectorOpcode::kAdd, 3);

  Program looped;
  looped.Add(LoopStart(7, 3));
  looped.Add(Exec(0, 2, Sequence({true, false})));
  looped.Add(LoopEnd(7, 1));
  looped.Add(Exec(2, 1, Sequence({false}), true));
  looped.AddBody(fetch);
  looped.AddBody(write);
  looped.AddBody(other);
  const Emitted refused = Emit(looped, fixture);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error == "a vertex fetch in a loop that writes r0.x");

  Program after;
  after.Add(LoopStart(7, 3));
  after.Add(Exec(0, 2, Sequence({true, false})));
  after.Add(LoopEnd(7, 1));
  after.Add(Exec(2, 1, Sequence({false}), true));
  after.AddBody(fetch);
  after.AddBody(other);
  after.AddBody(write);
  CHECK(Emit(after, fixture).ok);

  Program before;
  before.Add(Exec(0, 1, Sequence({true})));
  before.Add(LoopStart(7, 4));
  before.Add(Exec(1, 1, Sequence({false})));
  before.Add(LoopEnd(7, 2));
  before.Add(Exec(2, 1, Sequence({false}), true));
  before.AddBody(fetch);
  before.AddBody(write);
  before.AddBody(other);
  fixture.elements = {{ShaderUsage::kPosition, 0, 3}};
  CHECK(Emit(before, fixture).ok);
}

REX_TEST_CASE("A bound vertex fetch that differs from its layout entry is refused",
              "[gpu][shader][hlsl]") {
  const rex::xenos::VertexInputBinding element =
      MakeElement(rex::xenos::VertexFormat::k_16_16_16_16, true, false);
  VtxFetchFields fetch;
  fetch.format = static_cast<u32>(rex::xenos::VertexFormat::k_16_16_16_16);
  fetch.is_signed = true;
  CHECK(EmitVertexElement(element, fetch).ok);

  VtxFetchFields integer = fetch;
  integer.is_integer = true;
  const Emitted flags = EmitVertexElement(element, integer);
  CHECK_FALSE(flags.ok);
  CHECK(flags.error ==
        "the vertex fetch of Normal0 reads 16_16_16_16 signed integer, and its "
        "vertex input of the layout is 16_16_16_16 signed normalized");

  VtxFetchFields floats = fetch;
  floats.format = static_cast<u32>(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  const Emitted format = EmitVertexElement(element, floats);
  CHECK_FALSE(format.ok);
  CHECK(format.error ==
        "the vertex fetch of Normal0 reads 32_32_32_32_FLOAT, and its vertex "
        "input of the layout is 16_16_16_16 signed normalized");

  CHECK(EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT, false, false),
                          floats)
            .ok);
}

REX_TEST_CASE("A mini fetch reads the host input of its own vertex element",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  // The full fetch and the mini fetch after it each have a vertex element.
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 2}};
  VtxFetchFields full;
  full.destination = 1;
  VtxFetchFields mini;
  mini.destination = 2;
  mini.mini = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(full);
  program.AddBody(mini);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r2.xyzw = iTexCoord1;");

  // Without an element of its own the mini fetch is refused like a full fetch.
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}};
  const Emitted missing = Emit(program, fixture);
  CHECK_FALSE(missing.ok);
  CHECK(missing.error == "the vertex fetch at instruction 2 has no vertex element");
}

REX_TEST_CASE("Call and return are refused", "[gpu][shader][hlsl]") {
  Program call;
  call.Add(Call(1));
  call.Add(Exec(0, 1, Sequence({false}), true));
  call.AddBody(VectorOp(AluVectorOpcode::kAdd));
  const Emitted called = Emit(call);
  CHECK_FALSE(called.ok);
  CHECK(called.error == "call");

  Program ret;
  ret.Add(Return());
  ret.Add(Exec(0, 1, Sequence({false}), true));
  ret.AddBody(VectorOp(AluVectorOpcode::kAdd));
  const Emitted returned = Emit(ret);
  CHECK_FALSE(returned.ok);
  CHECK(returned.error == "return");
}

REX_TEST_CASE("Dynamic register indexing is refused", "[gpu][shader][hlsl]") {
  Alu destination = VectorOp(AluVectorOpcode::kAdd);
  destination.vector_dest_relative = true;
  const Emitted written = Emit(One(destination));
  CHECK_FALSE(written.ok);
  CHECK(written.error == "dynamic register indexing");

  Alu source = VectorOp(AluVectorOpcode::kAdd);
  source.src1_register = 0x40 | 1;
  const Emitted read = Emit(One(source));
  CHECK_FALSE(read.ok);
  CHECK(read.error == "dynamic register indexing");
}

REX_TEST_CASE("Texture fetches the back end cannot express are refused", "[gpu][shader][hlsl]") {
  struct Case {
    TexFetchFields fetch;
    const char* expected;
  };
  Case cases[3];
  cases[0].fetch.register_gradients = true;
  cases[0].expected = "texture fetch with register gradients";
  cases[1].fetch.unnormalized = true;
  cases[1].expected = "texture fetch with unnormalized coordinates";
  cases[2].fetch.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  cases[2].expected = "texture fetch operation getCompTexLOD2D";
  for (const Case& test : cases) {
    INFO(test.expected);
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(test.fetch);
    const Emitted emitted = Emit(program, Pixel());
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == test.expected);
  }
}

REX_TEST_CASE("A texture fetch with a filter override in the instruction is refused",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 TexFetchFields::* field;
    u32 value;
    const char* name;
  };
  const Case cases[] = {
      {&TexFetchFields::mag_filter, 0, "MagFilter"},
      {&TexFetchFields::min_filter, 1, "MinFilter"},
      {&TexFetchFields::mip_filter, 2, "MipFilter"},
      {&TexFetchFields::aniso_filter, 0, "AnisoFilter"},
      {&TexFetchFields::vol_mag_filter, 1, "VolMagFilter"},
      {&TexFetchFields::vol_min_filter, 0, "VolMinFilter"},
  };
  for (const u32 opcode : {static_cast<u32>(rex::xenos::ucode::FetchOpcode::kTextureFetch),
                           static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights)}) {
    for (const Case& test : cases) {
      INFO(test.name);
      TexFetchFields fetch;
      fetch.opcode = opcode;
      fetch.*test.field = test.value;
      Program program;
      program.Add(Exec(0, 1, Sequence({true}), true));
      program.AddBody(fetch);
      const Emitted emitted = Emit(program, Pixel());
      CHECK_FALSE(emitted.ok);
      CHECK(emitted.error == std::format("texture fetch with the filter override {} in the "
                                         "instruction",
                                         test.name));
    }
  }
  Program plain;
  plain.Add(Exec(0, 1, Sequence({true}), true));
  plain.AddBody(TexFetchFields{});
  CHECK(Emit(plain, Pixel()).ok);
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

REX_TEST_CASE("A scalar result stores the one value in every component it writes",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 mask;
    const char* expected;
  };
  const Case cases[] = {
      {0b0001, "r2.x = s;"},    {0b0010, "r2.y = s;"},  {0b0100, "r2.z = s;"},
      {0b1000, "r2.w = s;"},    {0b0110, "r2.yz = s;"}, {0b1010, "r2.yw = s;"},
      {0b1111, "r2.xyzw = s;"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(ScalarOp(AluScalarOpcode::kAdds, 2, test.mask)));
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_STATEMENT(emitted.text, "ps = s;");
    CHECK_LACKS(emitted.text, "= s.");
  }
}

REX_TEST_CASE("A clamped scalar result saturates the value once", "[gpu][shader][hlsl]") {
  Alu alu = ScalarOp(AluScalarOpcode::kAdds, 2, 0b0110);
  alu.scalar_clamp = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.yz = saturate(s);");
}

REX_TEST_CASE("The retained previous scalar stores in any component", "[gpu][shader][hlsl]") {
  struct Case {
    u32 mask;
    const char* expected;
  };
  const Case cases[] = {
      {0b0010, "r2.y = ps;"},
      {0b0100, "r2.z = ps;"},
      {0b1000, "r2.w = ps;"},
      {0b1010, "r2.yw = ps;"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    Alu alu;
    alu.scalar_opcode = AluScalarOpcode::kRetainPrev;
    alu.scalar_dest = 2;
    alu.scalar_mask = test.mask;
    const Emitted emitted = Emit(One(alu));
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_LACKS(emitted.text, "ps.");
  }
}

REX_TEST_CASE("A scalar result into a pixel colour output stores one value",
              "[gpu][shader][hlsl]") {
  Alu alu = ScalarOp(AluScalarOpcode::kAdds, 0, 0b1100);
  alu.export_data = true;
  const Emitted emitted = Emit(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "oC0.zw = s;");
}

REX_TEST_CASE("A vector result selects its components by swizzle", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(AluVectorOpcode::kAdd, 2, 0b0110)));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.yz = v.yz;");
}

REX_TEST_CASE("The reference header uses no infinity macro the language lacks",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_HAS(header, "#define REX_INFINITY asfloat(0x7f800000)");
  size_t position = 0;
  while ((position = header.find("INFINITY", position)) != std::string::npos) {
    INFO(position);
    CHECK(position >= 4);
    CHECK(header.substr(position - 4, 4) == "REX_");
    position += 8;
  }
}

REX_TEST_CASE("A single entry inside an array reads the array", "[gpu][shader][hlsl]") {
  for (const bool alias_first : {false, true}) {
    INFO(alias_first);
    Fixture fixture;
    const FixtureConstant matrix{"g_mWorld", ConstantRegisterSet::kFloat, 20, 4};
    const FixtureConstant alias{"edgeColor", ConstantRegisterSet::kFloat, 21, 1};
    fixture.constants = alias_first ? std::vector<FixtureConstant>{alias, matrix}
                                    : std::vector<FixtureConstant>{matrix, alias};
    Alu alu = VectorOp(AluVectorOpcode::kMul);
    alu.src1_register = 21;
    alu.src1_temp = false;
    alu.src2_register = 20;
    alu.src2_temp = false;
    const Emitted emitted = Emit(One(alu), fixture);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, "v = g_mWorld(1) * g_mWorld(0);");
    CHECK_STATEMENT(emitted.text, "float4 g_mWorld[4] : packoffset(c20);");
    CHECK_LACKS(emitted.text, "edgeColor");
    CHECK_STATEMENT(emitted.text,
                    "#define g_mWorld(INDEX) vk::RawBufferLoad<float4>(g_PushConstants."
                    "VertexShaderConstants + (20 + (INDEX)) * 16, 0x10)");
  }
}

REX_TEST_CASE("A relative read of a table constant names no constant", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"edgeColor", ConstantRegisterSet::kFloat, 21, 1},
                       {"g_mWorld", ConstantRegisterSet::kFloat, 20, 4}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 21;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "v = rexReadConstantFile(a0 + 21) + r1;");
  CHECK_LACKS(emitted.text, "edgeColor");
  CHECK_LACKS(emitted.text, "g_mWorld");
}

REX_TEST_CASE("Two arrays that overlap in part are refused with both names",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_First", ConstantRegisterSet::kFloat, 10, 4},
                       {"g_Second", ConstantRegisterSet::kFloat, 12, 4}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 11;
  alu.src1_temp = false;
  alu.src2_register = 14;
  alu.src2_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "g_First");
  CHECK_HAS(emitted.error, "g_Second");
  CHECK_HAS(emitted.error, "overlap");
}

REX_TEST_CASE("Two arrays that overlap in part are fine while only one is read",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_First", ConstantRegisterSet::kFloat, 10, 4},
                       {"g_Second", ConstantRegisterSet::kFloat, 12, 4}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd);
  alu.src1_register = 11;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 g_First[4] : packoffset(c10);");
  CHECK_LACKS(emitted.text, "g_Second");
}

namespace {

/** An instruction that exports the position from a register, which makes the register live. */
Alu ReadToPosition(u32 reg, u32 swizzle = kIdentitySwizzle) {
  Alu alu = VectorOp(AluVectorOpcode::kAdd, kExportPosition);
  alu.export_data = true;
  alu.src1_register = reg;
  alu.src1_swizzle = swizzle;
  alu.src2_register = 1;
  return alu;
}

Program Two(const Alu& first, const Alu& second) {
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(first);
  program.AddBody(second);
  return program;
}

}  // namespace

REX_TEST_CASE("Only the registers the shader uses are declared", "[gpu][shader][hlsl][trim]") {
  Alu write = VectorOp(AluVectorOpcode::kAdd, 2);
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
  Alu alu = VectorOp(AluVectorOpcode::kAdd, 3);
  alu.src1_register = 1;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(alu);
  Alu out = VectorOp(AluVectorOpcode::kAdd, 0);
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
  Alu nan = VectorOp(AluVectorOpcode::kAdd, 2);
  nan.src1_register = 20;
  nan.src1_temp = false;
  const Emitted used = EmitTrimmed(Two(nan, ReadToPosition(2)), fixture);
  REQUIRE(used.ok);
  CHECK_HAS(used.text, "float4 c20 = asfloat(uint4(0x3F800000u");
  // Nothing reads the loop constant, so it is not declared.
  CHECK_LACKS(used.text, "int4 i7");
  const Emitted unused =
      EmitTrimmed(Two(VectorOp(AluVectorOpcode::kAdd, 2), ReadToPosition(2)), fixture);
  REQUIRE(unused.ok);
  CHECK_LACKS(unused.text, "c20");
}

REX_TEST_CASE("A constant is loaded once at the top on Vulkan", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1},
                       {"g_Matrix", ConstantRegisterSet::kFloat, 10, 4}};
  Alu alu = VectorOp(AluVectorOpcode::kMul, 2);
  alu.src1_register = 4;
  alu.src1_temp = false;
  alu.src2_register = 11;
  alu.src2_temp = false;
  Alu raw = VectorOp(AluVectorOpcode::kAdd, 3);
  raw.src1_register = 30;
  raw.src1_temp = false;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(alu);
  program.AddBody(raw);
  Alu both = ReadToPosition(2);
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
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kMul, 4));
  program.AddBody(ReadToPosition(4));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "r2");
  CHECK_STATEMENT(emitted.text, "r4.xyzw = r0 * r1;");
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = r4 + r1;");
}

REX_TEST_CASE("Only the components something reads are written", "[gpu][shader][hlsl][trim]") {
  Alu write = VectorOp(AluVectorOpcode::kAdd, 2);
  const Emitted emitted = EmitTrimmed(Two(write, ReadToPosition(2, AluSwizzle(kY, kZ, kZ, kY))));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.yz = (r0 + r1).yz;");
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
  CHECK_LACKS(unused.text, "tfetch2D");
  CHECK_LACKS(unused.text, "STex");

  Program live;
  live.Add(Exec(0, 2, Sequence({true, false}), true));
  live.AddBody(fetch);
  Alu out = VectorOp(AluVectorOpcode::kAdd, 0);
  out.export_data = true;
  out.src1_register = 1;
  live.AddBody(out);
  const Emitted used = EmitTrimmed(live, fixture);
  REQUIRE(used.ok);
  CHECK_HAS(used.text, "r1.xyzw = tfetch2D(STex_Texture2DDescriptorIndex");
}

REX_TEST_CASE("One half that writes one value assigns it", "[gpu][shader][hlsl][trim]") {
  const Emitted vector = EmitTrimmed(Two(VectorOp(AluVectorOpcode::kAdd, 2), ReadToPosition(2)));
  REQUIRE(vector.ok);
  CHECK_STATEMENT(vector.text, "r2.xyzw = r0 + r1;");
  CHECK_LACKS(vector.text, "float4 v;");

  // A scalar result into a component other than x, with nothing reading the previous scalar.
  Alu scalar = ScalarOp(AluScalarOpcode::kAdds, 2, 0b0100);
  const Emitted one = EmitTrimmed(Two(scalar, ReadToPosition(2, AluSwizzle(kZ, kZ, kZ, kZ))));
  REQUIRE(one.ok);
  CHECK_STATEMENT(one.text, "r2.z = r1.x + r1.y;");
  CHECK_LACKS(one.text, "float s;");
  CHECK_LACKS(one.text, "ps");

  // The previous scalar is kept when a later instruction reads it.
  Alu reader = ScalarOp(AluScalarOpcode::kAddsPrev, 3, 0b0001);
  Program program;
  program.Add(Exec(0, 3, Sequence({false, false, false}), true));
  program.AddBody(scalar);
  program.AddBody(reader);
  Alu both = ReadToPosition(2, AluSwizzle(kZ, kZ, kZ, kZ));
  both.src2_register = 3;
  program.AddBody(both);
  const Emitted kept = EmitTrimmed(program);
  REQUIRE(kept.ok);
  CHECK_STATEMENT(kept.text, "float ps = 0.0;");
  CHECK_STATEMENT(kept.text, "ps = r1.x + r1.y;");
  CHECK_STATEMENT(kept.text, "r2.z = ps;");
  CHECK_STATEMENT(kept.text, "ps = r1.x + ps;");
  CHECK_STATEMENT(kept.text, "r3.x = ps;");
}

REX_TEST_CASE("Two halves of one instruction keep their temporaries", "[gpu][shader][hlsl][trim]") {
  Alu pair = VectorOp(AluVectorOpcode::kMul, 1, 0b1111);
  pair.scalar_opcode = AluScalarOpcode::kAdds;
  pair.scalar_dest = 3;
  pair.scalar_mask = 0b0001;
  pair.src3_register = 1;
  pair.src3_swizzle = ScalarSwizzle(kX, kY);
  Alu read_both = ReadToPosition(1);
  read_both.src2_register = 3;
  const Emitted emitted = EmitTrimmed(Two(pair, read_both));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"{", "float4 v;", "v = r0 * r1;", "float s;", "s = r1.x + r1.y;",
                               "r1.xyzw = v;", "r3.x = s;", "}"}));
}

REX_TEST_CASE("The exact mode keeps its precise temporary", "[gpu][shader][hlsl][trim]") {
  const Emitted emitted =
      EmitTrimmed(Two(VectorOp(AluVectorOpcode::kMul, 2), ReadToPosition(2)), Fixture{}, true);
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text,
                {"{", "precise float4 v;", "v = asfloat(rexMulBits(asuint(r0), asuint(r1)));",
                 "r2.xyzw = v;", "}"}));
}

REX_TEST_CASE("The plain rcpf keeps the temporary of its host result when trimmed",
              "[gpu][shader][hlsl][trim]") {
  const Emitted trimmed = EmitTrimmed(Two(ScalarOp(AluScalarOpcode::kRcpf), ReadToPosition(2)));
  REQUIRE(trimmed.ok);
  CHECK(InOrder(
      trimmed.text,
      {"{", "float s;", "float st = rcp(r1.x);",
       "s = abs(st) > REX_FLT_MAX ? asfloat(asuint(st) & 0x80000000u) : st;", "r2.x = s;", "}"}));
}

REX_TEST_CASE("An operand that is a literal is written as the number",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  // 0.5, 0.25, 2.0 and -3.0.
  fixture.floats = {{20, {0x3F000000, 0x3E800000, 0x40000000, 0xC0400000}}};
  Alu whole = VectorOp(AluVectorOpcode::kMul, 2);
  whole.src1_register = 20;
  whole.src1_temp = false;
  const Emitted all = EmitTrimmed(Two(whole, ReadToPosition(2)), fixture);
  REQUIRE(all.ok);
  CHECK_STATEMENT(all.text, "r2.xyzw = float4(0.5f, 0.25f, 2.0f, -3.0f) * r1;");
  CHECK_LACKS(all.text, "c20");

  // A swizzle, a negate and an absolute value are applied to the number.
  Alu one = ScalarOp(AluScalarOpcode::kMuls, 2, 0b0001);
  one.src3_register = 20;
  one.src3_temp = false;
  one.src3_swizzle = ScalarSwizzle(kW, kY);
  one.src3_negate = true;
  const Emitted scalar = EmitTrimmed(Two(one, ReadToPosition(2)), fixture);
  REQUIRE(scalar.ok);
  CHECK_STATEMENT(scalar.text, "r2.x = 3.0f * -0.25f;");
  CHECK_LACKS(scalar.text, "c20");
}

REX_TEST_CASE("A relative read declares the constant file and the address register",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.constants = {{"g_Color", ConstantRegisterSet::kFloat, 4, 1},
                       {"g_Matrix", ConstantRegisterSet::kFloat, 10, 8}};
  Alu alu = VectorOp(AluVectorOpcode::kAdd, 2);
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
  CHECK_STATEMENT(emitted.text, "r2.xyzw = rexReadConstantFile(a0 + 10) + g_Color;");
  CHECK_STATEMENT(emitted.text, "int a0 = 0;");
}

REX_TEST_CASE("The predicate is declared only when something tests or sets it",
              "[gpu][shader][hlsl][trim]") {
  Program program;
  program.Add(PredExec(true, 0, 1, Sequence({false})));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(ReadToPosition(2));
  const Emitted tested = EmitTrimmed(program);
  REQUIRE(tested.ok);
  CHECK_STATEMENT(tested.text, "bool p0 = false;");
  CHECK_STATEMENT(tested.text, "if (p0)");
  CHECK_LACKS(tested.text, "int a0");

  Alu set = ScalarOp(AluScalarOpcode::kSetpEq, 2, 0b0001);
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
    AluVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {AluVectorOpcode::kMul,
       "v = asfloat(rexMulBits(asuint(float4(0.5f, 0.25f, 2.0f, -3.0f)), asuint(r1)));"},
      {AluVectorOpcode::kMax, "v = rexMax(float4(0.5f, 0.25f, 2.0f, -3.0f), r1);"},
      {AluVectorOpcode::kMin, "v = rexMin(float4(0.5f, 0.25f, 2.0f, -3.0f), r1);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    Alu alu = VectorOp(test.opcode, 2);
    alu.src1_register = 20;
    alu.src1_temp = false;
    const Emitted emitted = EmitTrimmed(Two(alu, ReadToPosition(2)), fixture, true);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_LACKS(emitted.text, "0.5,");
  }

  // A scalar helper with the literal on the left and a register on the right.
  Alu scalar = ScalarOp(AluScalarOpcode::kMulsc0);
  scalar.src3_register = 21;
  scalar.src3_temp = false;
  scalar.src3_swizzle = (4u << 0) | (((kX - 3) & 3u) << 6);
  const Emitted helper = EmitTrimmed(Two(scalar, ReadToPosition(2)), fixture, true);
  REQUIRE(helper.ok);
  CHECK_STATEMENT(helper.text, "s = asfloat(rexMulBits(asuint(0.0009765625f), asuint(r4.x)));");
}

REX_TEST_CASE("An expression of two folded literals is computed in 32 bit floats",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.floats = {{20, {0x3F000000, 0x3E800000, 0x40000000, 0xC0400000}}};
  Alu both = ScalarOp(AluScalarOpcode::kMuls, 2, 0b0001);
  both.src3_register = 20;
  both.src3_temp = false;
  both.src3_swizzle = ScalarSwizzle(kW, kY);
  const Emitted plain = EmitTrimmed(Two(both, ReadToPosition(2)), fixture);
  REQUIRE(plain.ok);
  CHECK_STATEMENT(plain.text, "r2.x = -3.0f * 0.25f;");
  const Emitted exact = EmitTrimmed(Two(both, ReadToPosition(2)), fixture, true);
  REQUIRE(exact.ok);
  CHECK_STATEMENT(exact.text, "s = asfloat(rexMulBits(asuint(-3.0f), asuint(0.25f)));");
  CHECK_LACKS(exact.text, "-3.0,");
}

REX_TEST_CASE("Awkward numbers keep their value and their suffix", "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  // The smallest denormal, the largest float, the smallest normal float and 0.1.
  fixture.floats = {{20, {0x00000001, 0x7F7FFFFF, 0x00800000, 0x3DCCCCCD}}};
  Alu alu = VectorOp(AluVectorOpcode::kMul, 2);
  alu.src1_register = 20;
  alu.src1_temp = false;
  const Emitted emitted = EmitTrimmed(Two(alu, ReadToPosition(2)), fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float4(1e-45f, 3.4028235e+38f, 1.1754944e-38f, 0.1f) * r1;");
}

REX_TEST_CASE("An instruction read only by a removed instruction is removed too",
              "[gpu][shader][hlsl][trim]") {
  Program program;
  program.Add(Exec(0, 4, 0, true));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  Alu second = VectorOp(AluVectorOpcode::kAdd, 3);
  second.src1_register = 2;
  program.AddBody(second);
  Alu third = VectorOp(AluVectorOpcode::kAdd, 4);
  third.src1_register = 3;
  program.AddBody(third);
  program.AddBody(ReadToPosition(0));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = r0 + r1;");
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
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  for (u32 i = 1; i < kChain; ++i) {
    Alu link = VectorOp(AluVectorOpcode::kAdd, 2 + i);
    link.src1_register = 1 + i;
    program.AddBody(link);
  }
  program.AddBody(ReadToPosition(0));
  const Emitted emitted = EmitTrimmed(program);
  REQUIRE(emitted.ok);
  // Each round removes the end of the chain, so the head remains when the rounds run out.
  CHECK_STATEMENT(emitted.text, "r2.xyzw = r0 + r1;");
  CHECK_LACKS(emitted.text, "r15");
  CHECK_STATEMENT(emitted.text, "oPos.xyzw = r0 + r1;");
}

namespace {

constexpr const char* kShadowFunction = "shadowCompare({texture}, {uv}, {ref})";

Fixture MakeShadowFixture() {
  Fixture fixture = Pixel();
  fixture.constants = {{"ShadowMap", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 1, 1}};
  return fixture;
}

/** The container hash of the shader a program makes with a fixture. */
u64 GetShaderHashOf(const Program& program, Fixture fixture) {
  fixture.microcode = program.Words();
  const Built built = Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  return container->GetHash();
}

/** A layout with one compare rule for the program on each of the registers. */
ShaderBindingLayout MakeShadowLayout(const Program& program,
                                     const std::vector<u32>& registers = {1}) {
  ShaderBindingLayout layout = MakeReferenceLayout();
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
Alu TapCompare(u32 destination, u32 tap, u32 ref) {
  Alu alu = VectorOp(AluVectorOpcode::kSgt, destination, 0b0001);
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
  const size_t fetch = emitted.text.find("r0.x = tfetch2D(ShadowMap_Texture2DDescriptorIndex");
  REQUIRE(save != std::string::npos);
  REQUIRE(fetch != std::string::npos);
  CHECK(save < fetch);
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A write to the tap register forgets the tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 1, 0b0001));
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
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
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

constexpr u32 kKernelStride = 0x3A800000;
constexpr u32 kNearHalf = 0x3F004000;
constexpr u32 kHalf = 0x3F000000;
constexpr u32 kTwo = 0x40000000;

Fixture MakeLiteralFixture() {
  Fixture fixture = Pixel();
  fixture.floats = {{256 + 7, {kKernelStride, kNearHalf, kHalf, kTwo}}};
  return fixture;
}

Alu ReadLiteral() {
  Alu alu = VectorOp(AluVectorOpcode::kAdd, 0);
  alu.export_data = true;
  alu.src1_register = 7;
  alu.src1_temp = false;
  alu.src2_register = 1;
  return alu;
}

/** A layout with a rule for component x and one for component y of register 7. */
ShaderBindingLayout MakeLiteralLayout(const Program& program) {
  ShaderBindingLayout layout = MakeReferenceLayout();
  const u64 hash = GetShaderHashOf(program, MakeLiteralFixture());
  layout.literal_rules.push_back({{hash}, 7, 0, "({value} * g_Scale)", false});
  layout.literal_rules.push_back({{hash}, 7, 1, "({value} + g_Scale)", false});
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
  CHECK(report.literal_rule[0] == 1);
  CHECK(report.literal_rule[1] == 1);
}

REX_TEST_CASE("A literal rule leaves the other registers and components alone",
              "[gpu][shader][hlsl]") {
  Fixture fixture = MakeLiteralFixture();
  fixture.floats.push_back({256 + 8, {kKernelStride, kNearHalf, kHalf, kTwo}});
  Alu other = ReadLiteral();
  other.src1_register = 8;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(ReadLiteral());
  program.AddBody(other);
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.literal_rules.push_back(
      {{GetShaderHashOf(program, fixture)}, 7, 2, "({value} * 2.0)", false});
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, fixture, layout, report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "float4 c7 = float4(asfloat(0x3A800000u), asfloat(0x3F004000u), "
                  "(asfloat(0x3F000000u) * 2.0), asfloat(0x40000000u));");
  CHECK_STATEMENT(
      emitted.text,
      "float4 c8 = asfloat(uint4(0x3A800000u, 0x3F004000u, 0x3F000000u, 0x40000000u));");
  CHECK(report.literal_rule[0] == 1);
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
  CHECK(report.literal_rule[0] == 1);
  CHECK(report.literal_rule[1] == 1);
}

REX_TEST_CASE("A rewritten literal keeps the negation of the operand", "[gpu][shader][hlsl]") {
  Alu alu = ReadLiteral();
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
  Alu again = ReadLiteral();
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
  CHECK(report.literal_rule[0] == 1);
  CHECK(report.literal_rule[1] == 1);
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
  CHECK(report.literal_rule[0] == 0);
  CHECK(report.literal_rule[1] == 0);
}
