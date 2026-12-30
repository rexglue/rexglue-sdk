/**
 * @file        tests/unit/gpu/hlsl_translator_vertex_test.cpp
 * @brief       Vertex fetches and exports of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

using namespace hlsl_translator_test;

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

  ShaderBindingLayout layout = MakeTestLayout();
  layout.interpolators.push_back({unknown, 0, false});
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  CHECK_FALSE(emitted.ok);
  CHECK(emitted.error == "the usage 14 of an interpolator of the layout is not a known usage");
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
  const ShaderBindingLayout layout = MakeTestLayout();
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

  ShaderBindingLayout layout = MakeTestLayout();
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
  other.AddBody(VectorOp(ALUVectorOpcode::kAdd));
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
  ShaderBindingLayout layout = MakeTestLayout();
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

REX_TEST_CASE("An element with the endian none or 16in32 is refused", "[gpu][shader][hlsl]") {
  for (const rex::xenos::Endian128 endian :
       {rex::xenos::Endian128::kNone, rex::xenos::Endian128::k16in32}) {
    for (const rex::xenos::VertexFormat format :
         {rex::xenos::VertexFormat::k_8_8_8_8, rex::xenos::VertexFormat::k_16_16}) {
      CAPTURE(static_cast<u32>(endian), rex::xenos::GetVertexFormatName(format));
      const Emitted emitted =
          EmitVertexElement(MakeElement(format, false, true, "xy01", endian), {});
      CHECK_FALSE(emitted.ok);
      CHECK_HAS(emitted.error, "the endian must be 8in32 or 8in16");
    }
  }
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
  ALU colour = VectorOp(ALUVectorOpcode::kAdd, 0);
  colour.export_data = true;
  const Emitted with_test = Emit(One(colour), Pixel());
  REQUIRE(with_test.ok);
  CHECK_HAS(with_test.text, "rexAlphaTest(oC0.w);");
  CHECK_LACKS(with_test.text, "g_SpecConstants");

  const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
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
  ALU alu = VectorOp(ALUVectorOpcode::kAdd, 3);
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
  ALU position = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  position.export_data = true;
  const Emitted vertex = Emit(One(position));
  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel());
  REQUIRE(vertex.ok);
  REQUIRE(pixel.ok);
  const std::vector<std::string> outputs = Semantics(vertex.text, "out");
  std::vector<std::string> inputs = Semantics(pixel.text, "in");
  std::erase(inputs, "SV_IsFrontFace");
  CHECK(outputs.size() == MakeTestLayout().interpolators.size() + 1);
  CHECK(inputs == outputs);
}

REX_TEST_CASE("The front face input is the last input of a pixel shader", "[gpu][shader][hlsl]") {
  ALU colour = VectorOp(ALUVectorOpcode::kAdd, 0);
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

REX_TEST_CASE("A pixel shader writes the color outputs of its output mask and the depth",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.pixel_outputs = kPixelOutputColor0 | kPixelOutputColor2 | kPixelOutputDepth;
  ALU colour = VectorOp(ALUVectorOpcode::kAdd, 0);
  colour.export_data = true;
  ALU depth = VectorOp(ALUVectorOpcode::kAdd, kExportDepth, 0b0001);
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
  ShaderBindingLayout layout = MakeTestLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == HLSLShaderTranslator::kHalfPixelOffset;
  });

  const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  CHECK_FALSE(vertex.ok);
  CHECK_HAS(vertex.error, "the layout has no shared constant g_HalfPixelOffset");

  layout.half_pixel_offset = false;
  CHECK(Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout).ok);
}

REX_TEST_CASE("The layout can turn the alpha test off", "[gpu][shader][hlsl]") {
  ALU colour = VectorOp(ALUVectorOpcode::kAdd, 0);
  colour.export_data = true;
  ShaderBindingLayout layout = MakeTestLayout();
  layout.alpha_test = false;
  const Emitted emitted = Emit(One(colour), Pixel(), layout);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "rexAlphaTest");
}

REX_TEST_CASE("The alpha test variants put the alpha test under a macro and change nothing else",
              "[gpu][shader][hlsl]") {
  ALU color = VectorOp(ALUVectorOpcode::kAdd, 0);
  color.export_data = true;
  ShaderBindingLayout layout = MakeTestLayout();
  layout.alpha_test_variants = true;

  const Emitted with_key = Emit(One(color), Pixel(), layout);
  REQUIRE(with_key.ok);
  CHECK_HAS(with_key.text, "#ifndef REX_NO_ALPHA_TEST\n\trexAlphaTest(oC0.w);\n#endif\n");

  const Emitted without_key = Emit(One(color), Pixel());
  REQUIRE(without_key.ok);
  CHECK_LACKS(without_key.text, "REX_NO_ALPHA_TEST");
  std::string stripped = with_key.text;
  const std::string_view under_macro =
      "#ifndef REX_NO_ALPHA_TEST\n\trexAlphaTest(oC0.w);\n#endif\n";
  const size_t at = stripped.rfind(under_macro);
  REQUIRE(at != std::string::npos);
  stripped.replace(at, under_macro.size(), "\trexAlphaTest(oC0.w);\n");
  CHECK(stripped == without_key.text);

  Fixture depth_only = Pixel();
  depth_only.pixel_outputs = kPixelOutputDepth;
  ALU depth = VectorOp(ALUVectorOpcode::kAdd, kExportDepth, 0b0001);
  depth.export_data = true;
  const Emitted no_color = Emit(One(depth), depth_only, layout);
  REQUIRE(no_color.ok);
  CHECK_LACKS(no_color.text, "rexAlphaTest");
  CHECK_LACKS(no_color.text, "REX_NO_ALPHA_TEST");

  const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
  REQUIRE(vertex.ok);
  CHECK_LACKS(vertex.text, "rexAlphaTest");
  CHECK_LACKS(vertex.text, "REX_NO_ALPHA_TEST");
}

REX_TEST_CASE("A vertex shader exports the position and the interpolators", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 3, 0}, {ShaderUsage::kColor, 1, 1}};
  ALU position = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  position.export_data = true;
  ALU interpolator = VectorOp(ALUVectorOpcode::kMul, 1, 0b0011);
  interpolator.export_data = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, false}), true));
  program.AddBody(position);
  program.AddBody(interpolator);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "out precise float4 oPos : SV_Position");
  CHECK_HAS(emitted.text, "out float4 oTexCoord3 : TEXCOORD3");
  CHECK_HAS(emitted.text, "oPos.xyzw = v;");
  CHECK_HAS(emitted.text, "oColor1.xy = v.xy;");
  CHECK_HAS(emitted.text, "oPos.xy += g_HalfPixelOffset * oPos.w;");
}

REX_TEST_CASE("A vertex shader limits the point size it writes", "[gpu][shader][hlsl]") {
  ALU size = VectorOp(ALUVectorOpcode::kAdd, kExportPointSize, 0b0001);
  size.export_data = true;
  const Emitted emitted = Emit(One(size));
  REQUIRE(emitted.ok);
  CHECK(InOrder(emitted.text,
                {"oPointSize.size = (float)g_PointSize * 0.125;",
                 "oPointSize.size = (float)rexPointSizeEighths(asuint(v.x), g_PointSizeMin, "
                 "g_PointSizeMax) * 0.125;"}));
}

REX_TEST_CASE("A vertex shader limits a constant point size", "[gpu][shader][hlsl]") {
  // Both write masks of an export component write the constant 1.
  ALU size = VectorOp(ALUVectorOpcode::kAdd, kExportPointSize, 0b0001);
  size.scalar_mask = 0b0001;
  size.export_data = true;
  const Emitted emitted = Emit(One(size));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text,
                  "oPointSize.size = (float)rexPointSizeEighths(asuint(1.0), g_PointSizeMin, "
                  "g_PointSizeMax) * 0.125;");
}

REX_TEST_CASE("A vertex shader that writes no point size exports the default",
              "[gpu][shader][hlsl]") {
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "oPointSize.size = (float)g_PointSize * 0.125;");
  CHECK_LACKS(emitted.text, "rexPointSizeEighths");
  CHECK_STATEMENT(emitted.text, "[[vk::builtin(\"PointSize\")]] float size : PSIZE;");
  // The output follows the interpolators, which keeps their registers.
  const size_t output = emitted.text.find("out rexPointSizeOutput oPointSize");
  REQUIRE(output != std::string::npos);
  CHECK(output > emitted.text.find(": COLOR1,"));

  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_LACKS(pixel.text, "oPointSize");
}

REX_TEST_CASE("A layout without a point size constant refuses a vertex shader",
              "[gpu][shader][hlsl]") {
  ALU size = VectorOp(ALUVectorOpcode::kAdd, kExportPointSize, 0b0001);
  size.export_data = true;
  for (const std::string_view name :
       {HLSLShaderTranslator::kPointSize, HLSLShaderTranslator::kPointSizeMin,
        HLSLShaderTranslator::kPointSizeMax}) {
    INFO(name);
    ShaderBindingLayout layout = MakeTestLayout();
    std::erase_if(layout.shared_constants, [name](const rex::xenos::SharedConstant& constant) {
      return constant.name == name;
    });
    const Emitted writes = Emit(One(size), Fixture{}, layout);
    CHECK_FALSE(writes.ok);
    CHECK(writes.error == std::format("the layout has no shared constant {}", name));
    // A shader that writes no size reads no limit.
    CHECK(Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout).ok ==
          (name != HLSLShaderTranslator::kPointSize));
    CHECK(Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel(), layout).ok);
  }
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
    ALU write = VectorOp(ALUVectorOpcode::kAdd, kExportPointSize, test.mask);
    write.export_data = true;
    const Emitted emitted = Emit(One(write));
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == test.expected);
  }
}

REX_TEST_CASE("An interpolator the layout lacks is refused", "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
  ShaderBindingLayout layout = MakeTestLayout();
  layout.interpolators.clear();
  const Emitted emitted = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), fixture, layout);
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "the layout has no interpolator TexCoord0");
}

REX_TEST_CASE("An export to an interpolator the container lacks is refused",
              "[gpu][shader][hlsl]") {
  ALU write = VectorOp(ALUVectorOpcode::kAdd, 0);
  write.export_data = true;
  const Emitted emitted = Emit(One(write));
  CHECK_FALSE(emitted.ok);
  CHECK(emitted.error == "interpolator 0 is missing from the container");
}

REX_TEST_CASE("Memory export is refused", "[gpu][shader][hlsl]") {
  ALU address = VectorOp(ALUVectorOpcode::kAdd, kExportAddress);
  address.export_data = true;
  const Emitted emitted = Emit(One(address));
  CHECK_FALSE(emitted.ok);
  CHECK(emitted.error == "memory export");

  // eM0 follows the export address register.
  ALU data = VectorOp(ALUVectorOpcode::kAdd, kExportAddress + 1);
  data.export_data = true;
  const Emitted written = Emit(One(data));
  CHECK_FALSE(written.ok);
  CHECK(written.error == "memory export");
}

REX_TEST_CASE("A vertex shader starts with the vertex index in r0.x", "[gpu][shader][hlsl]") {
  const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)));
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text, "in uint iVertexIndex : SV_VertexID");
  const std::string_view index =
      "r0.x = (float)min(max((uint)((int)iVertexIndex + g_VertexIndexOffset) & 0x00FFFFFFu, "
      "g_VertexIndexMin), g_VertexIndexMax);";
  CHECK(InOrder(vertex.text, {"float4 r0 = 0.0;", index, "r2.xyzw = v;"}));

  const Emitted pixel = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel());
  REQUIRE(pixel.ok);
  CHECK_LACKS(pixel.text, "iVertexIndex");
  CHECK_LACKS(pixel.text, "g_VertexIndexOffset");
}

REX_TEST_CASE("A trimmed vertex shader without register 0 takes no vertex index",
              "[gpu][shader][hlsl][trim]") {
  ALU write = VectorOp(ALUVectorOpcode::kAdd, 2);
  write.src1_register = 3;
  write.src2_register = 3;
  ALU read = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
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
    ShaderBindingLayout layout = MakeTestLayout();
    std::erase_if(layout.shared_constants, [name](const rex::xenos::SharedConstant& constant) {
      return constant.name == name;
    });
    const Emitted vertex = Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Fixture{}, layout);
    CHECK_FALSE(vertex.ok);
    CHECK(vertex.error == std::format("the layout has no shared constant {}", name));
    CHECK(Emit(One(VectorOp(ALUVectorOpcode::kAdd)), Pixel(), layout).ok);
  }
}

namespace {

/** Position0 is at location 0 of the reference layout. */
constexpr u32 kPositionBit = 1;

