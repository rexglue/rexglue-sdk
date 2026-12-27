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

#include "reference_shader.h"

using namespace hlsl_translator_test;

REX_TEST_CASE("A vector add writes the components of its write mask", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd, 2, 0b0011)));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = asfloat(rexAddBits(asuint(r0), asuint(r1)));");
  CHECK_HAS(emitted.text, "r2.xy = v.xy;");
  CHECK_LACKS(emitted.text, "r2.z");
}

REX_TEST_CASE("Operand swizzle, negate and absolute value are applied", "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 0x80 | 3;
  alu.src1_swizzle = ALUSwizzle(kW, kZ, kY, kX);
  alu.src1_negate = true;
  alu.src2_swizzle = ALUSwizzle(kX, kX, kX, kX);
  const Emitted emitted = Emit(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = -abs(r3.wzyx) + r1.xxxx;");
}

REX_TEST_CASE("The exact mode applies the operand modifiers to the float bits in every operation",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMax);
  alu.src1_register = 0x80 | 3;
  alu.src1_swizzle = ALUSwizzle(kW, kZ, kY, kX);
  alu.src1_negate = true;
  alu.src2_negate = true;
  for (const bool pixel : {false, true}) {
    const Emitted emitted = EmitExact(One(alu), pixel ? Pixel() : Fixture{});
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, "float4 va = asfloat(asuint(r3.wzyx) | 0x80000000u);");
    CHECK_STATEMENT(emitted.text, "float4 vb = asfloat(asuint(r1) ^ 0x80000000u);");
    CHECK_STATEMENT(emitted.text, "v = select(rexFlush(va) >= rexFlush(vb), va, vb);");
    CHECK_LACKS(emitted.text, "abs(");
  }
  alu.src1_negate = false;
  const Emitted absolute = EmitExact(One(alu), Pixel());
  REQUIRE(absolute.ok);
  CHECK_HAS(absolute.text, "asfloat(asuint(r3.wzyx) & 0x7FFFFFFFu)");
  const Emitted fast = Emit(One(alu), Pixel());
  REQUIRE(fast.ok);
  CHECK_STATEMENT(fast.text, "v = rexMax(abs(r3.wzyx), -r1);");
}

REX_TEST_CASE("A vertex shader has the same code with and without exact arithmetic",
              "[gpu][shader][hlsl]") {
  const auto get_code = [](const Emitted& emitted) {
    REQUIRE(emitted.ok);
    // The first line names the arithmetic of the layout.
    return emitted.text.substr(emitted.text.find('\n'));
  };
  constexpr u32 kVectorOpcodeCount = static_cast<u32>(ALUVectorOpcode::kMaxA) + 1;
  constexpr u32 kScalarOpcodeCount = static_cast<u32>(ALUScalarOpcode::kRetainPrev) + 1;
  // Scalar opcode 41 has no operation.
  constexpr u32 kUnusedScalarOpcode = 41;
  const auto check = [&get_code](ALU alu) {
    alu.src1_negate = true;
    alu.src3_negate = true;
    CHECK(get_code(Emit(One(alu))) == get_code(EmitExact(One(alu))));
  };
  for (u32 opcode = 0; opcode < kVectorOpcodeCount; ++opcode) {
    INFO("vector opcode " << opcode);
    check(VectorOp(static_cast<ALUVectorOpcode>(opcode)));
  }
  for (u32 opcode = 0; opcode < kScalarOpcodeCount; ++opcode) {
    if (opcode == kUnusedScalarOpcode) {
      continue;
    }
    INFO("scalar opcode " << opcode);
    check(ScalarOp(static_cast<ALUScalarOpcode>(opcode)));
  }
}

REX_TEST_CASE("A vertex shader with fast math takes the host forms", "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  struct Case {
    ALUVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kAdd, "v = r0 + r1;"},
      {ALUVectorOpcode::kMul, "v = rexMul(r0, r1);"},
      {ALUVectorOpcode::kMad, "precise float4 m = rexMul(r0, r1);"},
      {ALUVectorOpcode::kDp4, "precise float4 p = rexMul(r0, r1);"},
      {ALUVectorOpcode::kFrc, "v = frac(r0);"},
      {ALUVectorOpcode::kSeq, "v = float4(r0 == r1);"},
      {ALUVectorOpcode::kDst, "v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);"},
      {ALUVectorOpcode::kSetpGtPush, "v = (float4)(vx + 1.0);"},
      {ALUVectorOpcode::kMaxA, "a0 = rexAddress(floor(vh));"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(VectorOp(test.opcode)), Fixture{}, layout);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_LACKS(emitted.text, "Bits(");
  }
  ALU clamped = VectorOp(ALUVectorOpcode::kAdd);
  clamped.vector_clamp = true;
  const Emitted saturated = Emit(One(clamped), Fixture{}, layout);
  REQUIRE(saturated.ok);
  CHECK_HAS(saturated.text, "r2.xyzw = saturate(v);");
}

REX_TEST_CASE("The position output of a vertex shader is precise with both values",
              "[gpu][shader][hlsl]") {
  const Program program = One(VectorOp(ALUVectorOpcode::kDp4));
  const Emitted exact = Emit(program);
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "out precise float4 oPos : SV_Position");
  ShaderBindingLayout layout = MakeReferenceLayout();
  const Emitted fast = Emit(program, Fixture{}, layout);
  REQUIRE(fast.ok);
  CHECK_HAS(fast.text, "out precise float4 oPos : SV_Position");
}

REX_TEST_CASE("A vertex shader with fast math declares its floats precise", "[gpu][shader][hlsl]") {
  const Program program = One(VectorOp(ALUVectorOpcode::kAdd));
  const ShaderBindingLayout layout = MakeReferenceLayout();
  const Emitted fast = Emit(program, Fixture{}, layout);
  REQUIRE(fast.ok);
  CHECK_STATEMENT(fast.text, "precise float4 r0 = 0.0;");
  CHECK_STATEMENT(fast.text, "precise float4 v;");
  const Emitted address = Emit(One(VectorOp(ALUVectorOpcode::kMaxA)), Fixture{}, layout);
  REQUIRE(address.ok);
  CHECK_STATEMENT(address.text, "precise float vh = va.w + 0.5;");
  CHECK_HAS(fast.text, "out precise rexPointSizeOutput oPointSize");
  const Emitted exact = Emit(program);
  REQUIRE(exact.ok);
  CHECK_STATEMENT(exact.text, "float4 v;");
  // Neither the temporary nor the registers of a pixel shader are precise.
  const Emitted pixel = Emit(program, Pixel(), layout);
  REQUIRE(pixel.ok);
  CHECK_STATEMENT(pixel.text, "float4 v;");
  CHECK_LACKS(pixel.text, "precise float4 v;");
  for (const Emitted& other : {exact, pixel}) {
    CHECK_LACKS(other.text, "precise float4 r0");
    CHECK_LACKS(other.text, "out precise rexPointSizeOutput");
  }
}

REX_TEST_CASE("Saturation clamps the stored components only", "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.vector_clamp = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r2.xyzw = rexSaturate(v);");
  const Emitted pixel = Emit(One(alu), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "r2.xyzw = saturate(v);");
}

