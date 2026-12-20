/**
 * @file        tests/unit/gpu/hlsl_translator_alu_test.cpp
 * @brief       Arithmetic and kill operations of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

using namespace hlsl_translator_test;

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

REX_TEST_CASE("A scalar result into a pixel color output stores one value", "[gpu][shader][hlsl]") {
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