/** A program with one exec that ends the shader and holds one vertex fetch of Position0. */
Program OneFetch(const VtxFetchFields& fetch) {
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return program;
}

Fixture PositionFixture(rex::u16 address = 1) {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, address}};
  return fixture;
}

}  // namespace

REX_TEST_CASE("A vertex fetch with an index other than r0.x reads the vertex buffer",
              "[gpu][shader][hlsl]") {
  VtxFetchFields other_register;
  other_register.source = 1;
  other_register.destination = 2;
  VtxFetchFields other_component;
  other_component.source_swizzle = kY;
  other_component.destination = 2;
  const std::pair<VtxFetchFields, std::string_view> cases[] = {
      {other_register, "vertexIndex1 = rexVertexIndex(r1.x);"},
      {other_component, "vertexIndex1 = rexVertexIndex(r0.y);"}};
  for (const auto& [fetch, store] : cases) {
    const Emitted emitted = Emit(OneFetch(fetch), PositionFixture());
    REQUIRE(emitted.ok);
    CHECK(emitted.vertex_buffer_inputs == kPositionBit);
    CHECK_LACKS(emitted.text, "iPosition0");
    CHECK(InOrder(emitted.text, {"uint vertexIndex1 = 0u;", store,
                                 "r2.xyzw = rexVertexBufferElement1(vertexIndex1);"}));
    CHECK_HAS(emitted.text,
              "#ifndef __spirv__\nByteAddressBuffer g_VertexBufferDescriptorHeap[] : "
              "register(t0, space9);\n#endif\n");
    CHECK_HAS(emitted.text,
              "float4 rexVertexBufferElement1(uint index)\n{\n#ifdef __spirv__\n"
              "\tconst uint4 row = g_VertexElements(0);\n#else\n"
              "\tconst uint4 row = g_VertexElements[0];\n#endif\n"
              "\tconst uint offset = index * (row.w & 0xFFFFu) + (row.w >> 16u);\n"
              "\tconst uint word0 = rexLoadVertexDword(row, offset);\n"
              "\tconst uint word1 = rexLoadVertexDword(row, offset + 1u);\n"
              "\tconst uint word2 = rexLoadVertexDword(row, offset + 2u);\n"
              "\tconst uint word3 = rexLoadVertexDword(row, offset + 3u);\n"
              "\treturn asfloat(uint4(word0, word1, word2, word3));\n}\n");
  }
}