REX_TEST_CASE("The fast vector operations of a pixel shader take the host forms",
              "[gpu][shader][hlsl]") {
  struct Case {
    ALUVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kAdd, "v = r0 + r1;"},
      {ALUVectorOpcode::kMul, "v = rexMul(r0, r1);"},
      {ALUVectorOpcode::kMax, "v = rexMax(r0, r1);"},
      {ALUVectorOpcode::kMin, "v = rexMin(r0, r1);"},
      {ALUVectorOpcode::kSeq, "v = float4(r0 == r1);"},
      {ALUVectorOpcode::kSgt, "v = float4(r0 > r1);"},
      {ALUVectorOpcode::kSge, "v = float4(r0 >= r1);"},
      {ALUVectorOpcode::kSne, "v = float4(!(r0 == r1));"},
      {ALUVectorOpcode::kFrc, "v = frac(r0);"},
      {ALUVectorOpcode::kTrunc, "v = trunc(r0);"},
      {ALUVectorOpcode::kFloor, "v = floor(r0);"},
      {ALUVectorOpcode::kMad, "float4 m = rexMul(r0, r1);"},
      {ALUVectorOpcode::kMad, "v = m + r2;"},
      {ALUVectorOpcode::kCndEq, "v = select(r0 == 0.0, r1, r2);"},
      {ALUVectorOpcode::kCndGe, "v = select(r0 >= 0.0, r1, r2);"},
      {ALUVectorOpcode::kCndGt, "v = select(r0 > 0.0, r1, r2);"},
      {ALUVectorOpcode::kDp4, "float4 p = rexMul(r0, r1);"},
      {ALUVectorOpcode::kDp4, "v = (float4)(p.x + p.y + p.z + p.w);"},
      {ALUVectorOpcode::kDp3, "v = (float4)(p.x + p.y + p.z);"},
      {ALUVectorOpcode::kDp2Add, "v = (float4)(p.x + p.y + r2.x);"},
      {ALUVectorOpcode::kMax4, "v = (float4)rexMax(rexMax(rexMax(va.x, va.y), va.z), va.w);"},
      {ALUVectorOpcode::kDst, "v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(VectorOp(test.opcode)), Pixel());
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_STATEMENT(emitted.text, "float4 v;");
    CHECK_LACKS(emitted.text, "precise ");
    CHECK_LACKS(emitted.text, "asuint");
  }
}

REX_TEST_CASE("Sums and products are the integer functions in a vertex shader and in exact mode",
              "[gpu][shader][hlsl]") {
  struct Case {
    ALUVectorOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kAdd, "v = asfloat(rexAddBits(asuint(r0), asuint(r1)));"},
      {ALUVectorOpcode::kMul, "v = asfloat(rexMulBits(asuint(r0), asuint(r1)));"},
      {ALUVectorOpcode::kMad, "v = asfloat(rexMadBits(asuint(r0), asuint(r1), asuint(r2)));"},
      {ALUVectorOpcode::kDp4, "v = (float4)asfloat(rexDot4Bits(asuint(r0), asuint(r1)));"},
      {ALUVectorOpcode::kDp3, "v = (float4)asfloat(rexDot3Bits(asuint(r0.xyz), asuint(r1.xyz)));"},
      {ALUVectorOpcode::kDp2Add,
       "v = (float4)asfloat(rexDot2Bits(asuint(r0.xy), asuint(r1.xy), asuint(r2.x)));"},
      {ALUVectorOpcode::kDst,
       "v = float4(1.0, asfloat(rexMulBits(asuint(va.y), asuint(vb.y))), va.z, vb.w);"},
  };
  struct Mode {
    bool is_exact;
    bool is_pixel;
  };
  for (const Mode mode : {Mode{false, false}, Mode{true, false}, Mode{true, true}}) {
    for (const Case& test : cases) {
      INFO(test.expected);
      ShaderBindingLayout layout = MakeTestLayout();
      layout.accuracy.pixel_math = mode.is_exact ? Accuracy::kExact : Accuracy::kFast;
      const Emitted emitted =
          Emit(One(VectorOp(test.opcode)), mode.is_pixel ? Pixel() : Fixture{}, layout);
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text, test.expected);
      CHECK_STATEMENT(emitted.text, "float4 v;");
      CHECK_LACKS(emitted.text, "precise float4 v;");
    }
  }
}

REX_TEST_CASE("The integer functions take the operand modifiers on the float bits",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 0x80 | 3;
  alu.src1_swizzle = ALUSwizzle(kW, kZ, kY, kX);
  alu.src1_negate = true;
  alu.src2_negate = true;
  const Emitted emitted = EmitExact(One(alu));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(((asuint(r3.wzyx) & 0x7FFFFFFFu) ^ 0x80000000u), "
                  "(asuint(r1) ^ 0x80000000u)));");
}

REX_TEST_CASE("The max4 of a pixel shader takes each source component once in component order",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMax4);
  alu.src1_swizzle = ALUSwizzle(kZ, kZ, kX, kZ);
  const Emitted emitted = Emit(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 va = r0.zzxz;");
  CHECK_STATEMENT(emitted.text, "v = (float4)rexMax(va.z, va.x);");
  alu.src1_swizzle = ALUSwizzle(kY, kY, kY, kY);
  const Emitted one = Emit(One(alu), Pixel());
  REQUIRE(one.ok);
  CHECK_STATEMENT(one.text, "v = (float4)va.x;");
}

REX_TEST_CASE("The exact max4 selects from w to x and skips a component equal to the last one",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMax4);
  alu.src1_swizzle = ALUSwizzle(kZ, kX, kX, kZ);
  const Emitted emitted = EmitExact(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"float4 va = r0.zxxz;", "float4 vb = rexFlush(va);",
                               "float2 vm = float2(va.w, vb.w);",
                               "vm = (vb.z >= vm.y) ? float2(va.z, vb.z) : vm;",
                               "vm = (vb.x >= vm.y) ? float2(va.x, vb.x) : vm;", "v = vm.xxxx;"}));
  CHECK_LACKS(emitted.text, "vb.y >=");
}

REX_TEST_CASE("The set predicate operations store the predicate and the pushed value",
              "[gpu][shader][hlsl]") {
  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kSetpGtPush)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "bool vp = va.w == 0.0 && vb.w > 0.0;");
  CHECK_HAS(pixel.text, "float vx = (va.x == 0.0 && vb.x > 0.0) ? -1.0 : va.x;");
  CHECK_HAS(pixel.text, "v = (float4)(vx + 1.0);");
  CHECK_HAS(pixel.text, "p0 = vp;");
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kSetpGtPush)));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "bool vp = rexFlush(va.w) == 0.0 && rexFlush(vb.w) > 0.0;");
  CHECK_HAS(emitted.text,
            "float vx = (rexFlush(va.x) == 0.0 && rexFlush(vb.x) > 0.0) ? -1.0 : va.x;");
  CHECK_HAS(emitted.text, "v = (float4)asfloat(rexAddBits(asuint(vx), 0x3F800000u));");
  CHECK_HAS(emitted.text, "p0 = vp;");
}

REX_TEST_CASE("The maxa operation sets the address register", "[gpu][shader][hlsl]") {
  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kMaxA)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "v = rexMax(va, vb);");
  CHECK_STATEMENT(pixel.text, "a0 = rexAddress(floor(va.w + 0.5));");
  const Emitted exact = Emit(One(VectorOp(ALUVectorOpcode::kMaxA)));
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "v = select(rexFlush(va) >= rexFlush(vb), va, vb);");
  CHECK_STATEMENT(exact.text,
                  "a0 = rexAddress(floor(asfloat(rexAddBits(asuint(va.w), 0x3F000000u))));");
}

REX_TEST_CASE("The address register is limited to -256 and 256 and is -256 for a NaN",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK_HAS(
      header,
      "int rexAddress(float value)\n{\n    return (int)(value >= -256.0 ? min(value, 256.0) : "
      "-256.0);\n}\n");
  CHECK_LACKS(header, "255.0");
  for (const bool exact : {false, true}) {
    for (const bool pixel : {false, true}) {
      ShaderBindingLayout layout = MakeTestLayout();
      layout.accuracy.pixel_math = exact ? Accuracy::kExact : Accuracy::kFast;
      const Emitted emitted =
          Emit(One(ScalarOp(ALUScalarOpcode::kMaxAsf)), pixel ? Pixel() : Fixture{}, layout);
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text, exact || !pixel ? "a0 = rexAddress(floor(rexFlush(sa)));"
                                                    : "a0 = rexAddress(floor(sa));");
      CHECK_LACKS(emitted.text, "255.0");
      CHECK_LACKS(emitted.text, "clamp(");
    }
  }
}

