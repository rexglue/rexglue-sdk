/**
 * @file        tests/unit/gpu/hlsl_alu_code_emitter_test.cpp
 * @brief       The HLSL code emitter and the console arithmetic functions it writes.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cctype>
#include <format>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "console_records.h"
#include "reference_shader.h"
#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/alu_estimate_code.h"
#include "xenos/shader/alu_flush_code.h"
#include "xenos/shader/alu_precision.h"
#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/interpreter.h"
#include "xenos/shader/shader.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u64;
namespace alu = rex::gpu::alu;
using Emitter = rex::gpu::HLSLShaderTranslator::ALUCodeEmitter;

/** Calculates the steps of the HLSL emitter on the CPU, the high product from 16 bit halves. */
class HostALUCodeEmitter : public rex::gpu::fetch::HostCodeEmitter {
 public:
  Value Int(alu::IntOp op, Value a, Value b) {
    if (op == alu::IntOp::kMultiplyHigh) {
      return rex::gpu::EmitMultiplyHigh(*this, a, b);
    }
    return rex::gpu::fetch::HostCodeEmitter::Int(op, a, b);
  }
  Value MultiplyLow(Value a, Value b) const { return a * b; }
  Value Logical(alu::BoolOp op, Value a, Value b) const {
    return op == alu::BoolOp::kAnd ? (a & b) : (a | b);
  }
};

/**
 * Zeros, denormals, the smallest and the largest normal numbers, numbers that overflow when
 * combined, infinities and NaNs. The dot products below add a first and a third term that cancel.
 */
constexpr u32 kEdgeBits[] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x80800000u,
    0x3F800000u, 0xBF800000u, 0x3F800001u, 0xBF7FFFFFu, 0x7F7FFFFFu, 0xFF7FFFFFu,
    0x7F000001u, 0xFEFFFFFFu, 0x5F800000u, 0x1F800000u, 0x7F800000u, 0xFF800000u,
    0x7FC00000u, 0xFFC12345u, 0x7F800001u, 0x0D000001u, 0x8C7FFFFFu, 0x41200000u,
};

/** The text of the function of the reference header with a signature, to its closing brace. */
std::string GetFunction(std::string_view signature) {
  const std::string_view header = rex::test::GetReferenceShaderText();
  const std::string start = std::string(signature) + "\n{\n";
  const size_t begin = header.find(start);
  REQUIRE(begin != std::string_view::npos);
  const size_t end = header.find("\n}\n", begin);
  REQUIRE(end != std::string_view::npos);
  return std::string(header.substr(begin, end + 3 - begin));
}

/**
 * True when every statement of a generated function declares one temporary from parameters,
 * literals and temporaries declared above it, and the function returns a declared temporary.
 */
bool IsStraightLine(const std::string& function, std::string_view parameters) {
  std::set<std::string> declared;
  size_t start = function.find("{\n") + 2;
  bool returned = false;
  while (start < function.size()) {
    const size_t end = function.find('\n', start);
    const std::string line = function.substr(start, end - start);
    start = end + 1;
    if (line == "}") {
      break;
    }
    if (returned || line.size() < 2 || line[0] != '\t' || line.back() != ';') {
      return false;
    }
    std::string name;
    size_t at = 1;
    if (line.starts_with("\treturn ")) {
      returned = true;
      at = 8;
    } else {
      const bool is_uint = line.starts_with("\tuint t");
      if (!is_uint && !line.starts_with("\tbool t")) {
        return false;
      }
      const size_t assign = line.find(" = ");
      if (assign == std::string::npos) {
        return false;
      }
      name = line.substr(6, assign - 6);
      at = assign + 3;
    }
    while (at < line.size()) {
      const auto character = static_cast<unsigned char>(line[at]);
      if (std::isdigit(character)) {
        at = line.find_first_not_of("0123456789xABCDEFu", at);
        continue;
      }
      if (!std::isalpha(character)) {
        ++at;
        continue;
      }
      size_t word_end = at;
      while (word_end < line.size() && std::isalnum(static_cast<unsigned char>(line[word_end]))) {
        ++word_end;
      }
      const std::string word = line.substr(at, word_end - at);
      at = word_end;
      const bool is_temporary =
          word.size() > 1 && word[0] == 't' && std::isdigit(static_cast<unsigned char>(word[1]));
      if (is_temporary && !declared.contains(word)) {
        return false;
      }
      if (word.size() == 1 && parameters.find(word[0]) == std::string_view::npos &&
          std::string_view("xyzw").find(word[0]) == std::string_view::npos) {
        return false;
      }
    }
    if (!name.empty() && !declared.insert(name).second) {
      return false;
    }
  }
  return returned;
}

}  // namespace

