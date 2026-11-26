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

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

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

REX_TEST_CASE("Two vertex inputs with one usage and index are an error that names both",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[[vertex_input]]\nusage = \"Position\"\nlocation = 0\n"
      "[[vertex_input]]\nusage = \"Normal\"\nlocation = 1\n"
      "[[vertex_input]]\nusage = \"Position\"\nlocation = 2\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message,
                 "[[vertex_input]] number 3: the usage POSITION with index 0 repeats number 1"));
}

REX_TEST_CASE("Two vertex inputs with one location are an error that names both",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[[vertex_input]]\nusage = \"Position\"\nlocation = 3\n"
      "[[vertex_input]]\nusage = \"Normal\"\nlocation = 3\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message,
                 "[[vertex_input]] number 2: the location 3 repeats number 1"));
}

REX_TEST_CASE("Two inputs of one override with one usage and index are an error that names both",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[[vertex_input_override]]\nshader = \"0x1\"\n"
      "[[vertex_input_override.input]]\nusage = \"Position\"\nlocation = 0\n"
      "[[vertex_input_override.input]]\nusage = \"Position\"\nlocation = 1\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message,
                 "[[vertex_input_override]] number 1: input number 2: the usage POSITION with "
                 "index 0 repeats number 1"));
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
spec_mask = 0x24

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
  CHECK(layout->vertex_inputs[0].spec_mask == 0x24);
  CHECK(layout->vertex_inputs[1].usage == ShaderUsage::kPosition);
  CHECK(layout->vertex_inputs[1].type == "float4");
  CHECK(layout->vertex_inputs[1].spec_mask == 0);
}

REX_TEST_CASE("The variant profile is empty unless the file sets it", "[rexglue][shadergen]") {
  auto none = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(none);
  CHECK(none->variant_profile.empty());

  auto set = rexglue::cli::ParseShaderBindingLayout("variant_profile = \"lib_6_3\"\n");
  REQUIRE(set);
  CHECK(set->variant_profile == "lib_6_3");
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

REX_TEST_CASE("The fetch offset scale is read as an expression", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
fetch_offset_scale = "FETCH_OFFSET_SCALE({slot})"
fetch_offset_scale_allow_unused = true
)toml");
  REQUIRE(layout);
  CHECK(layout->fetch_offset_scale == "FETCH_OFFSET_SCALE({slot})");
  CHECK(layout->fetch_offset_scale_allow_unused);

  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK(reference->fetch_offset_scale.empty());
  CHECK_FALSE(reference->fetch_offset_scale_allow_unused);
}

REX_TEST_CASE("A placeholder the fetch offset scale does not have is an error that lists the set",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("fetch_offset_scale = \"SCALE({sloot})\"\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "fetch_offset_scale"));
  CHECK(Mentions(layout.error().message, "{sloot}"));
  CHECK(Mentions(layout.error().message, "{slot}"));

  auto open = rexglue::cli::ParseShaderBindingLayout("fetch_offset_scale = \"SCALE({slot\"\n");
  REQUIRE_FALSE(open);
  CHECK(Mentions(open.error().message, "never closed"));
}

REX_TEST_CASE("The output and fetch result hooks are read as expressions", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
fetch_result_expression = "applySign({value}, {slot})"
color_output_expression = "encodeTarget({value}, {index})"
position_output_expression = "remap({value})"
)toml");
  REQUIRE(layout);
  CHECK(layout->fetch_result_expression == "applySign({value}, {slot})");
  CHECK(layout->color_output_expression == "encodeTarget({value}, {index})");
  CHECK(layout->position_output_expression == "remap({value})");

  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK(reference->fetch_result_expression.empty());
  CHECK(reference->color_output_expression.empty());
  CHECK(reference->position_output_expression.empty());

  // The position has no index, so the placeholder of the color hook is an error there.
  auto wrong = rexglue::cli::ParseShaderBindingLayout(
      "position_output_expression = \"remap({value}, {index})\"\n");
  REQUIRE_FALSE(wrong);
  CHECK(Mentions(wrong.error().message, "position_output_expression"));
  CHECK(Mentions(wrong.error().message, "{index}"));
}