REX_TEST_CASE("A cube operation calls the cube function with the direction",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kCube);
  alu.src1_swizzle = ALUSwizzle(kZ, kZ, kX, kY);
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(alu);
  program.AddBody(VectorOp(ALUVectorOpcode::kCube, 3));
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "v = cube(float4((r0.zzxy).zwx, 0.0));");
  CHECK_HAS(emitted.text, "v = cube(float4((r0).zwx, 0.0));");
  const Emitted vertex = Emit(program);
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "float4 va = float4((r0.zzxy).zwx, 0.0);");
  CHECK_HAS(vertex.text,
            "v = cube(va, asfloat(asuint(va) ^ 0x80000000u), rexFlush(va), "
            "asfloat(rexMulBits(asuint(va), asuint((float4)2.0))).xyz);");
  const Emitted exact = EmitExact(program, Pixel());
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "float4 va = float4((r0.zzxy).zwx, 0.0);");
  CHECK_HAS(exact.text,
            "v = cube(va, asfloat(asuint(va) ^ 0x80000000u), rexFlush(va), "
            "asfloat(rexMulBits(asuint(va), asuint((float4)2.0))).xyz);");
  CHECK_LACKS(emitted.text, "cubeMapData");
  CHECK_LACKS(emitted.text, "CubeMapData");
  CHECK_LACKS(emitted.text, "REX_MAX_CUBE_MAP_DIRECTIONS");
}

REX_TEST_CASE(
    "The reference header text of the cube function holds the face rule and the doubled major axis",
    "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK_LACKS(header, "CubeMapData");
  CHECK_LACKS(header, "REX_MAX_CUBE_MAP_DIRECTIONS");
  CHECK_HAS(header, "float4 cube(float4 value, float4 negated, float4 compare, float3 twice)\n{\n");
  CHECK_HAS(
      header,
      "float4 cube(float4 value)\n{\n    return cube(value, -value, value, value.xyz * 2.0);");
  CHECK(InOrder(header,
                {
                    "if (abs(compare.z) >= abs(compare.x) && abs(compare.z) >= abs(compare.y))",
                    "t = negated.y;",
                    "s = compare.z < 0.0 ? negated.x : x;",
                    "major = z;",
                    "doubled = twice.z;",
                    "face = compare.z < 0.0 ? 5.0 : 4.0;",
                    "else if (abs(compare.y) >= abs(compare.x))",
                    "t = compare.y < 0.0 ? negated.z : z;",
                    "s = x;",
                    "major = y;",
                    "doubled = twice.y;",
                    "face = compare.y < 0.0 ? 3.0 : 2.0;",
                    "else",
                    "t = negated.y;",
                    "s = compare.x < 0.0 ? z : negated.z;",
                    "major = x;",
                    "doubled = twice.x;",
                    "face = compare.x < 0.0 ? 1.0 : 0.0;",
                    "doubled = max(min(doubled, REX_FLT_MAX), -REX_FLT_MAX);",
                    "doubled = abs(major) <= REX_FLT_MAX ? doubled : major;",
                    "doubled = major == 0.0 ? 0.0 : doubled;",
                    "return float4(t, s, doubled, face);",
                }));
}

REX_TEST_CASE("A kill discards in place on Direct3D 12 and at the end of the shader on Vulkan",
              "[gpu][shader][hlsl]") {
  const Emitted vector = Emit(One(VectorOp(ALUVectorOpcode::kKillGt)), Pixel());
  REQUIRE(vector.ok);
  CHECK(InOrder(vector.text,
                {"#ifdef __spirv__", "bool pixelKilled = false;", "#endif",
                 "bool vk = any(r0 > r1);", "v = (float4)(vk ? 1.0 : 0.0);", "if (vk)", "{",
                 "#ifdef __spirv__", "pixelKilled = true;", "#else", "discard;", "#endif", "}",
                 "#ifdef __spirv__", "if (pixelKilled)", "{", "discard;", "}", "#endif"}));
  const Emitted scalar = Emit(One(ScalarOp(ALUScalarOpcode::kKillsOne)), Pixel());
  REQUIRE(scalar.ok);
  CHECK(InOrder(scalar.text,
                {"#ifdef __spirv__", "bool pixelKilled = false;", "#endif",
                 "bool sk = r1.x == 1.0;", "s = sk ? 1.0 : 0.0;", "if (sk)", "{",
                 "#ifdef __spirv__", "pixelKilled = true;", "#else", "discard;", "#endif", "}",
                 "#ifdef __spirv__", "if (pixelKilled)", "{", "discard;", "}", "#endif"}));
  const Emitted none = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel());
  REQUIRE(none.ok);
  CHECK_LACKS(none.text, "pixelKilled");
  CHECK_LACKS(none.text, "discard;");
}

REX_TEST_CASE("A killed pixel is discarded at an end in the middle of the shader on Vulkan",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(CondExec(5, true, 0, 1, Sequence({false}), true));
  program.Add(CondExec(130, false, 1, 1, Sequence({false})));
  program.AddBody(VectorOp(ALUVectorOpcode::kKillNe));
  program.AddBody(VectorOp(ALUVectorOpcode::kMul, 3));
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"if (BOOL_BIT(5))", "{", "pixelKilled = true;", "#ifdef __spirv__",
                               "if (pixelKilled)", "{", "discard;", "}", "#endif", "return;", "}",
                               "if (!BOOL_BIT(130))", "#ifdef __spirv__", "if (pixelKilled)", "{",
                               "discard;", "}", "#endif"}));
  CHECK_LACKS(emitted.text, "switch (pc)");
}

REX_TEST_CASE("A kill after the exec that wrote the color of a pixel discards nothing",
              "[gpu][shader][hlsl]") {
  enum class Case : rex::u8 {
    kLate,
    kSameExec,
    kPartial,
    kPredicated,
    kConditional,
    kAfterJump,
    kSecondColor,
    kRewritten
  };
  for (const Case test :
       {Case::kLate, Case::kSameExec, Case::kPartial, Case::kPredicated, Case::kConditional,
        Case::kAfterJump, Case::kSecondColor, Case::kRewritten}) {
    CAPTURE(static_cast<u32>(test));
    ALU color = VectorOp(ALUVectorOpcode::kMax, 0);
    color.export_data = true;
    color.vector_mask = test == Case::kPartial ? 0b0111 : 0b1111;
    color.predicated = test == Case::kPredicated;
    Program program;
    if (test == Case::kSameExec) {
      program.Add(Exec(0, 2, 0, true));
    } else {
      if (test == Case::kAfterJump) {
        program.Add(Jump(2, false, false, 5, true));
      }
      program.Add(test == Case::kConditional ? CondExec(5, true, 0, 1, Sequence({false}))
                                             : Exec(0, 1, 0));
      const bool writes_twice = test == Case::kSecondColor || test == Case::kRewritten;
      program.Add(Exec(1, writes_twice ? 2 : 1, 0, true));
    }
    program.AddBody(color);
    program.AddBody(ScalarOp(ALUScalarOpcode::kKillsGt));
    if (test == Case::kSecondColor || test == Case::kRewritten) {
      color.vector_dest = test == Case::kSecondColor ? 1 : 0;
      program.AddBody(color);
    }
    for (const bool trims : {true, false}) {
      CAPTURE(trims);
      const Emitted emitted = trims ? EmitTrimmed(program, Pixel()) : Emit(program, Pixel());
      REQUIRE(emitted.ok);
      CHECK_HAS(emitted.text, "bool sk = ");
      CHECK(Has(emitted.text, "discard;") == (test != Case::kLate));
    }
  }
}

