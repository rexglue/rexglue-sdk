/**
 * @file        tests/unit/rexglue/shadergen_layout_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include "rexglue/command/shadergen_layout.h"

namespace {

using rex::xenos::ShaderUsage;

bool Mentions(const std::string& text, const char* needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("An empty layout file gives the reference layout", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(layout);
  const auto reference = rex::xenos::MakeReferenceLayout();
  CHECK(layout->header == reference.header);
  CHECK_FALSE(layout->exact_arithmetic);
  CHECK(layout->trim_output);
  CHECK(layout->vertex_inputs.size() == reference.vertex_inputs.size());
  CHECK(layout->interpolators.size() == reference.interpolators.size());
}

REX_TEST_CASE("The keys of a layout file replace the fields they name", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
header = "title.hlsli"
exact_arithmetic = true
trim_output = false
alpha_test = false
alpha_test_spec_mask = 8
loop_constant_expression = "g_Loops[{index}]"
descriptor_table_bytes = 128

[vertex_constants]
push_member = "VertexBlock"
block_name = "VertexBlockBuffer"
cbuffer_register = "b3, space1"
)toml");
  REQUIRE(layout);
  CHECK(layout->header == "title.hlsli");
  CHECK(layout->exact_arithmetic);
  CHECK_FALSE(layout->trim_output);
  CHECK_FALSE(layout->alpha_test);
  CHECK(layout->alpha_test_spec_mask == 8);
  CHECK(layout->loop_constant_expression == "g_Loops[{index}]");
  CHECK(layout->descriptor_table_bytes == 128);
  CHECK(layout->vertex_constants.push_member == "VertexBlock");
  CHECK(layout->vertex_constants.block_name == "VertexBlockBuffer");
  CHECK(layout->vertex_constants.cbuffer_register == "b3, space1");
  // The pixel block keeps the reference values.
  CHECK(layout->pixel_constants.push_member == "PixelShaderConstants");
}

REX_TEST_CASE("A vertex input table in the file replaces the reference table",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "texcoord"
index = 2
type = "uint4"
location = 9
wrapper = "unpack({value}, {index})"

[[vertex_input]]
usage = "Position"
location = 0
)toml");
  REQUIRE(layout);
  REQUIRE(layout->vertex_inputs.size() == 2);
  CHECK(layout->vertex_inputs[0].usage == ShaderUsage::kTexCoord);
  CHECK(layout->vertex_inputs[0].usage_index == 2);
  CHECK(layout->vertex_inputs[0].type == "uint4");
  CHECK(layout->vertex_inputs[0].location == 9);
  CHECK(layout->vertex_inputs[0].wrapper == "unpack({value}, {index})");
  CHECK(layout->vertex_inputs[1].usage == ShaderUsage::kPosition);
  CHECK(layout->vertex_inputs[1].type == "float4");
}

REX_TEST_CASE("A shader override in the file wins for its hash only", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
location = 0

[[vertex_input_override]]
shader = "0x00112233AABBCCDD"

[[vertex_input_override.input]]
usage = "Position"
type = "uint4"
location = 4
)toml");
  REQUIRE(layout);
  const auto* overridden = layout->FindVertexInput(0x00112233AABBCCDD, ShaderUsage::kPosition, 0);
  REQUIRE(overridden != nullptr);
  CHECK(overridden->type == "uint4");
  CHECK(overridden->location == 4);
  const auto* other = layout->FindVertexInput(0x1, ShaderUsage::kPosition, 0);
  REQUIRE(other != nullptr);
  CHECK(other->type == "float4");
  CHECK(other->location == 0);
  CHECK(layout->FindVertexInput(0x00112233AABBCCDD, ShaderUsage::kNormal, 0) == nullptr);
}

REX_TEST_CASE("An interpolator table in the file replaces the reference table",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[interpolator]]
usage = "TexCoord"
index = 0

[[interpolator]]
usage = "Color"
index = 1
centroid = true
)toml");
  REQUIRE(layout);
  REQUIRE(layout->interpolators.size() == 2);
  CHECK(layout->interpolators[1].usage == ShaderUsage::kColor);
  CHECK(layout->interpolators[1].usage_index == 1);
  CHECK(layout->interpolators[1].centroid);
}

REX_TEST_CASE("A key the layout does not have is an error that names it", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("exact_arithmatic = true\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "exact_arithmatic"));

  auto nested = rexglue::cli::ParseShaderBindingLayout("[vertex_constants]\npush = \"x\"\n");
  REQUIRE_FALSE(nested);
  CHECK(Mentions(nested.error().message, "[vertex_constants]"));
  CHECK(Mentions(nested.error().message, "push"));
}

REX_TEST_CASE("A value of the wrong type is an error that names the key", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("exact_arithmetic = \"yes\"\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "exact_arithmetic"));

  auto number = rexglue::cli::ParseShaderBindingLayout("descriptor_table_bytes = -4\n");
  REQUIRE_FALSE(number);
  CHECK(Mentions(number.error().message, "descriptor_table_bytes"));
}

REX_TEST_CASE("A usage the layout does not know is an error that names it",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Luminance"
location = 1
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "Luminance"));
  CHECK(Mentions(layout.error().message, "[[vertex_input]] number 1"));
}

REX_TEST_CASE("An override with a bad hash is an error", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input_override]]
shader = "not a hash"

[[vertex_input_override.input]]
usage = "Position"
location = 1
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "hexadecimal"));
}

REX_TEST_CASE("Text that is not TOML is an error", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("header = = 1");
  CHECK_FALSE(layout);
}