REX_TEST_CASE("A hook holds the value placeholder exactly once", "[rexglue][shadergen]") {
  for (const char* key :
       {"fetch_result_expression", "color_output_expression", "position_output_expression"}) {
    auto none = rexglue::cli::ParseShaderBindingLayout(std::format("{} = \"identity()\"\n", key));
    REQUIRE_FALSE(none);
    CHECK(Mentions(none.error().message, key));
    CHECK(Mentions(none.error().message, "'{value}' 0 times"));

    auto twice = rexglue::cli::ParseShaderBindingLayout(
        std::format("{} = \"mix({{value}}, {{value}})\"\n", key));
    REQUIRE_FALSE(twice);
    CHECK(Mentions(twice.error().message, key));
    CHECK(Mentions(twice.error().message, "'{value}' 2 times"));

    auto once =
        rexglue::cli::ParseShaderBindingLayout(std::format("{} = \"remap({{value}})\"\n", key));
    CHECK(once);
  }
}

REX_TEST_CASE("An unknown key lists the keys the table is allowed to have",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("fetch_offset_scal = \"x\"\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "the allowed keys are"));
  CHECK(Mentions(layout.error().message, "fetch_offset_scale"));
}

REX_TEST_CASE("A compare fetch rule is read with its sampler and function",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
sampler = "ShadowMap"
function = "shadowCompare({texture}, {uv}, {ref})"

[[compare_fetch]]
sampler = "CascadeMap"
function = "cascadeCompare({texture}, {uv}, {ref})"
allow_unused = true
)toml");
  REQUIRE(layout);
  REQUIRE(layout->compare_fetch.size() == 2);
  CHECK(layout->compare_fetch[0].sampler == "ShadowMap");
  CHECK(layout->compare_fetch[0].function == "shadowCompare({texture}, {uv}, {ref})");
  CHECK_FALSE(layout->compare_fetch[0].allow_unused);
  CHECK(layout->compare_fetch[1].allow_unused);

  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK(reference->compare_fetch.empty());
}

REX_TEST_CASE("A compare fetch rule with a wrong key names the rule and the allowed set",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
sampler = "A"
function = "f({uv})"

[[compare_fetch]]
sampler = "B"
function = "f({uv})"
funtion = "g"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 2"));
  CHECK(Mentions(layout.error().message, "funtion"));
  CHECK(Mentions(layout.error().message, "sampler, function, allow_unused"));
}

REX_TEST_CASE("A compare fetch rule needs a sampler and a function", "[rexglue][shadergen]") {
  auto no_sampler = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
function = "f({uv})"
)toml");
  REQUIRE_FALSE(no_sampler);
  CHECK(Mentions(no_sampler.error().message, "[[compare_fetch]] number 1"));
  CHECK(Mentions(no_sampler.error().message, "'sampler' is required"));

  auto no_function = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
sampler = "A"
)toml");
  REQUIRE_FALSE(no_function);
  CHECK(Mentions(no_function.error().message, "'function' is required"));
}

REX_TEST_CASE("A placeholder a compare fetch function does not take is an error",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
sampler = "A"
function = "f({tex}, {uv})"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 1"));
  CHECK(Mentions(layout.error().message, "{tex}"));
  CHECK(Mentions(layout.error().message, "{texture}, {uv}, {ref}"));
}

REX_TEST_CASE("Two compare fetch rules for one sampler are an error", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
sampler = "A"
function = "f({uv})"

[[compare_fetch]]
sampler = "A"
function = "g({uv})"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 2"));
  CHECK(Mentions(layout.error().message, "number 1"));
}