REX_TEST_CASE("The HLSL code emitter declares one temporary for each step", "[gpu][shader][hlsl]") {
  std::string lines;
  Emitter emitter(lines);
  CHECK(emitter.Constant(0x7F800000u) == "0x7F800000u");
  CHECK(emitter.Constant(23) == "0x00000017u");
  CHECK(emitter.Int(alu::IntOp::kAnd, "a", "b") == "t0");
  CHECK(emitter.Int(alu::IntOp::kOr, "a", "b") == "t1");
  CHECK(emitter.Int(alu::IntOp::kXor, "a", "b") == "t2");
  CHECK(emitter.Int(alu::IntOp::kShiftLeft, "a", "b") == "t3");
  CHECK(emitter.Int(alu::IntOp::kShiftRight, "a", "b") == "t4");
  CHECK(emitter.Int(alu::IntOp::kAdd, "a", "b") == "t5");
  CHECK(emitter.Int(alu::IntOp::kSubtract, "a", "b") == "t6");
  CHECK(emitter.Int(alu::IntOp::kMin, "a", "b") == "t7");
  CHECK(emitter.Int(alu::IntOp::kMax, "a", "b") == "t8");
  CHECK(emitter.Int(alu::IntOp::kSignedShiftRight, "a", "b") == "t9");
  CHECK(emitter.Int(alu::IntOp::kSignedMax, "a", "b") == "t10");
  CHECK(emitter.MultiplyLow("a", "b") == "t11");
  CHECK(emitter.Compare(alu::IntCompare::kEqual, "a", "b") == "t12");
  CHECK(emitter.Compare(alu::IntCompare::kNotEqual, "a", "b") == "t13");
  CHECK(emitter.Compare(alu::IntCompare::kLess, "a", "b") == "t14");
  CHECK(emitter.Compare(alu::IntCompare::kGreater, "a", "b") == "t15");
  CHECK(emitter.Compare(alu::IntCompare::kSignedGreaterEqual, "a", "b") == "t16");
  CHECK(emitter.Select("t12", "a", "b") == "t17");
  CHECK(emitter.HighestBit("a") == "t18");
  CHECK(emitter.Logical(alu::BoolOp::kAnd, "t12", "t13") == "t19");
  CHECK(emitter.Logical(alu::BoolOp::kOr, "t12", "t13") == "t20");
  const std::array<std::string_view, 2> arguments = {"a", "t20"};
  CHECK(emitter.Call("rexFunction", arguments) == "t21");
  CHECK(lines ==
        "\tuint t0 = a & b;\n"
        "\tuint t1 = a | b;\n"
        "\tuint t2 = a ^ b;\n"
        "\tuint t3 = a << b;\n"
        "\tuint t4 = a >> b;\n"
        "\tuint t5 = a + b;\n"
        "\tuint t6 = a - b;\n"
        "\tuint t7 = min(a, b);\n"
        "\tuint t8 = max(a, b);\n"
        "\tuint t9 = (uint)((int)a >> (int)b);\n"
        "\tuint t10 = (uint)max((int)a, (int)b);\n"
        "\tuint t11 = a * b;\n"
        "\tbool t12 = a == b;\n"
        "\tbool t13 = a != b;\n"
        "\tbool t14 = a < b;\n"
        "\tbool t15 = a > b;\n"
        "\tbool t16 = (int)a >= (int)b;\n"
        "\tuint t17 = t12 ? a : b;\n"
        "\tuint t18 = (uint)firstbithigh(a);\n"
        "\tbool t19 = t12 && t13;\n"
        "\tbool t20 = t12 || t13;\n"
        "\tuint t21 = rexFunction(a, t20);\n");
}