REX_TEST_CASE("A kill in a vertex shader computes its result and discards nothing",
              "[gpu][shader][hlsl]") {
  const Emitted vector = Emit(One(VectorOp(ALUVectorOpcode::kKillGt)));
  REQUIRE(vector.ok);
  CHECK_STATEMENT(vector.text, "bool vk = any(rexFlush(r0) > rexFlush(r1));");
  CHECK_STATEMENT(vector.text, "v = (float4)(vk ? 1.0 : 0.0);");
  CHECK_LACKS(vector.text, "if (vk)");
  CHECK_LACKS(vector.text, "discard;");
  CHECK_LACKS(vector.text, "pixelKilled");
  const Emitted scalar = Emit(One(ScalarOp(ALUScalarOpcode::kKillsOne)));
  REQUIRE(scalar.ok);
  CHECK_STATEMENT(scalar.text, "bool sk = rexFlush(r1.x) == 1.0;");
  CHECK_STATEMENT(scalar.text, "s = sk ? 1.0 : 0.0;");
  CHECK_LACKS(scalar.text, "if (sk)");
  CHECK_LACKS(scalar.text, "discard;");
  CHECK_LACKS(scalar.text, "pixelKilled");
}

REX_TEST_CASE("A fast product of an operand with itself is a plain product",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src2_register = 0;
  const Emitted square = Emit(One(alu), Pixel());
  REQUIRE(square.ok);
  CHECK_STATEMENT(square.text, "v = r0 * r0;");

  alu.src2_swizzle = ALUSwizzle(kX, kZ, kY, kW);
  const Emitted mixed = Emit(One(alu), Pixel());
  REQUIRE(mixed.ok);
  CHECK_STATEMENT(mixed.text, "v.xw = r0.xw * r0.xzyw.xw;");
  CHECK_STATEMENT(mixed.text, "v.yz = rexMul(r0.yz, r0.xzyw.yz);");

  alu.src2_swizzle = ALUSwizzle(kX, kY, kZ, kW);
  alu.src2_negate = true;
  const Emitted negated = Emit(One(alu), Pixel());
  REQUIRE(negated.ok);
  CHECK_STATEMENT(negated.text, "v = rexMul(r0, -r0);");

  ALU scalar = ScalarOp(ALUScalarOpcode::kMuls);
  scalar.src3_swizzle = ScalarSwizzle(kX, kX);
  const Emitted squared = Emit(One(scalar), Pixel());
  REQUIRE(squared.ok);
  CHECK_STATEMENT(squared.text, "s = r1.x * r1.x;");
}

REX_TEST_CASE("A fast product with a normal literal tests the other operand alone",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMul);
  alu.src2_register = 7;
  alu.src2_temp = false;
  Fixture fixture = Pixel();
  fixture.floats = {{256 + 7, {0x40000000, 0x3F000000, 0xC0000000, 0x00800000}}};
  const Emitted normal = Emit(One(alu), fixture);
  REQUIRE(normal.ok);
  CHECK_STATEMENT(normal.text, "v = rexMulNormal(r0, c7);");

  // A zero and a denormal component keep the rule.
  fixture.floats = {{256 + 7, {0x40000000, 0x00000000, 0x007FFFFF, 0x3F000000}}};
  const Emitted mixed = Emit(One(alu), fixture);
  REQUIRE(mixed.ok);
  CHECK_STATEMENT(mixed.text, "v.xw = rexMulNormal(r0.xw, c7.xw);");
  CHECK_STATEMENT(mixed.text, "v.yz = rexMul(r0.yz, c7.yz);");
}

REX_TEST_CASE("The fast scalar operations of a pixel shader take the host forms",
              "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kAdds, "s = r1.x + r1.y;"},
      {ALUScalarOpcode::kSubs, "s = r1.x - r1.y;"},
      {ALUScalarOpcode::kAddsPrev, "s = r1.x + ps;"},
      {ALUScalarOpcode::kSubsPrev, "s = r1.x - ps;"},
      {ALUScalarOpcode::kMuls, "s = rexMul(r1.x, r1.y);"},
      {ALUScalarOpcode::kMulsPrev, "s = rexMul(r1.x, ps);"},
      {ALUScalarOpcode::kMulsPrev2,
       "s = (ps > -REX_FLT_MAX && r1.y > 0.0) ? rexMul(r1.x, ps) : -REX_FLT_MAX;"},
      {ALUScalarOpcode::kSeqs, "s = (r1.x == 0.0) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kSgts, "s = (r1.x > 0.0) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kSges, "s = (r1.x >= 0.0) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kSnes, "s = (!(r1.x == 0.0)) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kFrcs, "s = frac(r1.x);"},
      {ALUScalarOpcode::kTruncs, "s = trunc(r1.x);"},
      {ALUScalarOpcode::kFloors, "s = floor(r1.x);"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(ScalarOp(test.opcode)), Pixel());
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_HAS(emitted.text, "float s;");
    CHECK_HAS(emitted.text, "ps = s;");
    CHECK_LACKS(emitted.text, "asuint");
  }
}

REX_TEST_CASE("The fast scalar estimates take the host forms", "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kExp, "s = rexExp(r1.x);"},
      {ALUScalarOpcode::kLogc, "s = rexLogc(r1.x);"},
      {ALUScalarOpcode::kLog, "s = rexLog(r1.x);"},
      {ALUScalarOpcode::kRcpc, "s = rexRcpc(r1.x);"},
      {ALUScalarOpcode::kRcpf, "s = rexRcpf(r1.x);"},
      {ALUScalarOpcode::kRcp, "s = rexRcp(r1.x);"},
      {ALUScalarOpcode::kRsqc, "s = rexRsqc(r1.x);"},
      {ALUScalarOpcode::kRsqf, "s = rexRsqf(r1.x);"},
      {ALUScalarOpcode::kRsq, "s = rexRsq(r1.x);"},
      {ALUScalarOpcode::kSqrt, "s = sqrt(r1.x);"},
  };
  const ShaderBindingLayout layout = MakeReferenceLayout();
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted pixel = Emit(One(ScalarOp(test.opcode)), Pixel());
    REQUIRE(pixel.ok);
    CHECK_STATEMENT(pixel.text, test.expected);
    CHECK_STATEMENT(pixel.text, "float s;");
    CHECK_LACKS(pixel.text, "precise float s;");
    const Emitted vertex = Emit(One(ScalarOp(test.opcode)), Fixture{}, layout);
    REQUIRE(vertex.ok);
    CHECK_STATEMENT(vertex.text, test.expected);
    CHECK_STATEMENT(vertex.text, "precise float s;");
  }
}