REX_TEST_CASE("A literal rule is read with its match, expression and limits",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
when_sampler = "ShadowMap"
stage = "pixel"
equals = 0x3A800000
expression = "({value} * g_Scale)"

[[literal_rule]]
near = [0.5, 1]
within = 0.0029296875
expression = "({anchor} + ({value} - {anchor}) * g_Scale)"
allow_unused = true
)toml");
  REQUIRE(layout);
  REQUIRE(layout->literal_rules.size() == 2);
  const auto& stride = layout->literal_rules[0];
  CHECK(stride.when_sampler == "ShadowMap");
  CHECK(stride.stage == rex::xenos::LiteralRuleStage::kPixel);
  CHECK(stride.has_equals);
  CHECK(stride.equals == 0x3A800000u);
  CHECK_FALSE(stride.allow_unused);
  const auto& kernel = layout->literal_rules[1];
  CHECK(kernel.when_sampler.empty());
  CHECK(kernel.stage == rex::xenos::LiteralRuleStage::kAny);
  CHECK_FALSE(kernel.has_equals);
  REQUIRE(kernel.anchors.size() == 2);
  CHECK(kernel.anchors[0] == 0.5f);
  CHECK(kernel.anchors[1] == 1.0f);
  CHECK(kernel.within == 0.0029296875f);
  CHECK(kernel.allow_unused);
}

REX_TEST_CASE("A literal rule with equals and near is an error that names the rule",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
equals = 1
near = [0.5]
within = 0.1
expression = "{value}"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[literal_rule]] number 1"));
  CHECK(Mentions(layout.error().message, "'equals' and 'near'"));
}

REX_TEST_CASE("A literal rule needs a match and an expression", "[rexglue][shadergen]") {
  auto no_match = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
expression = "{value}"
)toml");
  REQUIRE_FALSE(no_match);
  CHECK(Mentions(no_match.error().message, "one of 'equals' or 'near' is required"));
  CHECK(Mentions(no_match.error().message, "when_sampler, stage, equals, near, within"));

  auto no_expression = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
equals = 1
)toml");
  REQUIRE_FALSE(no_expression);
  CHECK(Mentions(no_expression.error().message, "'expression' is required"));

  auto no_within = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
near = [0.5]
expression = "{value}"
)toml");
  REQUIRE_FALSE(no_within);
  CHECK(Mentions(no_within.error().message, "'within' is required with 'near'"));

  auto within_with_equals = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
equals = 1
within = 0.1
expression = "{value}"
)toml");
  REQUIRE_FALSE(within_with_equals);
  CHECK(Mentions(within_with_equals.error().message, "'within' goes with 'near'"));
}

REX_TEST_CASE("A literal rule placeholder follows the type of the rule", "[rexglue][shadergen]") {
  auto anchor_with_equals = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
equals = 1
expression = "{anchor} + {value}"
)toml");
  REQUIRE_FALSE(anchor_with_equals);
  CHECK(Mentions(anchor_with_equals.error().message, "{anchor}"));
  CHECK(Mentions(anchor_with_equals.error().message, "allowed placeholders are {value}"));

  auto misspelt = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
near = [0.5]
within = 0.1
expression = "{anchor} + {valu}"
)toml");
  REQUIRE_FALSE(misspelt);
  CHECK(Mentions(misspelt.error().message, "{valu}"));
  CHECK(Mentions(misspelt.error().message, "{value}, {anchor}"));
}

REX_TEST_CASE(
    "A literal rule with a stage that is not known or a key that is not known is an error",
    "[rexglue][shadergen]") {
  auto stage = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
stage = "geometry"
equals = 1
expression = "{value}"
)toml");
  REQUIRE_FALSE(stage);
  CHECK(Mentions(stage.error().message, "'stage' must be"));

  auto key = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
equals = 1
expresion = "{value}"
)toml");
  REQUIRE_FALSE(key);
  CHECK(Mentions(key.error().message, "expresion"));
  CHECK(Mentions(key.error().message, "the allowed keys are"));
}

namespace {

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return lines;
}

}  // namespace