REX_TEST_CASE("A vertex fetch at r0.x reads the host input and no vertex buffer",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.destination = 2;
  const Emitted emitted = Emit(OneFetch(fetch), PositionFixture());
  REQUIRE(emitted.ok);
  CHECK(emitted.vertex_buffer_inputs == 0);
  CHECK_LACKS(emitted.text, "rexVertexIndex");
  CHECK_LACKS(emitted.text, "g_VertexBufferDescriptorHeap");
  CHECK_LACKS(emitted.text, "g_VertexElements(");
}

REX_TEST_CASE("A shader has host inputs and vertex buffer reads side by side",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 2}};
  VtxFetchFields attribute;
  attribute.destination = 2;
  VtxFetchFields buffer;
  buffer.source = 1;
  buffer.destination = 3;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(attribute);
  program.AddBody(buffer);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(emitted.vertex_buffer_inputs == 1u << 8);
  CHECK_HAS(emitted.text, "in float4 iPosition0 : POSITION0");
  CHECK_LACKS(emitted.text, "iTexCoord1");
  CHECK_HAS(emitted.text, "r2.xyzw = iPosition0;");
  CHECK_HAS(emitted.text, "r3.xyzw = rexVertexBufferElement2(vertexIndex2);");
  CHECK_HAS(emitted.text, "const uint4 row = g_VertexElements[8];");
}

