/**
 * @file        tests/unit/gpu/hlsl_translator_flow_test.cpp
 * @brief       Predicates, jumps and loops of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

using namespace hlsl_translator_test;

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

REX_TEST_CASE("An exec of the program counter loop keeps its declarations in a scope of its own",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  // Two control flow pairs come before the vertex fetch.
  fixture.elements = {{ShaderUsage::kTexCoord, 1, 2}};
  ShaderBindingLayout layout = MakeTestLayout();
  for (auto& input : layout.vertex_inputs) {
    if (input.usage == ShaderUsage::kTexCoord && input.usage_index == 1) {
      input.format = rex::xenos::VertexFormat::k_32_32_FLOAT;
      input.swizzle = "xy01";
    }
  }
  VtxFetchFields fetch;
  fetch.destination = 3;
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Jump(1, false, false, 1, true));
  program.Add(Exec(2, 1, Sequence({false}), true));
  program.AddBody(fetch);
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 2));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 4));
  const Emitted emitted = Emit(program, fixture, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "\t\tcase 0:\n\t\t\t{\n\t\t\t\tconst float2 element2 = iTexCoord1;\n");
  CHECK_HAS(emitted.text, "\t\t\t}\n\t\tcase 1:\n\t\t\t{\n");
  CHECK_HAS(emitted.text, "\t\t\t\tbreak;\n\t\t\t}\n");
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
  // The count is tested before the push. A skipped loop leaves the stacks as they are.
  CHECK(InOrder(emitted.text, {"uint count = uint(loopConstant.x) & 0xFFu;", "if (count == 0u)",
                               "pc = 4u;", "continue;", "loopCount = uint4(count, loopCount.xyz);",
                               "loopAddress = int4(loopConstant.y & 0xFF, loopAddress.xyz);"}));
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
  ShaderBindingLayout layout = MakeTestLayout();
  layout.loop_constant_expression = "g_LoopConstants[{index}]";
  const Emitted emitted = Emit(program, Fixture{}, layout);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "(uint(g_LoopConstants[5].x) & 0xFFu)");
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