REX_TEST_CASE("The HLSL code emitter writes the high product from 16 bit halves",
              "[gpu][shader][hlsl]") {
  std::string lines;
  Emitter emitter(lines);
  CHECK(emitter.Int(alu::IntOp::kMultiplyHigh, "a", "b") == "t18");
  CHECK(lines ==
        "\tuint t0 = a & 0x0000FFFFu;\n"
        "\tuint t1 = a >> 0x00000010u;\n"
        "\tuint t2 = b & 0x0000FFFFu;\n"
        "\tuint t3 = b >> 0x00000010u;\n"
        "\tuint t4 = t0 * t2;\n"
        "\tuint t5 = t0 * t3;\n"
        "\tuint t6 = t1 * t2;\n"
        "\tuint t7 = t1 * t3;\n"
        "\tuint t8 = t4 >> 0x00000010u;\n"
        "\tuint t9 = t5 & 0x0000FFFFu;\n"
        "\tuint t10 = t6 & 0x0000FFFFu;\n"
        "\tuint t11 = t8 + t9;\n"
        "\tuint t12 = t11 + t10;\n"
        "\tuint t13 = t5 >> 0x00000010u;\n"
        "\tuint t14 = t6 >> 0x00000010u;\n"
        "\tuint t15 = t12 >> 0x00000010u;\n"
        "\tuint t16 = t7 + t13;\n"
        "\tuint t17 = t16 + t14;\n"
        "\tuint t18 = t17 + t15;\n");

  constexpr u32 kFactors[] = {0u,          1u,          2u,          0xFFFFu,     0x10000u,
                              0x10001u,    0x7FFFFFFFu, 0x80000000u, 0xFFFF0000u, 0xFFFFFFFFu,
                              0x80000100u, 0x01FFFFFEu, 0xFFFFFF00u, 0x12345678u, 0x9ABCDEF0u};
  HostALUCodeEmitter host;
  u32 mismatches = 0;
  for (const u32 a : kFactors) {
    for (const u32 b : kFactors) {
      mismatches += static_cast<u32>(rex::gpu::EmitMultiplyHigh(host, a, b) !=
                                     static_cast<u32>((u64{a} * b) >> 32));
    }
  }
  CHECK(mismatches == 0);
}

REX_TEST_CASE("The reference header holds the generated console sum functions",
              "[gpu][shader][hlsl]") {
  const std::string& header = rex::test::GetReferenceShaderText();
  CHECK(header.find("#ifndef REXGLUE_SHADER_ALU_FUNCTIONS") > header.find("int rexAddress("));
  CHECK(header.find("uint64_t", header.find("#ifndef REXGLUE_SHADER_ALU_FUNCTIONS")) ==
        std::string::npos);
  struct Case {
    const char* signature;
    const char* parameters;
    /** True when the result is normalized by its highest set bit. A product takes a fixed shift. */
    bool finds_highest_bit;
  };
  const Case cases[] = {
      {"uint rexAddBits(uint a, uint b)", "ab", true},
      {"uint rexMulBits(uint a, uint b)", "ab", false},
      {"uint rexMadBits(uint a, uint b, uint c)", "abc", true},
      {"uint rexFrcBits(uint a)", "a", true},
      {"uint rexSaturateBits(uint a)", "a", false},
      {"uint rexRcpBits(uint a, uint b)", "ab", false},
      {"uint rexRsqBits(uint a, uint b)", "ab", false},
      {"uint rexSqrtBits(uint a, uint b)", "ab", false},
      {"uint rexLogBits(uint a, uint b)", "ab", false},
      {"uint rexExpBits(uint a, uint b)", "ab", false},
      {"uint rexDot2Bits(uint2 a, uint2 b, uint c)", "abc", true},
      {"uint rexDot3Bits(uint3 a, uint3 b)", "ab", true},
      {"uint rexDot4Bits(uint4 a, uint4 b)", "ab", true},
  };
  for (const Case& test : cases) {
    INFO(test.signature);
    const std::string function = GetFunction(test.signature);
    INFO(function);
    CHECK(IsStraightLine(function, test.parameters));
    CHECK((function.find("firstbithigh") != std::string::npos) == test.finds_highest_bit);
  }
  CHECK(GetFunction("uint4 rexMadBits(uint4 a, uint4 b, uint4 c)") ==
        "uint4 rexMadBits(uint4 a, uint4 b, uint4 c)\n"
        "{\n"
        "\treturn uint4(rexMadBits(a.x, b.x, c.x), rexMadBits(a.y, b.y, c.y), rexMadBits(a.z, b.z, "
        "c.z), "
        "rexMadBits(a.w, b.w, c.w));\n"
        "}\n");
  CHECK(GetFunction("uint4 rexAddBits(uint4 a, uint4 b)").find("rexAddBits(a.w, b.w)") !=
        std::string::npos);
  CHECK(GetFunction("uint4 rexMulBits(uint4 a, uint4 b)").find("rexMulBits(a.w, b.w)") !=
        std::string::npos);
}