REX_TEST_CASE("A vertex fetch after a write to r0.x reads the vertex buffer",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.destination = 2;
  const auto emit = [&](u32 mask) {
    Program program;
    program.Add(Exec(0, 2, Sequence({false, true}), true));
    program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 0, mask));
    program.AddBody(fetch);
    return Emit(program, PositionFixture(2));
  };
  const Emitted written = emit(0b0001);
  REQUIRE(written.ok);
  CHECK(written.vertex_buffer_inputs == kPositionBit);
  CHECK_HAS(written.text, "vertexIndex2 = rexVertexIndex(r0.x);");
  const Emitted other = emit(0b1110);
  REQUIRE(other.ok);
  CHECK(other.vertex_buffer_inputs == 0);
}

REX_TEST_CASE("A rounded vertex index adds a half before the floor", "[gpu][shader][hlsl]") {
  auto words = Encode([] {
    VtxFetchFields fetch;
    fetch.source = 1;
    fetch.destination = 2;
    return fetch;
  }());
  words[1] |= 1u << 15;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(words);
  const Emitted emitted = Emit(program, PositionFixture());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "vertexIndex1 = rexVertexIndex(r1.x + 0.5);");
}

REX_TEST_CASE("A predicated vertex buffer fetch stores its index under the predicate",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.source = 1;
  fetch.destination = 2;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const Emitted emitted = Emit(OneFetch(fetch), PositionFixture());
  REQUIRE(emitted.ok);
  CHECK(
      InOrder(emitted.text, {"if (p0)", "{", "vertexIndex1 = rexVertexIndex(r1.x);", "}", "if (p0)",
                             "{", "r2.xyzw = rexVertexBufferElement1(vertexIndex1);", "}"}));
}