REX_TEST_CASE("The exact scalar estimates replace the results that the console gives exactly",
              "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* host;
    const char* expected;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kExp, "exp2(sf)", "rexExpBits(asuint(sa), asuint(sr))"},
      {ALUScalarOpcode::kLogc, "log2(sf)",
       "rexLimitNegativeInfinityBits(rexLogBits(asuint(sa), asuint(sr)))"},
      {ALUScalarOpcode::kLog, "log2(sf)", "rexLogBits(asuint(sa), asuint(sr))"},
      {ALUScalarOpcode::kRcpc, "1.0 / sf",
       "rexLimitInfinityBits(rexRcpBits(asuint(sa), asuint(sr)))"},
      {ALUScalarOpcode::kRcpf, "1.0 / sf",
       "rexZeroInfinityBits(rexRcpBits(asuint(sa), asuint(sr)))"},
      {ALUScalarOpcode::kRcp, "1.0 / sf", "rexRcpBits(asuint(sa), asuint(sr))"},
      {ALUScalarOpcode::kRsqc, "1.0 / sq",
       "rexLimitInfinityBits(rexRsqBits(asuint(sa), asuint(sr)))"},
      {ALUScalarOpcode::kRsqf, "1.0 / sq",
       "rexZeroInfinityBits(rexRsqBits(asuint(sa), asuint(sr)))"},
      {ALUScalarOpcode::kRsq, "1.0 / sq", "rexRsqBits(asuint(sa), asuint(sr))"},
      {ALUScalarOpcode::kSqrt, "sqrt(sf)", "rexSqrtBits(asuint(sa), asuint(sr))"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    for (const bool pixel : {false, true}) {
      const Emitted emitted = EmitExact(One(ScalarOp(test.opcode)), pixel ? Pixel() : Fixture{});
      REQUIRE(emitted.ok);
      const std::string host = std::format("precise float sr = {};", test.host);
      const std::string result = std::format("s = asfloat({});", test.expected);
      CHECK(InOrder(emitted.text, {"float sa = r1.x;", "float sf = rexFlush(sa);", host, result}));
      for (const char* fast :
           {"rexRcp(", "rexRcpc(", "rexRsq(", "rexRsqc(", "rexLog(", "rexLogc(", "rexExp("}) {
        CHECK_LACKS(emitted.text, fast);
      }
    }
  }
}

REX_TEST_CASE("The sine and the cosine take the host functions in both modes and stages",
              "[gpu][shader][hlsl]") {
  for (const bool pixel : {false, true}) {
    const Fixture fixture = pixel ? Pixel() : Fixture{};
    for (const bool exact : {false, true}) {
      ShaderBindingLayout layout = MakeTestLayout();
      layout.accuracy.pixel_math = exact ? Accuracy::kExact : Accuracy::kFast;
      const Emitted sine = Emit(One(ScalarOp(ALUScalarOpcode::kSin)), fixture, layout);
      REQUIRE(sine.ok);
      CHECK_STATEMENT(sine.text, "s = sin(r1.x);");
      const Emitted cosine = Emit(One(ScalarOp(ALUScalarOpcode::kCos)), fixture, layout);
      REQUIRE(cosine.ok);
      CHECK_STATEMENT(cosine.text, "s = cos(r1.x);");
    }
  }
}

REX_TEST_CASE(
    "The scalar sums and products are the integer functions in a vertex shader and in exact mode",
    "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kAdds, "s = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));"},
      {ALUScalarOpcode::kSubs,
       "s = asfloat(rexAddBits(asuint(r1.x), (asuint(r1.y) ^ 0x80000000u)));"},
      {ALUScalarOpcode::kAddsPrev, "s = asfloat(rexAddBits(asuint(r1.x), asuint(ps)));"},
      {ALUScalarOpcode::kSubsPrev,
       "s = asfloat(rexAddBits(asuint(r1.x), (asuint(ps) ^ 0x80000000u)));"},
      {ALUScalarOpcode::kMuls, "s = asfloat(rexMulBits(asuint(r1.x), asuint(r1.y)));"},
      {ALUScalarOpcode::kMulsPrev, "s = asfloat(rexMulBits(asuint(r1.x), asuint(ps)));"},
  };
  struct Mode {
    bool is_exact;
    bool is_pixel;
  };
  for (const Mode mode : {Mode{false, false}, Mode{true, false}, Mode{true, true}}) {
    ShaderBindingLayout layout = MakeTestLayout();
    layout.accuracy.pixel_math = mode.is_exact ? Accuracy::kExact : Accuracy::kFast;
    const Fixture fixture = mode.is_pixel ? Pixel() : Fixture{};
    for (const Case& test : cases) {
      INFO(test.expected);
      const Emitted emitted = Emit(One(ScalarOp(test.opcode)), fixture, layout);
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text, test.expected);
      CHECK_LACKS(emitted.text, "precise float s;");
    }
    const Emitted previous = Emit(One(ScalarOp(ALUScalarOpcode::kMulsPrev2)), fixture, layout);
    REQUIRE(previous.ok);
    CHECK_STATEMENT(previous.text,
                    "s = (ps > -REX_FLT_MAX && rexFlush(r1.y) > 0.0) ? "
                    "asfloat(rexMulBits(asuint(r1.x), asuint(ps))) : -REX_FLT_MAX;");
  }
}

REX_TEST_CASE(
    "The reference header text holds the fast reciprocal, logarithm and exponent functions",
    "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK_LACKS(header, "rsqrt");
  CHECK_HAS(header, "float rexRcp(float a)\n{\n\treturn 1.0 / a;\n}\n");
  CHECK_HAS(header,
            "float rexRcpc(float a)\n{\n\treturn clamp(1.0 / a, -REX_FLT_MAX, REX_FLT_MAX);\n}\n");
  CHECK_HAS(header,
            "float rexRcpf(float a)\n{\n\tfloat result = 1.0 / a;\n\treturn isinf(result) ? 0.0 : "
            "result;\n}\n");
  CHECK_HAS(header, "float rexRsq(float a)\n{\n\treturn 1.0 / sqrt(a);\n}\n");
  CHECK_HAS(header,
            "float rexRsqc(float a)\n{\n\treturn clamp(1.0 / sqrt(a), -REX_FLT_MAX, "
            "REX_FLT_MAX);\n}\n");
  CHECK_HAS(header,
            "float rexRsqf(float a)\n{\n\tfloat result = 1.0 / sqrt(a);\n\treturn isinf(result) ? "
            "0.0 : result;\n}\n");
  CHECK_HAS(header, "float rexLog(float a)\n{\n\treturn log2(a);\n}\n");
  CHECK_HAS(header, "float rexLogc(float a)\n{\n\treturn max(log2(a), -REX_FLT_MAX);\n}\n");
  CHECK_HAS(header, "float rexExp(float a)\n{\n\treturn exp2(a);\n}\n");
  const std::span<const rex::xenos::ReferenceShaderFile> files =
      rex::xenos::GetReferenceShaderFiles();
  const auto arithmetic = std::ranges::find(files, rex::xenos::kReferenceShaderArithmeticName,
                                            &rex::xenos::ReferenceShaderFile::name);
  REQUIRE(arithmetic != files.end());
  CHECK_LACKS(std::string(arithmetic->text), "precise ");
}

REX_TEST_CASE("The scalar set predicate operations store the predicate", "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* expected;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kSetpEq, "bool sp = rexFlush(r1.x) == 0.0;"},
      {ALUScalarOpcode::kSetpNe, "bool sp = !(rexFlush(r1.x) == 0.0);"},
      {ALUScalarOpcode::kSetpGt, "bool sp = rexFlush(r1.x) > 0.0;"},
      {ALUScalarOpcode::kSetpGe, "bool sp = rexFlush(r1.x) >= 0.0;"},
      {ALUScalarOpcode::kSetpInv, "s = sp ? 0.0 : ((rexFlush(sa) == 0.0) ? 1.0 : sa);"},
      {ALUScalarOpcode::kSetpPop, "float st = asfloat(rexAddBits(asuint(r1.x), 0xBF800000u));"},
      {ALUScalarOpcode::kSetpRstr, "bool sp = rexFlush(sa) == 0.0;"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    const Emitted emitted = Emit(One(ScalarOp(test.opcode)));
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, test.expected);
    CHECK_HAS(emitted.text, "p0 = sp;");
  }
  const Emitted clear = Emit(One(ScalarOp(ALUScalarOpcode::kSetpClr)));
  REQUIRE(clear.ok);
  CHECK_HAS(clear.text, "s = REX_FLT_MAX;");
  CHECK_HAS(clear.text, "p0 = false;");
}