REX_TEST_CASE("The steps of the HLSL sum functions give the console sums and products",
              "[gpu][shader][hlsl]") {
  HostALUCodeEmitter host;
  alu::SumCodeEmitter sums(host);
  const size_t count = std::size(kEdgeBits);
  u32 mismatches[4] = {};
  for (size_t i = 0; i < count; ++i) {
    for (size_t j = 0; j < count; ++j) {
      const u32 a = kEdgeBits[i];
      const u32 b = kEdgeBits[j];
      mismatches[0] += static_cast<u32>(sums.Add(a, b) != alu::AddBits(a, b));
      mismatches[1] += static_cast<u32>(sums.Multiply(a, b) != alu::MultiplyBits(a, b));
      for (const u32 c : kEdgeBits) {
        mismatches[2] +=
            static_cast<u32>(sums.MultiplyAdd(a, b, c) != alu::MultiplyAddBits(a, b, c));
      }
      const std::array<u32, 4> a_terms = {a, b, a ^ 0x80000000u, kEdgeBits[(i + j) % count]};
      const std::array<u32, 4> b_terms = {b, a, b, kEdgeBits[(i * 7 + j) % count]};
      const u32 addend = kEdgeBits[(i + j * 3) % count];
      for (size_t terms = 2; terms <= 4; ++terms) {
        const auto a_span = std::span<const u32>(a_terms).first(terms);
        const auto b_span = std::span<const u32>(b_terms).first(terms);
        mismatches[3] +=
            static_cast<u32>(sums.Dot(a_span, b_span, terms == 2 ? &addend : nullptr) !=
                             alu::DotBits(a_span, b_span, terms == 2 ? addend : 0));
      }
    }
  }
  CHECK(mismatches[0] == 0);
  CHECK(mismatches[1] == 0);
  CHECK(mismatches[2] == 0);
  CHECK(mismatches[3] == 0);
}

REX_TEST_CASE("The steps of the HLSL rounding function give the interpreter's rounding",
              "[gpu][shader][hlsl]") {
  HostALUCodeEmitter host;
  const auto reduce = [&host](u32 bits) {
    return rex::gpu::EmitReduceFloatPrecision(host, bits, rex::gpu::kTranscendentalMantissaBits);
  };
  constexpr u32 kResults[] = {0x3F800001u, 0x3F800002u, 0x3F800003u, 0x3F800004u, 0x3F800005u,
                              0x3F800006u, 0x3F800007u, 0xBF800002u, 0x3FFFFFFEu, 0x3FFFFFFFu,
                              0x7F7FFFFDu, 0x7F7FFFFEu, 0x00000002u, 0x80000003u, 0x007FFFFFu};
  u32 mismatches = 0;
  const auto check = [&](u32 bits) {
    const u32 expected = std::bit_cast<u32>(rex::gpu::ShaderInterpreter::ReduceFloatPrecision(
        std::bit_cast<f32>(bits), rex::gpu::kTranscendentalMantissaBits));
    mismatches += static_cast<u32>(reduce(bits) != expected);
  };
  for (const u32 bits : kResults) {
    check(bits);
  }
  for (const u32 bits : kEdgeBits) {
    check(bits);
  }
  CHECK(mismatches == 0);
  CHECK(reduce(0x3F800001u) == 0x3F800000u);
  CHECK(reduce(0x3F800002u) == 0x3F800004u);
  CHECK(reduce(0x7F7FFFFFu) == 0x7F7FFFFCu);
  CHECK(reduce(0x7F800000u) == 0x7F800000u);
  CHECK(reduce(0xFFC12345u) == 0xFFC12345u);
  CHECK(reduce(0x80000000u) == 0x80000000u);
}