REX_TEST_CASE("A mini fetch of a vertex buffer fetch reads at its index with a row of its own",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 2}};
  VtxFetchFields full;
  full.source = 1;
  full.destination = 2;
  VtxFetchFields mini;
  mini.destination = 3;
  mini.mini = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(full);
  program.AddBody(mini);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(emitted.vertex_buffer_inputs == (kPositionBit | 1u << 8));
  CHECK(InOrder(emitted.text, {"vertexIndex1 = rexVertexIndex(r1.x);",
                               "r2.xyzw = rexVertexBufferElement1(vertexIndex1);",
                               "r3.xyzw = rexVertexBufferElement2(vertexIndex1);"}));
  CHECK_LACKS(emitted.text, "vertexIndex2");
}

REX_TEST_CASE("Trimming keeps the instruction that computes a vertex index",
              "[gpu][shader][hlsl][trim]") {
  ALU index = VectorOp(ALUVectorOpcode::kAdd, 1, 0b0001);
  index.src1_register = 0;
  index.src2_register = 0;
  VtxFetchFields fetch;
  fetch.source = 1;
  fetch.destination = 2;
  ALU read = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  read.export_data = true;
  read.src1_register = 2;
  read.src2_register = 2;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, true, false}), true));
  program.AddBody(index);
  program.AddBody(fetch);
  program.AddBody(read);
  for (const bool trim : {true, false}) {
    CAPTURE(trim);
    const Emitted emitted =
        trim ? EmitTrimmed(program, PositionFixture(2)) : Emit(program, PositionFixture(2));
    REQUIRE(emitted.ok);
    CHECK(emitted.vertex_buffer_inputs == kPositionBit);
    CHECK_HAS(emitted.text, "r1.x = ");
    CHECK_HAS(emitted.text, "vertexIndex2 = rexVertexIndex(r1.x);");
    CHECK_HAS(emitted.text, "in uint iVertexIndex : SV_VertexID");
  }
}

REX_TEST_CASE("A vertex buffer fetch that nothing reads reads no index",
              "[gpu][shader][hlsl][trim]") {
  ALU index = VectorOp(ALUVectorOpcode::kAdd, 1, 0b0001);
  index.src1_register = 3;
  index.src2_register = 3;
  VtxFetchFields fetch;
  fetch.source = 1;
  fetch.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({false, true}), true));
  program.AddBody(index);
  program.AddBody(fetch);
  const Emitted emitted = EmitTrimmed(program, PositionFixture(2));
  REQUIRE(emitted.ok);
  CHECK(emitted.vertex_buffer_inputs == 0);
  CHECK_LACKS(emitted.text, "vertexIndex");
  CHECK_LACKS(emitted.text, "r1.x = ");
}