REX_TEST_CASE("The predicate of the vector operation stays beside a scalar set predicate",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kSetpGtPush);
  for (const ALUScalarOpcode opcode : {ALUScalarOpcode::kSetpEq, ALUScalarOpcode::kSetpClr}) {
    alu.scalar_opcode = opcode;
    const Emitted emitted = Emit(One(alu));
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, "p0 = vp;");
    CHECK(emitted.text.find("p0 = sp;") == std::string::npos);
    CHECK(emitted.text.find("p0 = false;") == emitted.text.rfind("p0 = false;"));
  }
}

REX_TEST_CASE("The scalar maxas operations set the address register", "[gpu][shader][hlsl]") {
  const Emitted rounded = Emit(One(ScalarOp(ALUScalarOpcode::kMaxAs)), Pixel());
  REQUIRE(rounded.ok);
  CHECK_STATEMENT(rounded.text, "a0 = rexAddress(floor(sa + 0.5));");
  const Emitted floored = Emit(One(ScalarOp(ALUScalarOpcode::kMaxAsf)), Pixel());
  REQUIRE(floored.ok);
  CHECK_STATEMENT(floored.text, "a0 = rexAddress(floor(sa));");
  const Emitted exact = Emit(One(ScalarOp(ALUScalarOpcode::kMaxAs)));
  REQUIRE(exact.ok);
  CHECK_STATEMENT(exact.text,
                  "a0 = rexAddress(floor(asfloat(rexAddBits(asuint(sa), 0x3F000000u))));");
  const Emitted exact_floored = Emit(One(ScalarOp(ALUScalarOpcode::kMaxAsf)));
  REQUIRE(exact_floored.ok);
  CHECK_STATEMENT(exact_floored.text, "a0 = rexAddress(floor(rexFlush(sa)));");
}

REX_TEST_CASE("A scalar operation with a constant takes the constant as its left operand",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_Scale", ConstantRegisterSet::kFloat, 4, 1}};
  ALU alu = ScalarOp(ALUScalarOpcode::kMulsc0);
  alu.src3_register = 4;
  alu.src3_temp = false;
  // The temporary register 4 sits in bits 2 to 5 of the swizzle field, its component y in bits 0
  // and 1, and the constant uses W.
  alu.src3_swizzle = 4u | kY | (((kX - 3) & 3u) << 6);
  const Emitted plain = Emit(One(alu), fixture);
  REQUIRE(plain.ok);
  CHECK_HAS(plain.text, "s = asfloat(rexMulBits(asuint(g_Scale.x), asuint(r");
  Fixture pixel_fixture = Pixel();
  pixel_fixture.constants = fixture.constants;
  const Emitted pixel = Emit(One(alu), pixel_fixture);
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text, "s = rexMul(g_Scale.x, r");
  const Emitted exact = EmitExact(One(alu), pixel_fixture);
  REQUIRE(exact.ok);
  CHECK_HAS(exact.text, "s = asfloat(rexMulBits(asuint(g_Scale.x), asuint(r");
}

REX_TEST_CASE("A constant with the name of a local takes the name of its register",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"s", ConstantRegisterSet::kFloat, 4, 1}};
  ALU scalar = ScalarOp(ALUScalarOpcode::kMulsc0);
  scalar.src3_register = 4;
  scalar.src3_temp = false;
  scalar.src3_swizzle = 4u | kY | (((kX - 3) & 3u) << 6);
  const Emitted multiply = Emit(One(scalar), fixture);
  REQUIRE(multiply.ok);
  CHECK_HAS(multiply.text, "s = asfloat(rexMulBits(asuint(c4.x), asuint(r");
  CHECK_STATEMENT(multiply.text, "float4 c4 : packoffset(c4);");
  CHECK_LACKS(multiply.text, "float4 s :");

  fixture.constants = {{"v", ConstantRegisterSet::kFloat, 6, 1}};
  ALU vector = VectorOp(ALUVectorOpcode::kAdd);
  vector.src1_register = 6;
  vector.src1_temp = false;
  const Emitted add = Emit(One(vector), fixture);
  REQUIRE(add.ok);
  CHECK_HAS(add.text, "v = asfloat(rexAddBits(asuint(c6), ");
  CHECK_STATEMENT(add.text, "float4 c6 : packoffset(c6);");
  CHECK_LACKS(add.text, "float4 v :");
}

REX_TEST_CASE("Constant names that the emitted code or HLSL holds take the register",
              "[gpu][shader][hlsl]") {
  ALU vector = VectorOp(ALUVectorOpcode::kAdd);
  vector.src1_register = 9;
  vector.src1_temp = false;
  for (const char* name : {"c4", "r0", "float4", "register", "saturate", "oTexCoord1", "rexMul",
                           "element2", "g_PushConstants", "x", "xyz", "value", "textureIndex",
                           "vertexIndex3", "g_VertexElements", "row"}) {
    CAPTURE(name);
    Fixture fixture;
    fixture.constants = {{name, ConstantRegisterSet::kFloat, 9, 1}};
    const Emitted emitted = Emit(One(vector), fixture);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, "float4 c9 : packoffset(c9);");
  }
  for (const char* name : {"c9", "g_Scale", "vs", "float5", "iTexCoord"}) {
    CAPTURE(name);
    Fixture fixture;
    fixture.constants = {{name, ConstantRegisterSet::kFloat, 9, 1}};
    const Emitted emitted = Emit(One(vector), fixture);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, std::format("float4 {} : packoffset(c9);", name));
  }
}

REX_TEST_CASE("A constant form with equal components reads the register for both operands",
              "[gpu][shader][hlsl]") {
  ALU alu;
  alu.scalar_opcode = ALUScalarOpcode::kMulsc1;
  alu.scalar_dest = 2;
  alu.scalar_mask = 0b0001;
  alu.src3_register = 5;
  alu.src3_temp = false;
  // The constant component is the W slot and the register component the X slot. Bit 2 of the
  // swizzle field and the low bit of the opcode select register 5.
  constexpr u32 kRegisterBit2 = 1u << 2;
  alu.src3_swizzle = ALUSwizzle(kY, kY, kZ, kY) | kRegisterBit2;
  const Emitted equal = Emit(One(alu), Pixel());
  REQUIRE(equal.ok);
  CHECK_HAS(equal.text, "s = r5.y * r5.y;");
  alu.src3_swizzle = ALUSwizzle(kX, kY, kZ, kY) | kRegisterBit2;
  const Emitted other = Emit(One(alu), Pixel());
  REQUIRE(other.ok);
  CHECK_HAS(other.text, "rexMul(c5.y, ");
}

REX_TEST_CASE("A two operand scalar operation beside mad takes b from the third swizzle slot",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMad);
  alu.scalar_opcode = ALUScalarOpcode::kMaxs;
  alu.scalar_dest = 3;
  alu.scalar_mask = 0b0001;
  alu.src3_swizzle = ALUSwizzle(kX, kY, kZ, kW);
  const Emitted vertex = Emit(One(alu));
  REQUIRE(vertex.ok);
  CHECK_STATEMENT(vertex.text, "float sa = r2.w;");
  CHECK_STATEMENT(vertex.text, "float sb = r2.z;");
  const Emitted pixel = Emit(One(alu), Pixel());
  REQUIRE(pixel.ok);
  CHECK_LACKS(pixel.text, "r2.z");
  alu.vector_opcode = ALUVectorOpcode::kAdd;
  const Emitted add = Emit(One(alu));
  REQUIRE(add.ok);
  CHECK_STATEMENT(add.text, "float sb = r2.x;");
}