REX_TEST_CASE("The layout template parses back to the reference layout", "[rexglue][shadergen]") {
  const std::string text = rexglue::cli::MakeShaderBindingLayoutTemplate();
  auto layout = rexglue::cli::ParseShaderBindingLayout(text);
  REQUIRE(layout);
  CHECK(*layout == rex::xenos::MakeReferenceLayout());
}

REX_TEST_CASE("The layout template holds every key of the table with a comment line above it",
              "[rexglue][shadergen]") {
  const std::string text = rexglue::cli::MakeShaderBindingLayoutTemplate();
  const std::vector<std::string> lines = SplitLines(text);
  const std::vector<std::string> names = rexglue::cli::GetShaderBindingLayoutKeyNames();
  REQUIRE(names.size() > 20);
  for (const std::string& name : names) {
    size_t at = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string& line = lines[i];
      if (line.rfind(name + " = ", 0) == 0 || line == "[" + name + "]" ||
          line == "[[" + name + "]]" || line == "# [[" + name + "]]") {
        at = i;
        break;
      }
    }
    INFO(name);
    REQUIRE(at < lines.size());
    REQUIRE(at > 0);
    CHECK(lines[at - 1].rfind('#', 0) == 0);
  }
  // Every key line of a plain key has a comment above it, and the comments are one line each.
  for (size_t i = 1; i < lines.size(); ++i) {
    if (!lines[i].empty() && lines[i][0] != '#' && lines[i][0] != '[' &&
        lines[i].find(" = ") != std::string::npos) {
      INFO(lines[i]);
      CHECK_FALSE(lines[i - 1].empty());
    }
  }
}

REX_TEST_CASE("The tables that are empty by default appear as examples that parse when turned on",
              "[rexglue][shadergen]") {
  const std::string text = rexglue::cli::MakeShaderBindingLayoutTemplate();
  const std::regex example(R"(^# (\[\[?[a-z_.]+\]\]?|[a-z_]+ = .*)$)");
  std::string turned_on;
  for (const std::string& line : SplitLines(text)) {
    std::smatch match;
    turned_on += std::regex_match(line, match, example) ? match[1].str() : line;
    turned_on += '\n';
  }
  auto layout = rexglue::cli::ParseShaderBindingLayout(turned_on);
  REQUIRE(layout);
  CHECK(layout->compare_fetch.size() == 1);
  CHECK(layout->literal_rules.size() == 2);
  CHECK(layout->vertex_input_overrides.size() == 1);
  CHECK(layout->literal_rules[0].has_equals);
  CHECK_FALSE(layout->literal_rules[1].has_equals);
}

REX_TEST_CASE("Writing the layout template refuses to overwrite a file unless forced",
              "[rexglue][shadergen]") {
  namespace fs = std::filesystem;
  const fs::path folder = fs::temp_directory_path() / "rexglue_layout_template_test";
  fs::remove_all(folder);
  fs::create_directories(folder);
  const fs::path file = folder / "layout.toml";

  REQUIRE(rexglue::cli::WriteShaderBindingLayoutTemplate(file, false));
  auto loaded = rexglue::cli::LoadShaderBindingLayout(file);
  REQUIRE(loaded);
  CHECK(*loaded == rex::xenos::MakeReferenceLayout());

  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "# mine\n";
  }
  auto refused = rexglue::cli::WriteShaderBindingLayoutTemplate(file, false);
  REQUIRE_FALSE(refused);
  CHECK(Mentions(refused.error().message, "--force"));
  {
    std::ifstream kept(file, std::ios::binary);
    std::string kept_text((std::istreambuf_iterator<char>(kept)), std::istreambuf_iterator<char>());
    CHECK(kept_text == "# mine\n");
  }

  REQUIRE(rexglue::cli::WriteShaderBindingLayoutTemplate(file, true));
  auto replaced = rexglue::cli::LoadShaderBindingLayout(file);
  REQUIRE(replaced);
  fs::remove_all(folder);
}