REX_TEST_CASE("A-ESTIMATE: the shader code steps of the estimates give the console's exact results",
              "[gpu]") {
  // The host result is replaced in every one of these records, so it is a value no rule gives.
  constexpr u32 kHostResult = UINT32_C(0x42F6E979);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("A-ESTIMATE.txt");
  HostALUCodeEmitter emitter;
  alu::EstimateCodeEmitter estimates(emitter);
  u32 exact_count = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (!record[3]) {
      continue;
    }
    ++exact_count;
    const std::string& op = records.ops[record[0]];
    const u32 a = record[1];
    CAPTURE(op, a);
    u32 result = 0;
    if (op.starts_with("rcp")) {
      result = estimates.Reciprocal(a, kHostResult);
    } else if (op.starts_with("rsq")) {
      result = estimates.ReciprocalSquareRoot(a, kHostResult);
    } else if (op == "sqrt") {
      result = estimates.SquareRoot(a, kHostResult);
    } else if (op == "exp") {
      result = estimates.Exponent(a, kHostResult);
    } else {
      result = estimates.Logarithm(a, kHostResult);
    }
    if (op == "rcpc" || op == "rsqc") {
      result = rex::gpu::EmitLimitInfinity(emitter, result);
    } else if (op == "rcpf" || op == "rsqf") {
      result = rex::gpu::EmitZeroInfinity(emitter, result);
    } else if (op == "logc") {
      result = rex::gpu::EmitLimitNegativeInfinity(emitter, result);
    }
    CHECK(result == record[2]);
  }
  CHECK(exact_count > records.count / 4);
}

REX_TEST_CASE("The steps of the HLSL infinity rules give the results of the c and f operations",
              "[gpu][shader][hlsl]") {
  HostALUCodeEmitter host;
  CHECK(rex::gpu::EmitLimitInfinity(host, 0x7F800000u) == 0x7F7FFFFFu);
  CHECK(rex::gpu::EmitLimitInfinity(host, 0xFF800000u) == 0xFF7FFFFFu);
  CHECK(rex::gpu::EmitLimitNegativeInfinity(host, 0xFF800000u) == 0xFF7FFFFFu);
  CHECK(rex::gpu::EmitLimitNegativeInfinity(host, 0x7F800000u) == 0x7F800000u);
  CHECK(rex::gpu::EmitZeroInfinity(host, 0x7F800000u) == 0x00000000u);
  CHECK(rex::gpu::EmitZeroInfinity(host, 0xFF800000u) == 0x80000000u);
  for (const u32 bits : {0x00000000u, 0x80000000u, 0x3F800000u, 0xFF7FFFFFu, 0x7F7FFFFFu,
                         0x7FC00000u, 0xFFC12345u, 0x7F800001u, 0x00000001u}) {
    CAPTURE(bits);
    CHECK(rex::gpu::EmitLimitInfinity(host, bits) == bits);
    CHECK(rex::gpu::EmitLimitNegativeInfinity(host, bits) == bits);
    CHECK(rex::gpu::EmitZeroInfinity(host, bits) == bits);
  }
}

REX_TEST_CASE("The reference header holds the generated float16 decode functions",
              "[gpu][shader][hlsl]") {
  const std::string function = GetFunction("uint rexFloat16DecodeBits(uint a)");
  CHECK(IsStraightLine(function, "a"));
  CHECK(function ==
        "uint rexFloat16DecodeBits(uint a)\n"
        "{\n"
        "\tuint t0 = a & 0x00007FFFu;\n"
        "\tuint t1 = t0 << 0x0000000Du;\n"
        "\tuint t2 = t1 + 0x38000000u;\n"
        "\tuint t3 = t0 | 0x00000001u;\n"
        "\tuint t4 = (uint)firstbithigh(t3);\n"
        "\tuint t5 = 0x00000017u - t4;\n"
        "\tuint t6 = t0 << t5;\n"
        "\tuint t7 = t4 + 0x00000066u;\n"
        "\tuint t8 = t7 << 0x00000017u;\n"
        "\tuint t9 = t6 + t8;\n"
        "\tbool t10 = t0 == 0x00000000u;\n"
        "\tuint t11 = t10 ? 0x00000000u : t9;\n"
        "\tbool t12 = t0 < 0x00000400u;\n"
        "\tuint t13 = t12 ? t11 : t2;\n"
        "\tuint t14 = a << 0x00000010u;\n"
        "\tuint t15 = t14 & 0x80000000u;\n"
        "\tuint t16 = t13 | t15;\n"
        "\treturn t16;\n"
        "}\n");
  CHECK(GetFunction("uint4 rexFloat16DecodeBits(uint4 a)") ==
        "uint4 rexFloat16DecodeBits(uint4 a)\n"
        "{\n"
        "\treturn uint4(rexFloat16DecodeBits(a.x), rexFloat16DecodeBits(a.y), "
        "rexFloat16DecodeBits(a.z), rexFloat16DecodeBits(a.w));\n"
        "}\n");
}