REX_TEST_CASE("Both halves of a paired instruction compute before either is stored",
              "[gpu][shader][hlsl]") {
  ALU alu = VectorOp(ALUVectorOpcode::kMul, 1, 0b1111);
  alu.scalar_opcode = ALUScalarOpcode::kAdds;
  alu.scalar_dest = 3;
  alu.scalar_mask = 0b0001;
  alu.src3_register = 1;
  alu.src3_swizzle = ScalarSwizzle(kX, kY);
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  const size_t scalar = emitted.text.find("s = asfloat(rexAddBits(asuint(r1.x), asuint(r1.y)));");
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
  ALU alu = ScalarOp(ALUScalarOpcode::kMuls);
  alu.vector_opcode = ALUVectorOpcode::kMax;
  alu.vector_mask = 0;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "s = asfloat(rexMulBits(asuint(r1.x), asuint(r1.y)));");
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
    const Emitted emitted = Emit(One(ScalarOp(ALUScalarOpcode::kAdds, 2, test.mask)));
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_STATEMENT(emitted.text, "ps = s;");
    CHECK_LACKS(emitted.text, "= s.");
  }
}

REX_TEST_CASE("A clamped scalar result saturates the value once", "[gpu][shader][hlsl]") {
  ALU alu = ScalarOp(ALUScalarOpcode::kAdds, 2, 0b0110);
  alu.scalar_clamp = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"s = rexSaturate(s);", "r2.yz = s;", "ps = s;"}));
  const Emitted pixel = Emit(One(alu), Pixel());
  REQUIRE(pixel.ok);
  CHECK(InOrder(pixel.text, {"s = saturate(s);", "r2.yz = s;", "ps = s;"}));
  // Nothing reads the previous scalar, so the store saturates.
  alu.export_data = true;
  const Emitted trimmed = EmitTrimmed(One(alu), Pixel());
  REQUIRE(trimmed.ok);
  CHECK_STATEMENT(trimmed.text, "oC0.yz = saturate(r1.x + r1.y);");
}

REX_TEST_CASE("A predicated scalar operation writes the previous scalar outside its predicate",
              "[gpu][shader][hlsl]") {
  ALU alu = ScalarOp(ALUScalarOpcode::kSetpGt);
  alu.vector_opcode = ALUVectorOpcode::kMul;
  alu.vector_dest = 3;
  alu.src2_register = 1;
  alu.vector_mask = 0b1111;
  alu.predicated = true;
  alu.predicate_condition = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"float s;", "s = sp ? 0.0 : 1.0;", "if (p0)", "{",
                               "v = asfloat(rexMulBits(asuint(r0), asuint(r1)));", "r3.xyzw = v;",
                               "r2.x = s;", "p0 = sp;", "}", "ps = s;", "}"}));
}

REX_TEST_CASE("A saturated retain_prev saturates the previous scalar", "[gpu][shader][hlsl]") {
  ALU alu;
  alu.scalar_opcode = ALUScalarOpcode::kRetainPrev;
  alu.scalar_clamp = true;
  const Emitted emitted = Emit(One(alu));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text, {"s = ps;", "s = rexSaturate(s);", "ps = s;"}));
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
    ALU alu;
    alu.scalar_opcode = ALUScalarOpcode::kRetainPrev;
    alu.scalar_dest = 2;
    alu.scalar_mask = test.mask;
    const Emitted emitted = Emit(One(alu));
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text, test.expected);
    CHECK_LACKS(emitted.text, "ps.");
  }
}

REX_TEST_CASE("A scalar result into a pixel color output stores one value", "[gpu][shader][hlsl]") {
  ALU alu = ScalarOp(ALUScalarOpcode::kAdds, 0, 0b1100);
  alu.export_data = true;
  const Emitted emitted = Emit(One(alu), Pixel());
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "oC0.zw = s;");
}

REX_TEST_CASE("A vector result selects its components by swizzle", "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd, 2, 0b0110)));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "r2.yz = v.yz;");
}

REX_TEST_CASE("The reference header uses no infinity macro the language lacks",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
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
    ALU alu = VectorOp(ALUVectorOpcode::kMul);
    alu.src1_register = 21;
    alu.src1_temp = false;
    alu.src2_register = 20;
    alu.src2_temp = false;
    const Emitted emitted = Emit(One(alu), fixture);
    REQUIRE(emitted.ok);
    CHECK_STATEMENT(emitted.text,
                    "v = asfloat(rexMulBits(asuint(g_mWorld(1)), asuint(g_mWorld(0))));");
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
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 21;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "v = asfloat(rexAddBits(asuint(rexReadConstantFile(a0 + 21)), asuint(r1)));");
  CHECK_LACKS(emitted.text, "edgeColor");
  CHECK_LACKS(emitted.text, "g_mWorld");
}

REX_TEST_CASE("Two arrays that overlap in part are refused with both names",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.constants = {{"g_First", ConstantRegisterSet::kFloat, 10, 4},
                       {"g_Second", ConstantRegisterSet::kFloat, 12, 4}};
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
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
  ALU alu = VectorOp(ALUVectorOpcode::kAdd);
  alu.src1_register = 11;
  alu.src1_temp = false;
  const Emitted emitted = Emit(One(alu), fixture);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "float4 g_First[4] : packoffset(c10);");
  CHECK_LACKS(emitted.text, "g_Second");
}

namespace {

/** The stage and the arithmetic mode of an emitted shader. */
struct FlushMode {
  bool is_exact;
  bool is_pixel;
  /** True when the shader flushes the operands of its compares. */
  bool flushes;
};

constexpr FlushMode kFlushModes[] = {
    {false, false, true},
    {false, true, false},
    {true, false, true},
    {true, true, true},
};

Emitted EmitInMode(const Program& program, const FlushMode& mode) {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.accuracy.pixel_math = mode.is_exact ? Accuracy::kExact : Accuracy::kFast;
  return Emit(program, mode.is_pixel ? Pixel() : Fixture{}, layout);
}

}  // namespace

REX_TEST_CASE(
    "The vector compares, moves and rounding read flushed operands where the shader flushes",
    "[gpu][shader][hlsl]") {
  struct Case {
    ALUVectorOpcode opcode;
    const char* flushed;
    const char* host;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kSeq, "v = float4(rexFlush(r0) == rexFlush(r1));", "v = float4(r0 == r1);"},
      {ALUVectorOpcode::kSgt, "v = float4(rexFlush(r0) > rexFlush(r1));", "v = float4(r0 > r1);"},
      {ALUVectorOpcode::kSge, "v = float4(rexFlush(r0) >= rexFlush(r1));", "v = float4(r0 >= r1);"},
      {ALUVectorOpcode::kSne, "v = float4(!(rexFlush(r0) == rexFlush(r1)));",
       "v = float4(!(r0 == r1));"},
      {ALUVectorOpcode::kFrc, "v = asfloat(rexFrcBits(asuint(r0)));", "v = frac(r0);"},
      {ALUVectorOpcode::kFloor, "v = floor(rexFlush(r0));", "v = floor(r0);"},
      {ALUVectorOpcode::kTrunc, "v = trunc(r0);", "v = trunc(r0);"},
      {ALUVectorOpcode::kCndEq, "v = select(rexFlush(r0) == 0.0, r1, r2);",
       "v = select(r0 == 0.0, r1, r2);"},
      {ALUVectorOpcode::kCndGe, "v = select(rexFlush(r0) >= 0.0, r1, r2);",
       "v = select(r0 >= 0.0, r1, r2);"},
      {ALUVectorOpcode::kCndGt, "v = select(rexFlush(r0) > 0.0, r1, r2);",
       "v = select(r0 > 0.0, r1, r2);"},
      {ALUVectorOpcode::kKillGt, "bool vk = any(rexFlush(r0) > rexFlush(r1));",
       "bool vk = any(r0 > r1);"},
  };
  for (const Case& test : cases) {
    for (const FlushMode& mode : kFlushModes) {
      const char* const expected = mode.flushes ? test.flushed : test.host;
      INFO(expected);
      const Emitted emitted = EmitInMode(One(VectorOp(test.opcode)), mode);
      REQUIRE(emitted.ok);
      CHECK_STATEMENT(emitted.text, expected);
    }
  }
}