REX_TEST_CASE("A trimmed full fetch leaves its index to a mini fetch that is read",
              "[gpu][shader][hlsl][trim]") {
  Fixture fixture;
  fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 2}};
  VtxFetchFields full;
  full.source = 1;
  full.destination = 2;
  full.predicated = true;
  full.predicate_condition = true;
  VtxFetchFields mini;
  mini.destination = 3;
  mini.mini = true;
  ALU read = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  read.export_data = true;
  read.src1_register = 3;
  read.src2_register = 3;
  Program program;
  program.Add(Exec(0, 3, Sequence({true, true, false}), true));
  program.AddBody(full);
  program.AddBody(mini);
  program.AddBody(read);
  const Emitted emitted = EmitTrimmed(program, fixture);
  REQUIRE(emitted.ok);
  CHECK(emitted.vertex_buffer_inputs == 1u << 8);
  CHECK_LACKS(emitted.text, "rexVertexBufferElement1");
  CHECK(InOrder(emitted.text, {"if (p0)", "{", "vertexIndex1 = rexVertexIndex(r1.x);", "}"}));
  CHECK_HAS(emitted.text, "rexVertexBufferElement2(vertexIndex1)");
}

REX_TEST_CASE("A vertex fetch in a loop that writes r0.x reads the vertex buffer",
              "[gpu][shader][hlsl]") {
  Fixture fixture;
  fixture.ints = {{8992 + 7 * 4, {0x00030204}}};
  fixture.elements = {{ShaderUsage::kPosition, 0, 2}};
  VtxFetchFields fetch;
  fetch.destination = 2;
  const ALU write = VectorOp(ALUVectorOpcode::kAdd, 0, 0b0001);
  ALU other = VectorOp(ALUVectorOpcode::kAdd, kExportPosition);
  other.export_data = true;
  other.src1_register = 2;
  other.src2_register = 2;

  Program looped;
  looped.Add(LoopStart(7, 3));
  looped.Add(Exec(0, 2, Sequence({true, false})));
  looped.Add(LoopEnd(7, 1));
  looped.Add(Exec(2, 1, Sequence({false}), true));
  looped.AddBody(fetch);
  looped.AddBody(write);
  looped.AddBody(other);
  for (const bool trim : {true, false}) {
    CAPTURE(trim);
    const Emitted emitted = trim ? EmitTrimmed(looped, fixture) : Emit(looped, fixture);
    REQUIRE(emitted.ok);
    CHECK(emitted.vertex_buffer_inputs == kPositionBit);
    CHECK_HAS(emitted.text, "vertexIndex2 = rexVertexIndex(r0.x);");
    CHECK_LACKS(emitted.text, "iPosition0");
  }

  Program after;
  after.Add(LoopStart(7, 3));
  after.Add(Exec(0, 2, Sequence({true, false})));
  after.Add(LoopEnd(7, 1));
  after.Add(Exec(2, 1, Sequence({false}), true));
  after.AddBody(fetch);
  after.AddBody(other);
  after.AddBody(write);
  const Emitted unchanged = Emit(after, fixture);
  REQUIRE(unchanged.ok);
  CHECK(unchanged.vertex_buffer_inputs == 0);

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
  const Emitted first = Emit(before, fixture);
  REQUIRE(first.ok);
  CHECK(first.vertex_buffer_inputs == 0);
}

REX_TEST_CASE("A layout without the vertex element rows refuses a vertex buffer fetch",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeTestLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == rex::xenos::kVertexElementsName;
  });
  VtxFetchFields fetch;
  fetch.source = 1;
  fetch.destination = 2;
  const Emitted refused = Emit(OneFetch(fetch), PositionFixture(), layout);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error == "the layout has no shared constant g_VertexElements");
  fetch.source = 0;
  CHECK(Emit(OneFetch(fetch), PositionFixture(), layout).ok);
}