REX_TEST_CASE("The reference header holds the generated compare flush functions",
              "[gpu][shader][hlsl]") {
  std::string lines;
  Emitter emitter(lines);
  const std::string result(alu::FlushCodeEmitter(emitter).Flush("a"));
  const std::string function = GetFunction("uint rexFlushBits(uint a)");
  CHECK(IsStraightLine(function, "a"));
  CHECK(function ==
        std::format("uint rexFlushBits(uint a)\n{{\n{}\treturn {};\n}}\n", lines, result));
  CHECK(function ==
        "uint rexFlushBits(uint a)\n"
        "{\n"
        "\tuint t0 = a & 0x7F800000u;\n"
        "\tbool t1 = t0 == 0x00000000u;\n"
        "\tuint t2 = a & 0x80000000u;\n"
        "\tuint t3 = t1 ? t2 : a;\n"
        "\treturn t3;\n"
        "}\n");
  CHECK(GetFunction("uint4 rexFlushBits(uint4 a)") ==
        "uint4 rexFlushBits(uint4 a)\n"
        "{\n"
        "\treturn uint4(rexFlushBits(a.x), rexFlushBits(a.y), rexFlushBits(a.z), "
        "rexFlushBits(a.w));\n"
        "}\n");
  CHECK(GetFunction("float rexFlush(float a)") ==
        "float rexFlush(float a)\n"
        "{\n"
        "\treturn asfloat(rexFlushBits(asuint(a)));\n"
        "}\n");
  CHECK(GetFunction("float4 rexFlush(float4 a)") ==
        "float4 rexFlush(float4 a)\n"
        "{\n"
        "\treturn asfloat(rexFlushBits(asuint(a)));\n"
        "}\n");
}

REX_TEST_CASE("The reference header holds the generated rounding and infinity functions",
              "[gpu][shader][hlsl]") {
  CHECK(GetFunction("uint rexZeroInfinityBits(uint a)") ==
        "uint rexZeroInfinityBits(uint a)\n"
        "{\n"
        "\tuint t0 = a & 0x7FFFFFFFu;\n"
        "\tbool t1 = t0 == 0x7F800000u;\n"
        "\tuint t2 = a & 0x80000000u;\n"
        "\tuint t3 = t1 ? t2 : a;\n"
        "\treturn t3;\n"
        "}\n");
  CHECK(GetFunction("uint rexLimitInfinityBits(uint a)") ==
        "uint rexLimitInfinityBits(uint a)\n"
        "{\n"
        "\tuint t0 = a & 0x7FFFFFFFu;\n"
        "\tbool t1 = t0 == 0x7F800000u;\n"
        "\tuint t2 = a - 0x00000001u;\n"
        "\tuint t3 = t1 ? t2 : a;\n"
        "\treturn t3;\n"
        "}\n");
  CHECK(GetFunction("uint rexLimitNegativeInfinityBits(uint a)") ==
        "uint rexLimitNegativeInfinityBits(uint a)\n"
        "{\n"
        "\tbool t0 = a == 0xFF800000u;\n"
        "\tuint t1 = t0 ? 0xFF7FFFFFu : a;\n"
        "\treturn t1;\n"
        "}\n");
  const u32 discarded_mask = (u32{1} << (23 - rex::gpu::kTranscendentalMantissaBits)) - 1;
  CHECK(GetFunction("uint rexReduceFloatPrecisionBits(uint a)") ==
        std::format("uint rexReduceFloatPrecisionBits(uint a)\n"
                    "{{\n"
                    "\tuint t0 = a & 0x{:08X}u;\n"
                    "\tuint t1 = t0 + 0x{:08X}u;\n"
                    "\tuint t2 = t1 & 0x7F800000u;\n"
                    "\tbool t3 = t2 == 0x7F800000u;\n"
                    "\tuint t4 = t3 ? t0 : t1;\n"
                    "\tuint t5 = a & 0x{:08X}u;\n"
                    "\tbool t6 = t5 > 0x{:08X}u;\n"
                    "\tuint t7 = t6 ? t4 : t0;\n"
                    "\tuint t8 = a & 0x7F800000u;\n"
                    "\tbool t9 = t8 == 0x7F800000u;\n"
                    "\tuint t10 = t9 ? a : t7;\n"
                    "\treturn t10;\n"
                    "}}\n",
                    ~discarded_mask, discarded_mask + 1, discarded_mask, discarded_mask / 2));
}