REX_TEST_CASE("The vector max and min select the unflushed operand by the flushed compare",
              "[gpu][shader][hlsl]") {
  for (const FlushMode& mode : kFlushModes) {
    for (const bool is_max : {true, false}) {
      const Emitted emitted =
          EmitInMode(One(VectorOp(is_max ? ALUVectorOpcode::kMax : ALUVectorOpcode::kMin)), mode);
      REQUIRE(emitted.ok);
      if (mode.flushes) {
        CHECK_STATEMENT(emitted.text, "float4 va = r0;");
        CHECK_STATEMENT(emitted.text, "float4 vb = r1;");
        CHECK_STATEMENT(emitted.text, is_max ? "v = select(rexFlush(va) >= rexFlush(vb), va, vb);"
                                             : "v = select(rexFlush(va) < rexFlush(vb), va, vb);");
      } else {
        CHECK_STATEMENT(emitted.text, is_max ? "v = rexMax(r0, r1);" : "v = rexMin(r0, r1);");
      }
    }
  }
}

REX_TEST_CASE("The scalar compares, rounding and set predicates read flushed operands",
              "[gpu][shader][hlsl]") {
  struct Case {
    ALUScalarOpcode opcode;
    const char* flushed;
    const char* host;
  };
  const Case cases[] = {
      {ALUScalarOpcode::kSeqs, "s = (rexFlush(r1.x) == 0.0) ? 1.0 : 0.0;",
       "s = (r1.x == 0.0) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kSnes, "s = (!(rexFlush(r1.x) == 0.0)) ? 1.0 : 0.0;",
       "s = (!(r1.x == 0.0)) ? 1.0 : 0.0;"},
      {ALUScalarOpcode::kFrcs, "s = asfloat(rexFrcBits(asuint(r1.x)));", "s = frac(r1.x);"},
      {ALUScalarOpcode::kFloors, "s = floor(rexFlush(r1.x));", "s = floor(r1.x);"},
      {ALUScalarOpcode::kTruncs, "s = trunc(r1.x);", "s = trunc(r1.x);"},
      {ALUScalarOpcode::kSetpGe, "bool sp = rexFlush(r1.x) >= 0.0;", "bool sp = r1.x >= 0.0;"},
      {ALUScalarOpcode::kSetpInv, "bool sp = rexFlush(sa) == 1.0;", "bool sp = sa == 1.0;"},
      {ALUScalarOpcode::kSetpRstr, "bool sp = rexFlush(sa) == 0.0;", "bool sp = sa == 0.0;"},
      {ALUScalarOpcode::kSetpPop, "float st = asfloat(rexAddBits(asuint(r1.x), 0xBF800000u));",
       "float st = r1.x - 1.0;"},
      {ALUScalarOpcode::kKillsGe, "bool sk = rexFlush(r1.x) >= 0.0;", "bool sk = r1.x >= 0.0;"},
      {ALUScalarOpcode::kMulsPrev2, "(ps > -REX_FLT_MAX && rexFlush(r1.y) > 0.0) ? ",
       "(ps > -REX_FLT_MAX && r1.y > 0.0) ? "},
  };
  for (const Case& test : cases) {
    for (const FlushMode& mode : kFlushModes) {
      const char* const expected = mode.flushes ? test.flushed : test.host;
      INFO(expected);
      const Emitted emitted = EmitInMode(One(ScalarOp(test.opcode)), mode);
      REQUIRE(emitted.ok);
      CHECK_HAS(emitted.text, expected);
    }
  }
}

REX_TEST_CASE("The scalar max and min select the unflushed operand by the flushed compare",
              "[gpu][shader][hlsl]") {
  for (const FlushMode& mode : kFlushModes) {
    for (const bool is_max : {true, false}) {
      const Emitted emitted =
          EmitInMode(One(ScalarOp(is_max ? ALUScalarOpcode::kMaxs : ALUScalarOpcode::kMins)), mode);
      REQUIRE(emitted.ok);
      if (mode.flushes) {
        CHECK_STATEMENT(emitted.text, "float sa = r1.x;");
        CHECK_STATEMENT(emitted.text, "float sb = r1.y;");
        CHECK_STATEMENT(emitted.text, is_max ? "s = select(rexFlush(sa) >= rexFlush(sb), sa, sb);"
                                             : "s = select(rexFlush(sa) < rexFlush(sb), sa, sb);");
      } else {
        CHECK_STATEMENT(emitted.text,
                        is_max ? "s = rexMax(r1.x, r1.y);" : "s = rexMin(r1.x, r1.y);");
      }
    }
  }
}

REX_TEST_CASE("The address floors flush only the maxasf operand", "[gpu][shader][hlsl]") {
  for (const FlushMode& mode : kFlushModes) {
    const Emitted maxa = EmitInMode(One(VectorOp(ALUVectorOpcode::kMaxA)), mode);
    REQUIRE(maxa.ok);
    CHECK_LACKS(maxa.text, "floor(rexFlush(");
    const Emitted maxas = EmitInMode(One(ScalarOp(ALUScalarOpcode::kMaxAs)), mode);
    REQUIRE(maxas.ok);
    CHECK_LACKS(maxas.text, "floor(rexFlush(");
    if (mode.flushes) {
      CHECK_STATEMENT(maxas.text, "s = select(rexFlush(sa) >= rexFlush(sb), sa, sb);");
    } else {
      CHECK_STATEMENT(maxas.text, "s = rexMax(sa, r1.y);");
    }
    const Emitted maxasf = EmitInMode(One(ScalarOp(ALUScalarOpcode::kMaxAsf)), mode);
    REQUIRE(maxasf.ok);
    CHECK_STATEMENT(maxasf.text, mode.flushes ? "a0 = rexAddress(floor(rexFlush(sa)));"
                                              : "a0 = rexAddress(floor(sa));");
  }
}

REX_TEST_CASE("The cube operation flushes the compare components and not the results",
              "[gpu][shader][hlsl]") {
  for (const FlushMode& mode : kFlushModes) {
    const Emitted emitted = EmitInMode(One(VectorOp(ALUVectorOpcode::kCube)), mode);
    REQUIRE(emitted.ok);
    if (!mode.flushes) {
      CHECK_STATEMENT(emitted.text, "v = cube(float4((r0).zwx, 0.0));");
    } else {
      CHECK_STATEMENT(emitted.text,
                      "v = cube(va, asfloat(asuint(va) ^ 0x80000000u), rexFlush(va), "
                      "asfloat(rexMulBits(asuint(va), asuint((float4)2.0))).xyz);");
    }
  }
}

REX_TEST_CASE("An ALU operation with no known opcode is refused", "[gpu][shader][hlsl]") {
  for (const u32 opcode : {30u, 31u}) {
    INFO(opcode);
    const Emitted vector = Emit(One(VectorOp(static_cast<ALUVectorOpcode>(opcode))));
    CHECK_FALSE(vector.ok);
    CHECK(vector.error == "an unknown ALU vector operation");
  }
  for (const u32 opcode : {41u, 51u, 63u}) {
    INFO(opcode);
    const Emitted scalar = Emit(One(ScalarOp(static_cast<ALUScalarOpcode>(opcode))));
    CHECK_FALSE(scalar.ok);
    CHECK(scalar.error == "an unknown ALU scalar operation");
  }
}