REX_TEST_CASE("A vertex buffer fetch at a location without a row is refused",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 rows;
    u32 location;
    u32 named_rows;
  };
  const Case cases[] = {{16, 16, 16}, {4, 9, 4}, {40, 32, 32}};
  for (const Case& test : cases) {
    CAPTURE(test.rows, test.location);
    ShaderBindingLayout layout = MakeTestLayout();
    for (rex::xenos::SharedConstant& constant : layout.shared_constants) {
      if (constant.name == rex::xenos::kVertexElementsName) {
        constant.count = test.rows;
      }
    }
    for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
      if (input.usage == ShaderUsage::kPosition && input.usage_index == 0) {
        input.location = test.location;
      }
    }
    VtxFetchFields fetch;
    fetch.source = 1;
    fetch.destination = 2;
    const Emitted refused = Emit(OneFetch(fetch), PositionFixture(), layout);
    CHECK_FALSE(refused.ok);
    CHECK(refused.error ==
          std::format("the vertex input Position0 at location {} is past the {} rows of "
                      "g_VertexElements",
                      test.location, test.named_rows));
  }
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
  program.AddBody(VectorOp(ALUVectorOpcode::kAdd, 0, 0b0001));
  program.AddBody(mini);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r2.xyzw = iTexCoord1;");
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

REX_TEST_CASE("A vertex fetch that names its format takes no selector from its layout entry",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.format = static_cast<u32>(rex::xenos::VertexFormat::k_16_16);
  // The format has no z and no w, so the fetch leaves them in the register.
  const Emitted constants = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_16_16, false, false, "xy01"), fetch);
  REQUIRE(constants.ok);
  CHECK_HAS(constants.text, "r1.xy = float4(element1.x, element1.y, 0.0, 0.0)");

  const Emitted exchanged =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16, false, false, "xy01",
                                    rex::xenos::Endian128::k8in16),
                        fetch);
  REQUIRE(exchanged.ok);
  CHECK_HAS(exchanged.text, "r1.xy = float4(element1.y, element1.x, 0.0, 0.0)");

  // W of a packed format with three components reads x, whatever the layout selects for it.
  VtxFetchFields packed;
  packed.format = static_cast<u32>(rex::xenos::VertexFormat::k_10_11_11);
  const Emitted repeated = EmitVertexElement(
      MakeElement(rex::xenos::VertexFormat::k_10_11_11, false, false, "xyz1"), packed);
  REQUIRE(repeated.ok);
  CHECK_HAS(repeated.text, "float4(element1.x, element1.y, element1.z, 0.0).xyzx;");

  // A fetch that holds format 0 takes its selectors from the layout entry.
  const Emitted bound =
      EmitVertexElement(MakeElement(rex::xenos::VertexFormat::k_16_16, false, false, "yx01"), {});
  REQUIRE(bound.ok);
  CHECK_HAS(bound.text, "r1.xyzw = float4(element1.y, element1.x, 0.0, 1.0);");
}

REX_TEST_CASE("A layout swizzle that reorders is refused on a vertex fetch that names its format",
              "[gpu][shader][hlsl]") {
  VtxFetchFields fetch;
  fetch.format = static_cast<u32>(rex::xenos::VertexFormat::k_8_8_8_8);
  for (const char* swizzle : {"zyxw", "x0zw", "xyz1"}) {
    CAPTURE(swizzle);
    const Emitted emitted = EmitVertexElement(
        MakeElement(rex::xenos::VertexFormat::k_8_8_8_8, false, false, swizzle), fetch);
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == std::format("the vertex fetch of Normal0 names its format, and the "
                                       "swizzle '{}' of its vertex input reorders the components",
                                       swizzle));
  }
  VtxFetchFields narrow;
  narrow.format = static_cast<u32>(rex::xenos::VertexFormat::k_16_16);
  CHECK_FALSE(EmitVertexElement(
                  MakeElement(rex::xenos::VertexFormat::k_16_16, false, false, "yx01"), narrow)
                  .ok);
}

REX_TEST_CASE("A mini fetch reads inside the dwords its full fetch reads", "[gpu][shader][hlsl]") {
  using rex::xenos::VertexFormat;
  struct Case {
    const char* name;
    VertexFormat full_format;
    u32 prefetch_count;
    /** The offset of the mini fetch. The full fetch is at offset 4. */
    i32 offset;
    bool is_inside;
  };
  const Case cases[] = {
      {"inside the format", VertexFormat::k_32_32_32_32_FLOAT, 0, 5, true},
      {"inside the prefetch count only", VertexFormat::k_32_FLOAT, 4, 6, true},
      {"ends at the last dword", VertexFormat::k_32_FLOAT, 4, 7, true},
      {"one dword past the last", VertexFormat::k_32_FLOAT, 4, 8, false},
      {"below the full fetch offset", VertexFormat::k_32_32_32_32_FLOAT, 0, 3, false},
  };
  for (const Case& test : cases) {
    INFO(test.name);
    Fixture fixture;
    fixture.elements = {{ShaderUsage::kPosition, 0, 1}, {ShaderUsage::kTexCoord, 1, 2}};
    ShaderBindingLayout layout = MakeTestLayout();
    for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
      if (input.usage == ShaderUsage::kPosition && input.usage_index == 0) {
        input.format = test.full_format;
        input.swizzle = test.full_format == VertexFormat::k_32_FLOAT ? "x000" : "xyzw";
      } else if (input.usage == ShaderUsage::kTexCoord && input.usage_index == 1) {
        input.format = VertexFormat::k_32_32_FLOAT;
        input.swizzle = "xy00";
      }
    }
    VtxFetchFields full;
    full.destination = 1;
    full.format = static_cast<u32>(test.full_format);
    full.offset = 4;
    full.prefetch_count = test.prefetch_count;
    VtxFetchFields mini;
    mini.destination = 2;
    mini.mini = true;
    mini.format = static_cast<u32>(VertexFormat::k_32_32_FLOAT);
    mini.offset = test.offset;
    Program program;
    program.Add(Exec(0, 2, Sequence({true, true}), true));
    program.AddBody(full);
    program.AddBody(mini);
    const Emitted emitted = Emit(program, fixture, layout);
    CHECK(emitted.ok == test.is_inside);
    if (!test.is_inside) {
      CHECK(emitted.error ==
            "the mini fetch at instruction 2 reads outside the dwords its full fetch reads");
    }
  }
}

REX_TEST_CASE("A mini fetch bound to no declaration has no span to check", "[gpu][shader][hlsl]") {
  Fixture fixture;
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
  CHECK(Emit(program, fixture).ok);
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

REX_TEST_CASE("A vertex type word takes the decode path of its element", "[gpu][shader][hlsl]") {
  using rex::gpu::fetch::SetVertexDecodePath;
  constexpr u32 kShift = rex::gpu::fetch::kVertexDecodePathShift;
  constexpr u32 kByteOrder8In32 = 2u << 6;
  // FLOAT1 of the title library.
  constexpr u32 kFloat1 = 0x002C83A4;
  CHECK(SetVertexDecodePath(kFloat1) == (kFloat1 | (1u << kShift)));
  // Bits above the element do not count, and a second call changes nothing.
  CHECK(SetVertexDecodePath(kFloat1 | 0xFFC00000u) == SetVertexDecodePath(kFloat1));
  CHECK(SetVertexDecodePath(SetVertexDecodePath(kFloat1)) == SetVertexDecodePath(kFloat1));
  for (u32 i = 0; i < rex::gpu::fetch::kDecodedVertexTypes.size(); ++i) {
    const u32 type = rex::gpu::fetch::kDecodedVertexTypes[i] | kByteOrder8In32;
    CHECK(SetVertexDecodePath(type) == (type | ((i + 1) << kShift)));
  }
  // Another order of the components has no path.
  const u32 reordered = rex::gpu::fetch::MakeVertexTypeWord(rex::xenos::VertexFormat::k_32_32_FLOAT,
                                                            true, true, "yx01");
  CHECK(SetVertexDecodePath(reordered) == reordered);
  CHECK(SetVertexDecodePath(0) == 0);
}
