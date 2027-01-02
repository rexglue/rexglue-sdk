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

#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "shadergen/shader_binding_layout.h"
#include "shadergen/shadergen_layout.h"

namespace {

using rex::xenos::ShaderUsage;

bool Mentions(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("An empty layout file gives the reference layout", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(layout);
  const auto reference = rex::xenos::MakeReferenceLayout();
  CHECK(layout->header == reference.header);
  CHECK(layout->accuracy.vertex_math == rex::xenos::Accuracy::kFast);
  CHECK(layout->accuracy.pixel_math == rex::xenos::Accuracy::kFast);
  CHECK(layout->accuracy.textures == rex::xenos::Accuracy::kFast);
  CHECK(layout->trim_output);
  CHECK(layout->vertex_inputs.size() == reference.vertex_inputs.size());
  CHECK(layout->interpolators.size() == reference.interpolators.size());
}

REX_TEST_CASE("With the XD3D driver a layout without a base starts from the XD3D layout",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("", true);
  REQUIRE(layout);
  auto named = rexglue::cli::ParseShaderBindingLayout("base = \"xd3d\"\n", true);
  REQUIRE(named);
  const auto xd3d = rex::xenos::MakeXD3DLayout();
  CHECK(layout->header == xd3d.header);
  CHECK(layout->geometry_shaders == xd3d.geometry_shaders);
  CHECK(layout->vertex_inputs.size() == xd3d.vertex_inputs.size());
  CHECK(named->vertex_inputs.size() == xd3d.vertex_inputs.size());
}

REX_TEST_CASE("The reference base does not fit the XD3D driver", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("base = \"reference\"\n", true);
  REQUIRE_FALSE(layout);
  CHECK(layout.error().message ==
        "shader layout: base 'reference' does not fit the driver rexgpu-xd3d");
}

REX_TEST_CASE("The keys of a layout file replace the fields they name", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
header = "title.hlsli"
trim_output = false
alpha_test = false
loop_constant_expression = "g_Loops[{index}]"
descriptor_table_bytes = 32

[accuracy]
vertex_math = "exact"
pixel_math = "exact"
textures = "exact"

[vertex_constants]
push_member = "VertexBlock"
block_name = "VertexBlockBuffer"
cbuffer_register = "b3, space1"
)toml");
  REQUIRE(layout);
  CHECK(layout->header == "title.hlsli");
  CHECK(layout->accuracy.vertex_math == rex::xenos::Accuracy::kExact);
  CHECK(layout->accuracy.pixel_math == rex::xenos::Accuracy::kExact);
  CHECK(layout->accuracy.textures == rex::xenos::Accuracy::kExact);
  CHECK_FALSE(layout->trim_output);
  CHECK_FALSE(layout->alpha_test);
  CHECK(layout->loop_constant_expression == "g_Loops[{index}]");
  CHECK(layout->descriptor_table_bytes == 32);
  CHECK(layout->vertex_constants.push_member == "VertexBlock");
  CHECK(layout->vertex_constants.block_name == "VertexBlockBuffer");
  CHECK(layout->vertex_constants.cbuffer_register == "b3, space1");
  // The pixel block keeps the reference values.
  CHECK(layout->pixel_constants.push_member == "PixelShaderConstants");
}

REX_TEST_CASE("The alpha test variants are off by default and need the alpha test",
              "[rexglue][shadergen]") {
  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK_FALSE(reference->alpha_test_variants);

  auto variants = rexglue::cli::ParseShaderBindingLayout("alpha_test_variants = true\n");
  REQUIRE(variants);
  CHECK(variants->alpha_test_variants);
  CHECK(variants->alpha_test);

  auto refused =
      rexglue::cli::ParseShaderBindingLayout("alpha_test = false\nalpha_test_variants = true\n");
  REQUIRE_FALSE(refused);
  CHECK(refused.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(refused.error().message, "alpha_test_variants requires alpha_test"));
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
format = "16_16_16_16"
integer = true
endian = "8in16"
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
  CHECK(layout->vertex_inputs[0].format == rex::xenos::VertexFormat::k_16_16_16_16);
  CHECK(layout->vertex_inputs[0].is_integer);
  CHECK_FALSE(layout->vertex_inputs[0].is_signed);
  CHECK(layout->vertex_inputs[0].swizzle == "xyzw");
  CHECK(layout->vertex_inputs[0].endian == rex::xenos::Endian128::k8in16);
  CHECK(layout->vertex_inputs[0].location == 9);
  CHECK(layout->vertex_inputs[0].wrapper == "unpack({value}, {index})");
  CHECK(layout->vertex_inputs[1].usage == ShaderUsage::kPosition);
  CHECK(layout->vertex_inputs[1].format == rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  CHECK(layout->vertex_inputs[1].endian == rex::xenos::Endian128::k8in32);
  CHECK(layout->declares_vertex_inputs);

  auto without = rexglue::cli::ParseShaderBindingLayout("trim_output = false\n");
  REQUIRE(without);
  CHECK_FALSE(without->declares_vertex_inputs);
  CHECK(without->vertex_inputs == rex::xenos::MakeReferenceLayout().vertex_inputs);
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
format = "16_16"
signed = true
swizzle = "xy01"
location = 4
)toml");
  REQUIRE(layout);
  const auto* overridden = layout->FindVertexInput(0x00112233AABBCCDD, ShaderUsage::kPosition, 0);
  REQUIRE(overridden != nullptr);
  CHECK(overridden->format == rex::xenos::VertexFormat::k_16_16);
  CHECK(overridden->is_signed);
  CHECK(overridden->swizzle == "xy01");
  CHECK(overridden->location == 4);
  const auto* other = layout->FindVertexInput(0x1, ShaderUsage::kPosition, 0);
  REQUIRE(other != nullptr);
  CHECK(other->format == rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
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
  for (const char* key : {"vertex_math", "pixel_math", "textures"}) {
    for (const char* value : {"\"precise\"", "true"}) {
      INFO(key << " = " << value);
      auto layout = rexglue::cli::ParseShaderBindingLayout(std::string("[accuracy]\n") + key +
                                                           " = " + value + "\n");
      REQUIRE_FALSE(layout);
      CHECK(Mentions(layout.error().message, key));
      CHECK(Mentions(layout.error().message, "\"fast\" or \"exact\""));
    }
  }

  auto unknown = rexglue::cli::ParseShaderBindingLayout("[accuracy]\nmath = \"fast\"\n");
  REQUIRE_FALSE(unknown);
  CHECK(Mentions(unknown.error().message, "vertex_math, pixel_math, textures"));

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

REX_TEST_CASE("A packed, a 16 bit float and a 32 bit fraction input reach the shader as integers",
              "[rexglue][shadergen]") {
  struct Case {
    const char* keys;
    const char* type;
    bool is_packed;
  };
  const Case cases[] = {
      {"format = \"10_11_11\"\nsigned = true\nswizzle = \"xyz1\"", "uint", true},
      {"format = \"11_11_10\"\nswizzle = \"xyz1\"", "uint", true},
      {"format = \"2_10_10_10\"\nsigned = true", "uint", true},
      {"format = \"2_10_10_10\"", "uint4", false},
      {"format = \"32_32\"\nswizzle = \"xy01\"", "uint2", false},
      {"format = \"16_16_FLOAT\"\nswizzle = \"xy01\"", "uint2", false},
      {"format = \"16_16_16_16_FLOAT\"", "uint4", false},
      {"format = \"32_32_FLOAT\"\nswizzle = \"xy01\"", "float2", false},
  };
  for (const Case& test : cases) {
    INFO(test.keys);
    auto layout = rexglue::cli::ParseShaderBindingLayout(
        std::format("[[vertex_input]]\nusage = \"Position\"\n{}\n", test.keys));
    REQUIRE(layout);
    REQUIRE(layout->vertex_inputs.size() == 1);
    CHECK(rex::xenos::GetVertexInputType(layout->vertex_inputs[0]) == test.type);
    CHECK(rex::xenos::IsVertexInputPacked(layout->vertex_inputs[0]) == test.is_packed);
  }
}

REX_TEST_CASE(
    "A vertex input with an unknown format or a signed float format is an error that "
    "names the input",
    "[rexglue][shadergen]") {
  auto unknown = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
format = "8_8"
)toml");
  REQUIRE_FALSE(unknown);
  CHECK(Mentions(unknown.error().message, "[[vertex_input]] number 1"));
  CHECK(Mentions(unknown.error().message, "'8_8'"));
  CHECK(Mentions(unknown.error().message, "32_32_FLOAT"));

  auto signed_float = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
format = "32_FLOAT"
signed = true
swizzle = "x001"
)toml");
  REQUIRE_FALSE(signed_float);
  CHECK(Mentions(signed_float.error().message, "neither signed nor integer"));
}

REX_TEST_CASE("A vertex input swizzle selects only components the format has",
              "[rexglue][shadergen]") {
  auto missing = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
format = "32_32_FLOAT"
)toml");
  REQUIRE_FALSE(missing);
  CHECK(Mentions(missing.error().message, "selects z"));

  auto flipped = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
format = "16_16"
signed = true
swizzle = "xy01"
endian = "8in16"
)toml");
  REQUIRE(flipped);
  CHECK(rex::xenos::GetVertexInputSelectors(flipped->vertex_inputs[0]) == "yx01");

  auto wide = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
format = "32_32_32_FLOAT"
swizzle = "xyz1"
endian = "8in16"
)toml");
  REQUIRE_FALSE(wide);
  CHECK(Mentions(wide.error().message, "16 bit components"));
  CHECK(Mentions(wide.error().message, "32_32_32_FLOAT"));

  auto not_a_selector = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
swizzle = "xyzq"
)toml");
  REQUIRE_FALSE(not_a_selector);
  CHECK(Mentions(not_a_selector.error().message, "x, y, z, w, 0 and 1"));

  auto endian = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[vertex_input]]
usage = "Position"
endian = "16in32"
)toml");
  REQUIRE_FALSE(endian);
  CHECK(Mentions(endian.error().message, "'endian'"));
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

REX_TEST_CASE("An unknown key lists the keys the table is allowed to have",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("loop_constant_expressio = \"x\"\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "the allowed keys are"));
  CHECK(Mentions(layout.error().message, "loop_constant_expression"));
}

REX_TEST_CASE("A shared constant table in the file replaces the reference table",
              "[rexglue][shadergen]") {
  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  REQUIRE(reference->shared_constants.size() == 13);
  CHECK(reference->shared_constants[0].name == "g_BooleansArray");
  CHECK(reference->shared_constants[0].type == rex::xenos::SharedConstantType::kUint4);
  CHECK(reference->shared_constants[0].offset == 256);
  CHECK(reference->shared_constants[0].count == 2);
  CHECK(reference->FindSharedConstant("g_AlphaTestFunction")->offset == 300);
  CHECK(reference->FindSharedConstant("g_StackedTextureMask") == nullptr);
  REQUIRE(reference->FindSharedConstant("g_TextureFetchConstants") != nullptr);
  CHECK(reference->FindSharedConstant("g_TextureFetchConstants")->type ==
        rex::xenos::SharedConstantType::kUint4);
  CHECK(reference->FindSharedConstant("g_TextureFetchConstants")->offset == 320);
  CHECK(reference->FindSharedConstant("g_TextureFetchConstants")->count == 24);
  CHECK(rex::xenos::GetTextureFetchSlotCount(*reference) == 16);
  REQUIRE(reference->FindSharedConstant("g_VertexIndexOffset") != nullptr);
  CHECK(reference->FindSharedConstant("g_VertexIndexOffset")->type ==
        rex::xenos::SharedConstantType::kInt);
  CHECK(reference->FindSharedConstant("g_VertexIndexOffset")->offset == 308);
  REQUIRE(reference->FindSharedConstant("g_VertexIndexMin") != nullptr);
  CHECK(reference->FindSharedConstant("g_VertexIndexMin")->type ==
        rex::xenos::SharedConstantType::kUint);
  CHECK(reference->FindSharedConstant("g_VertexIndexMin")->offset == 312);
  REQUIRE(reference->FindSharedConstant("g_VertexIndexMax") != nullptr);
  CHECK(reference->FindSharedConstant("g_VertexIndexMax")->type ==
        rex::xenos::SharedConstantType::kUint);
  CHECK(reference->FindSharedConstant("g_VertexIndexMax")->offset == 316);
  for (const auto& [name, offset] :
       {std::pair{"g_PointSize", 704u}, {"g_PointSizeMin", 708u}, {"g_PointSizeMax", 712u}}) {
    INFO(name);
    REQUIRE(reference->FindSharedConstant(name) != nullptr);
    CHECK(reference->FindSharedConstant(name)->type == rex::xenos::SharedConstantType::kUint);
    CHECK(reference->FindSharedConstant(name)->offset == offset);
  }
  REQUIRE(reference->FindSharedConstant("g_ExactTextureIndexes") != nullptr);
  CHECK(reference->FindSharedConstant("g_ExactTextureIndexes")->type ==
        rex::xenos::SharedConstantType::kUint4);
  CHECK(reference->FindSharedConstant("g_ExactTextureIndexes")->offset == 720);
  CHECK(reference->FindSharedConstant("g_ExactTextureIndexes")->count == 12);
  REQUIRE(reference->FindSharedConstant("g_VertexElements") != nullptr);
  CHECK(reference->FindSharedConstant("g_VertexElements")->type ==
        rex::xenos::SharedConstantType::kUint4);
  CHECK(reference->FindSharedConstant("g_VertexElements")->offset == 912);
  CHECK(reference->FindSharedConstant("g_VertexElements")->count == 16);

  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[shared_constant]]
name = "g_Scale"
type = "float3"
offset = 260

[[shared_constant]]
name = "g_Rows"
type = "int2"
offset = 272
count = 3
)toml");
  REQUIRE(layout);
  REQUIRE(layout->shared_constants.size() == 2);
  CHECK(layout->shared_constants[0].type == rex::xenos::SharedConstantType::kFloat3);
  CHECK(layout->shared_constants[0].count == 0);
  CHECK(layout->shared_constants[1].count == 3);
  CHECK(layout->FindSharedConstant("g_BooleansArray") == nullptr);
}

REX_TEST_CASE("A shared constant the generated code reads must have the type it reads",
              "[rexglue][shadergen]") {
  struct Case {
    const char* name;
    const char* given;
    const char* expected;
  };
  const Case cases[] = {
      {"g_BooleansArray", "float4", "uint4"},
      {"g_HalfPixelOffset", "float3", "float2"},
      {"g_AlphaTestReference", "uint", "float"},
      {"g_AlphaTestFunction", "int", "uint"},
      {"g_TextureFetchConstants", "float4", "uint4"},
      {"g_VertexIndexOffset", "uint", "int"},
      {"g_VertexIndexMin", "float", "uint"},
      {"g_VertexIndexMax", "int", "uint"},
      {"g_PointSize", "float", "uint"},
      {"g_PointSizeMin", "int", "uint"},
      {"g_PointSizeMax", "uint2", "uint"},
  };
  for (const Case& test : cases) {
    INFO(test.name);
    auto layout = rexglue::cli::ParseShaderBindingLayout(
        std::string("[[shared_constant]]\nname = \"") + test.name + "\"\ntype = \"" + test.given +
        "\"\noffset = 320\n");
    REQUIRE_FALSE(layout);
    const std::string expected = std::string("shared constant '") + test.name +
                                 "' is read by the generated code as " + test.expected + ", not " +
                                 test.given;
    CHECK(Mentions(layout.error().message, expected));
  }
}

REX_TEST_CASE("A shared constant table that cannot be laid out is an error that names the entry",
              "[rexglue][shadergen]") {
  struct Case {
    const char* entries;
    const char* expected;
  };
  const Case cases[] = {
      {"name = \"a\"\ntype = \"float\"\noffset = 256\n"
       "[[shared_constant]]\nname = \"a\"\ntype = \"float\"\noffset = 260\n",
       "'a' is declared twice"},
      {"name = \"a\"\ntype = \"float4\"\noffset = 256\n"
       "[[shared_constant]]\nname = \"b\"\ntype = \"float\"\noffset = 268\n",
       "'b' at offset 268 overlaps 'a'"},
      {"name = \"a\"\ntype = \"float\"\noffset = 258\n", "not a multiple of 4"},
      {"name = \"a\"\ntype = \"float2\"\noffset = 268\n", "crosses a 16 byte row"},
      {"name = \"a\"\ntype = \"float4\"\noffset = 264\n", "crosses a 16 byte row"},
      {"name = \"a\"\ntype = \"float\"\noffset = 264\ncount = 2\n", "not a multiple of 16"},
      {"name = \"a\"\ntype = \"float\"\noffset = 252\n", "overlaps the descriptor tables"},
      {"name = \"1a\"\ntype = \"float\"\noffset = 256\n", "is not an HLSL identifier"},
      {"name = \"a\"\ntype = \"float5\"\noffset = 256\n", "the type 'float5' is not known"},
      {"name = \"a\"\noffset = 256\n", "'type' is required"},
      {"name = \"a\"\ntype = \"float\"\n", "'offset' is required"},
  };
  for (const Case& test : cases) {
    INFO(test.expected);
    auto layout =
        rexglue::cli::ParseShaderBindingLayout(std::string("[[shared_constant]]\n") + test.entries);
    REQUIRE_FALSE(layout);
    CHECK(Mentions(layout.error().message, test.expected));
  }

  auto tables = rexglue::cli::ParseShaderBindingLayout("descriptor_table_bytes = 128\n");
  REQUIRE_FALSE(tables);
  CHECK(Mentions(tables.error().message, "overlaps the descriptor tables"));
}

REX_TEST_CASE("Two entries for one interpolator are an error", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[[interpolator]]\nusage = \"TexCoord\"\nindex = 0\n"
      "[[interpolator]]\nusage = \"TexCoord\"\nindex = 1\n"
      "[[interpolator]]\nusage = \"TexCoord\"\nindex = 0\ncentroid = true\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message,
                 "[[interpolator]] number 3: the usage TEXCOORD with index 0 repeats number 1"));
}

REX_TEST_CASE("The metal table names the function and the buffers of a Metal shader",
              "[rexglue][shadergen]") {
  const rex::xenos::MetalBindings reference = rex::xenos::MakeReferenceLayout().metal;
  CHECK(reference.entry == "shaderMain");
  CHECK(reference.address_buffer == 0);
  CHECK(reference.texture_2d_heap == 1);
  CHECK(reference.texture_3d_heap == 2);
  CHECK(reference.texture_cube_heap == 3);
  CHECK(reference.texture_2d_array_heap == 4);
  CHECK(reference.sampler_heap == 5);
  CHECK(reference.exact_texture_2d_heap == 6);
  CHECK(reference.exact_texture_3d_heap == 7);
  CHECK(reference.exact_texture_cube_heap == 8);
  CHECK(reference.exact_texture_2d_array_heap == 9);
  CHECK(reference.point_entry == "shaderMainPoints");

  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[metal]\nentry = \"titleMain\"\naddress_buffer = 12\nsampler_heap = 30\n"
      "point_entry = \"titlePoints\"\n");
  REQUIRE(layout);
  rex::xenos::MetalBindings expected = reference;
  expected.entry = "titleMain";
  expected.address_buffer = 12;
  expected.sampler_heap = 30;
  expected.point_entry = "titlePoints";
  CHECK(layout->metal == expected);

  auto no_points = rexglue::cli::ParseShaderBindingLayout("[metal]\npoint_entry = \"\"\n");
  REQUIRE(no_points);
  CHECK(no_points->metal.point_entry.empty());
  CHECK(no_points->metal.entry == "shaderMain");

  const std::pair<const char*, const char*> errors[] = {
      {"[metal]\nentry = \"main\"\n", "[metal] 'entry' must be an identifier other than main"},
      {"[metal]\nentry = \"9lives\"\n", "not '9lives'"},
      {"[metal]\nentry = \"\"\n", "[metal] 'entry' must be an identifier"},
      {"[metal]\npoint_entry = \"main\"\n",
       "[metal] 'point_entry' must be empty or an identifier other than main"},
      {"[metal]\npoint_entry = \"two words\"\n", "not 'two words'"},
      {"[metal]\npoint_entry = \"shaderMain\"\n",
       "[metal] 'entry' and 'point_entry' are both 'shaderMain'"},
      {"[metal]\nentry = \"shaderMainPoints\"\n",
       "[metal] 'entry' and 'point_entry' are both 'shaderMainPoints'"},
      {"[metal]\naddress_buffer = 31\n", "[metal] 'address_buffer' must be at most 30, not 31"},
      {"[metal]\ntexture_3d_heap = 0\n",
       "[metal] 'address_buffer' and 'texture_3d_heap' are both buffer 0"},
      {"[metal]\nsampler_heap = \"5\"\n", "sampler_heap"},
      {"[metal]\nheap = 5\n", "heap"},
      {"metal = 5\n", "'metal' must be a table"},
  };
  for (const auto& [text, message] : errors) {
    INFO(text);
    auto bad = rexglue::cli::ParseShaderBindingLayout(text);
    REQUIRE_FALSE(bad);
    CHECK(Mentions(bad.error().message, message));
  }
}

REX_TEST_CASE("The compile.metal table holds the arguments of the Metal compiler",
              "[rexglue][shadergen]") {
  const rex::xenos::MetalCompileArguments reference =
      rex::xenos::MakeReferenceLayout().metal_compile;
  CHECK(reference.arguments.empty());
  CHECK(reference.vertex_arguments.empty());
  CHECK(reference.pixel_arguments.empty());
  CHECK(reference.standard == "metal3.0");
  CHECK(reference.minimum_os == "13.0");
  CHECK(reference.sdk == "macosx");

  auto layout = rexglue::cli::ParseShaderBindingLayout(R"(
[compile.metal]
arguments = ["-D", "TITLE=1"]
vertex_arguments = ["-D", "VERTEX"]
pixel_arguments = ["-D", "PIXEL"]
standard = "metal3.1"
minimum_os = "17.0"
sdk = "iphoneos"
)");
  INFO((layout ? std::string() : layout.error().message));
  REQUIRE(layout);
  rex::xenos::MetalCompileArguments expected;
  expected.arguments = {"-D", "TITLE=1"};
  expected.vertex_arguments = {"-D", "VERTEX"};
  expected.pixel_arguments = {"-D", "PIXEL"};
  expected.standard = "metal3.1";
  expected.minimum_os = "17.0";
  expected.sdk = "iphoneos";
  CHECK(layout->metal_compile == expected);
  // The other targets keep their arguments.
  CHECK(layout->dxil == rex::xenos::MakeReferenceLayout().dxil);

  const std::pair<const char*, const char*> errors[] = {
      {"[compile.metal]\nsdk = \"watchos\"\n", "[compile.metal] 'sdk' must be \"macosx\""},
      {"[compile.metal]\nminimum_os = \"macos13\"\n", "[compile.metal] 'minimum_os' must be"},
      {"[compile.metal]\nminimum_os = \"13.\"\n", "[compile.metal] 'minimum_os' must be"},
      {"[compile.metal]\nstandard = \"\"\n", "[compile.metal] 'standard' must be"},
      {"[compile.metal]\nstandard = \"metal 3\"\n", "[compile.metal] 'standard' must be"},
      {"[compile.metal]\narguments = \"-D\"\n", "[compile.metal] 'arguments' must be an array"},
      {"[compile.metal]\nprofile = \"x\"\n", "profile"},
      {"[compile]\nmetal = 3\n", "'compile.metal' must be a table"},
      {"[compile.msl]\narguments = []\n", "msl"},
  };
  for (const auto& [text, message] : errors) {
    INFO(text);
    auto bad = rexglue::cli::ParseShaderBindingLayout(text);
    REQUIRE_FALSE(bad);
    CHECK(Mentions(bad.error().message, message));
  }

  // The template holds the table at its reference values and parses to the reference layout.
  const std::string text = rexglue::cli::MakeShaderBindingLayoutTemplate();
  CHECK(Mentions(text, "[compile.metal]\n"));
  CHECK(Mentions(text, "standard = \"metal3.0\"\n"));
  CHECK(Mentions(text, "minimum_os = \"13.0\"\n"));
  CHECK(Mentions(text, "sdk = \"macosx\"\n"));
  auto parsed = rexglue::cli::ParseShaderBindingLayout(text);
  REQUIRE(parsed);
  CHECK(parsed->metal_compile == reference);
}

REX_TEST_CASE("A descriptor table size that is 0 or not a multiple of 16 is an error",
              "[rexglue][shadergen]") {
  for (const char* size : {"0", "8", "24"}) {
    INFO(size);
    auto layout = rexglue::cli::ParseShaderBindingLayout(std::string("descriptor_table_bytes = ") +
                                                         size + "\n");
    REQUIRE_FALSE(layout);
    const std::string expected =
        std::string("descriptor_table_bytes must be at least 16 and a multiple of 16, not ") + size;
    CHECK(Mentions(layout.error().message, expected));
  }
}

REX_TEST_CASE("A compare fetch rule is read with its shaders, register and function",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["0x00112233AABBCCDD", "44556677"]
register = 3
function = "shadowCompare({texture}, {uv}, {ref})"

[[compare_fetch]]
shaders = ["0x00112233AABBCCDD"]
register = 4
function = "cascadeCompare({texture}, {uv}, {ref})"
allow_unused = true
)toml");
  REQUIRE(layout);
  REQUIRE(layout->compare_fetch.size() == 2);
  CHECK(layout->compare_fetch[0].shaders == std::vector<rex::u64>{0x00112233AABBCCDD, 0x44556677});
  CHECK(layout->compare_fetch[0].register_index == 3);
  CHECK(layout->compare_fetch[0].function == "shadowCompare({texture}, {uv}, {ref})");
  CHECK_FALSE(layout->compare_fetch[0].allow_unused);
  CHECK(layout->compare_fetch[1].register_index == 4);
  CHECK(layout->compare_fetch[1].allow_unused);

  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK(reference->compare_fetch.empty());
}

REX_TEST_CASE("A compare fetch rule with a wrong key names the rule and the allowed set",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1"]
register = 1
function = "f({uv})"

[[compare_fetch]]
shaders = ["1"]
register = 2
function = "f({uv})"
funtion = "g"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 2"));
  CHECK(Mentions(layout.error().message, "funtion"));
  CHECK(Mentions(layout.error().message, "shaders, register, function, allow_unused"));
}

REX_TEST_CASE("A compare fetch rule needs shaders, a register and a function",
              "[rexglue][shadergen]") {
  auto no_shaders = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
register = 1
function = "f({uv})"
)toml");
  REQUIRE_FALSE(no_shaders);
  CHECK(Mentions(no_shaders.error().message, "[[compare_fetch]] number 1"));
  CHECK(Mentions(no_shaders.error().message, "'shaders' must be a list of hashes"));

  auto empty_shaders = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = []
register = 1
function = "f({uv})"
)toml");
  REQUIRE_FALSE(empty_shaders);
  CHECK(Mentions(empty_shaders.error().message, "'shaders' must be a list of hashes"));

  auto bad_hash = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["xyz"]
register = 1
function = "f({uv})"
)toml");
  REQUIRE_FALSE(bad_hash);
  CHECK(Mentions(bad_hash.error().message,
                 "'shaders' has \"xyz\", which is neither a hexadecimal hash"));

  auto no_register = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1"]
function = "f({uv})"
)toml");
  REQUIRE_FALSE(no_register);
  CHECK(Mentions(no_register.error().message, "'register' is required"));

  auto no_function = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1"]
register = 1
)toml");
  REQUIRE_FALSE(no_function);
  CHECK(Mentions(no_function.error().message, "'function' is required"));
}

REX_TEST_CASE("A placeholder a compare fetch function does not take is an error",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1"]
register = 1
function = "f({tex}, {uv})"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 1"));
  CHECK(Mentions(layout.error().message, "{tex}"));
  CHECK(Mentions(layout.error().message, "{texture}, {uv}, {ref}"));
}

REX_TEST_CASE("Two compare fetch rules for one shader and register are an error",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1", "2"]
register = 1
function = "f({uv})"

[[compare_fetch]]
shaders = ["2", "3"]
register = 1
function = "g({uv})"
)toml");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[compare_fetch]] number 2"));
  CHECK(Mentions(layout.error().message, "number 1"));

  auto other_register = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["1"]
register = 1
function = "f({uv})"

[[compare_fetch]]
shaders = ["1"]
register = 2
function = "g({uv})"
)toml");
  CHECK(other_register);
}

REX_TEST_CASE("A literal rule is read with its shaders, literals and expression",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
shaders = ["0x00112233AABBCCDD"]
literals = ["c7.x"]
expression = "({value} * g_Scale)"

[[literal_rule]]
shaders = ["0x00112233AABBCCDD", "5"]
literals = ["c7.wy", "c255.z"]
expression = "({value} + g_Scale)"
allow_unused = true
)toml");
  REQUIRE(layout);
  REQUIRE(layout->literal_rules.size() == 2);
  using Literals = std::vector<rex::xenos::LiteralComponent>;
  const auto& first = layout->literal_rules[0];
  CHECK(first.shaders == std::vector<rex::u64>{0x00112233AABBCCDD});
  CHECK(first.literals == Literals{{7, 0}});
  CHECK(first.expression == "({value} * g_Scale)");
  CHECK_FALSE(first.allow_unused);
  const auto& second = layout->literal_rules[1];
  CHECK(second.shaders.size() == 2);
  CHECK(second.literals == Literals{{7, 3}, {7, 1}, {255, 2}});
  CHECK(second.allow_unused);
}

REX_TEST_CASE("A literal rule needs its shaders, literals and expression", "[rexglue][shadergen]") {
  auto no_literals = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
shaders = ["1"]
expression = "{value}"
)toml");
  REQUIRE_FALSE(no_literals);
  CHECK(Mentions(no_literals.error().message, "[[literal_rule]] number 1"));
  CHECK(Mentions(no_literals.error().message, "'literals' must be a list"));

  auto no_expression = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
shaders = ["1"]
literals = ["c1.x"]
)toml");
  REQUIRE_FALSE(no_expression);
  CHECK(Mentions(no_expression.error().message, "'expression' is required"));

  auto no_shaders = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
literals = ["c1.x"]
expression = "{value}"
)toml");
  REQUIRE_FALSE(no_shaders);
  CHECK(Mentions(no_shaders.error().message, "'shaders' must be a list of hashes"));
}

REX_TEST_CASE("A literal that is no register with components is an error", "[rexglue][shadergen]") {
  const auto parse = [](const std::string& literals) {
    return rexglue::cli::ParseShaderBindingLayout(
        "[[literal_rule]]\nshaders = [\"1\"]\nexpression = \"{value}\"\nliterals = " + literals);
  };
  for (const char* const text : {"", "c1", "c1.", "c.x", ".x", "1.x", "r1.x", "c1.v", "c1.x ",
                                 "c-1.x", "c256.x", "c1.x.y"}) {
    INFO(text);
    auto layout = parse(std::format("[\"{}\"]", text));
    REQUIRE_FALSE(layout);
    CHECK(Mentions(layout.error().message, std::format("'literals' has \"{}\"", text)));
  }
  CHECK_FALSE(parse("[]"));
  CHECK_FALSE(parse("[7]"));
  CHECK_FALSE(parse("\"c1.x\""));
  for (const char* const list : {R"(["c1.xx"])", R"(["c1.xy", "c1.x"])"}) {
    INFO(list);
    auto layout = parse(list);
    REQUIRE_FALSE(layout);
    CHECK(Mentions(layout.error().message, "'literals' has c1.x more than once"));
  }
}

REX_TEST_CASE(
    "A literal rule placeholder that is not known is an error and a key that is not "
    "known is an error",
    "[rexglue][shadergen]") {
  auto misspelt = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
shaders = ["1"]
literals = ["c1.x"]
expression = "{anchor} + {valu}"
)toml");
  REQUIRE_FALSE(misspelt);
  CHECK(Mentions(misspelt.error().message, "{anchor}"));
  CHECK(Mentions(misspelt.error().message, "allowed placeholders are {value}"));

  auto key = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[literal_rule]]
shaders = ["1"]
literals = ["c1.x"]
expresion = "{value}"
)toml");
  REQUIRE_FALSE(key);
  CHECK(Mentions(key.error().message, "expresion"));
  CHECK(Mentions(key.error().message, "the allowed keys are"));
}

REX_TEST_CASE("Two literal rules for one shader and literal are an error", "[rexglue][shadergen]") {
  const auto parse = [](const char* shader, const char* literal) {
    return rexglue::cli::ParseShaderBindingLayout(std::format(R"toml(
[[literal_rule]]
shaders = ["1"]
literals = ["c2.xy"]
expression = "{{value}}"

[[literal_rule]]
shaders = ["{}", "9"]
literals = ["c3.y", "{}"]
expression = "{{value}} + 1.0"
)toml",
                                                              shader, literal));
  };
  auto layout = parse("1", "c2.zy");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "[[literal_rule]] number 2"));
  CHECK(Mentions(layout.error().message, "the literal c2.y has the rule number 1"));
  CHECK(parse("1", "c2.z"));
  CHECK(parse("2", "c2.y"));
}

REX_TEST_CASE("A shader name takes the place of the hash in every key", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
[[compare_fetch]]
shaders = ["ground", "0x5"]
register = 1
function = "f({uv})"

[[literal_rule]]
shaders = ["ground"]
literals = ["c1.x"]
expression = "{value}"

[[exact_texture]]
shaders = ["sky dome"]
slots = [0]

[[fetch_constant_texture]]
shaders = ["sky dome"]
slots = [1]

[[texture_class]]
words = [0x800, 0x6, 0, 0xA80D10, 0, 0x200]
shaders = ["ground"]

[[vertex_input_override]]
shader = "sky dome"

[[vertex_input_override.input]]
usage = "Position"
location = 4

[shader_names]
ground = "0x00112233AABBCCDD"
"sky dome" = "7"
)toml");
  REQUIRE(layout);
  constexpr rex::u64 kGround = 0x00112233AABBCCDD;
  CHECK(layout->shader_names ==
        std::map<rex::u64, std::string>{{kGround, "ground"}, {7, "sky dome"}});
  CHECK(layout->compare_fetch[0].shaders == std::vector<rex::u64>{kGround, 5});
  CHECK(layout->literal_rules[0].shaders == std::vector<rex::u64>{kGround});
  CHECK(layout->exact_texture_rules[0].shaders == std::vector<rex::u64>{7});
  CHECK(layout->fetch_constant_texture_rules[0].shaders == std::vector<rex::u64>{7});
  CHECK(layout->texture_classes[0].shaders == std::vector<rex::u64>{kGround});
  CHECK(layout->vertex_input_overrides[0].shader_hash == 7);
}

REX_TEST_CASE("A shader name that is not known or not usable is an error", "[rexglue][shadergen]") {
  auto unknown = rexglue::cli::ParseShaderBindingLayout(R"toml(
[shader_names]
ground = "0x1"

[[literal_rule]]
shaders = ["grond"]
literals = ["c1.x"]
expression = "{value}"
)toml");
  REQUIRE_FALSE(unknown);
  CHECK(Mentions(unknown.error().message, "[[literal_rule]] number 1"));
  CHECK(Mentions(unknown.error().message, "'shaders' has \"grond\""));

  for (const char* const names :
       {"face = \"0x1\"", "0x12 = \"0x1\"", "\"\" = \"0x1\"", "ground = \"sky\"", "ground = 1",
        "ground = \"0x1\"\nsky = \"1\""}) {
    INFO(names);
    auto layout = rexglue::cli::ParseShaderBindingLayout(std::string("[shader_names]\n") + names);
    REQUIRE_FALSE(layout);
    CHECK(Mentions(layout.error().message, "[shader_names]"));
  }
  CHECK_FALSE(rexglue::cli::ParseShaderBindingLayout("shader_names = 1"));
}

REX_TEST_CASE("The vertex formats of the layout are read by their names", "[rexglue][shadergen]") {
  using rex::xenos::VertexFormat;
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\nvertex_formats = [\"8_8_8_8\", \"32_32_32_FLOAT\"]\n");
  REQUIRE(layout);
  CHECK(layout->vertex_formats ==
        std::vector<VertexFormat>{VertexFormat::k_8_8_8_8, VertexFormat::k_32_32_32_FLOAT});

  auto unknown = rexglue::cli::ParseShaderBindingLayout("vertex_formats = [\"8_8\"]\n");
  REQUIRE_FALSE(unknown);
  CHECK(Mentions(unknown.error().message, "'vertex_formats'"));
  CHECK(Mentions(unknown.error().message, "not '8_8'"));
  CHECK(Mentions(unknown.error().message, "16_16_16_16_FLOAT"));

  CHECK_FALSE(rexglue::cli::ParseShaderBindingLayout("vertex_formats = \"8_8_8_8\"\n"));
}

REX_TEST_CASE("A texture class is read with its words, shaders and slots", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
texture_class_limit = 3

[[texture_class]]
words = [0x800, 0x6, 0, 0xA80D10, 0, 0x200]

[[texture_class]]
words = [0x800, 0x6, 0, 0x280D10, 0, 0x200]
shaders = ["0x00112233AABBCCDD", "5"]
slots = [0, 31]
allow_unused = true
)toml");
  REQUIRE(layout);
  CHECK(layout->texture_class_limit == 3);
  REQUIRE(layout->texture_classes.size() == 2);
  const auto& first = layout->texture_classes[0];
  CHECK(first.words == std::array<rex::u32, 6>{0x800, 6, 0, 0xA80D10, 0, 0x200});
  CHECK(first.shaders.empty());
  CHECK(first.slots.empty());
  CHECK_FALSE(first.allow_unused);
  const auto& second = layout->texture_classes[1];
  CHECK(second.shaders == std::vector<rex::u64>{0x00112233AABBCCDD, 5});
  CHECK(second.slots == std::vector<rex::u32>{0, 31});
  CHECK(second.allow_unused);
}

REX_TEST_CASE("A texture class with a wrong key or value is an error", "[rexglue][shadergen]") {
  const auto get_error = [](const std::string& keys) {
    auto layout = rexglue::cli::ParseShaderBindingLayout("[[texture_class]]\n" + keys);
    INFO(keys);
    REQUIRE_FALSE(layout);
    CHECK(Mentions(layout.error().message, "[[texture_class]] number 1"));
    return layout.error().message;
  };
  const std::string words = "words = [0, 6, 0, 0, 0, 0]\n";
  CHECK(Mentions(get_error(words + "slot = [1]\n"), "words, shaders, slots, allow_unused"));
  for (const char* wrong : {"", "words = 6\n", "words = [0, 6]\n"}) {
    CHECK(Mentions(get_error(wrong), "'words' must be a list of six whole numbers"));
  }
  for (const char* wrong : {"words = [0, -1, 0, 0, 0, 0]\n", "words = [0, 6, 0, 0, 0, \"1\"]\n",
                            "words = [0x100000000, 6, 0, 0, 0, 0]\n"}) {
    CHECK(Mentions(get_error(wrong), "'words' must hold whole numbers from 0 to 4294967295"));
  }
  // The size, and the exponent bias beside a filter.
  const std::string size = get_error("words = [0, 6, 0x1F, 0, 0, 0]\n");
  CHECK(Mentions(size, "word 2 of 'words' has the bits 0x0000001F"));
  CHECK(Mentions(size, "the class bits of the word are 0x00000000"));
  CHECK(Mentions(get_error("words = [0, 6, 0, 0x82000, 0, 0]\n"),
                 "word 3 of 'words' has the bits 0x00002000"));
  CHECK(Mentions(get_error(words + "shaders = []\n"), "'shaders' must be a list of hashes"));
  CHECK(Mentions(get_error(words + "slots = []\n"), "'slots' must be a list of fetch constants"));
  CHECK(Mentions(get_error(words + "slots = [32]\n"),
                 "'slots' must hold whole numbers from 0 to 31"));
}

REX_TEST_CASE("A texture class that repeats for one shader and slot is an error",
              "[rexglue][shadergen]") {
  const auto parse = [](const std::string& first, const std::string& second) {
    const std::string words = "[[texture_class]]\nwords = [0, 6, 0, 0, 0, 0]\n";
    return rexglue::cli::ParseShaderBindingLayout(words + first + words + second);
  };
  const std::pair<const char*, const char*> repeats[] = {
      {"", ""},
      {"", "shaders = [\"1\"]\nslots = [2]\n"},
      {"shaders = [\"1\", \"2\"]\n", "shaders = [\"2\"]\n"},
      {"slots = [1, 2]\n", "slots = [2]\nshaders = [\"1\"]\n"},
  };
  for (const auto& [first, second] : repeats) {
    INFO(first << second);
    auto layout = parse(first, second);
    REQUIRE_FALSE(layout);
    CHECK(
        Mentions(layout.error().message, "[[texture_class]] number 2: the class repeats number 1"));
  }
  CHECK(parse("shaders = [\"1\"]\n", "shaders = [\"2\"]\n"));
  CHECK(parse("shaders = [\"1\"]\nslots = [1]\n", "shaders = [\"1\"]\nslots = [2]\n"));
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
          line == "[[" + name + "]]" || line == "# [[" + name + "]]" ||
          line == "# [" + name + "]") {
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
  // The value texture example reads rows that the reference table does not hold.
  auto without_rows = rexglue::cli::ParseShaderBindingLayout(turned_on);
  REQUIRE_FALSE(without_rows);
  CHECK(Mentions(without_rows.error().message, "[[value_texture]] needs the shared constant"));
  turned_on +=
      "[[shared_constant]]\nname = \"g_TextureValues\"\ntype = \"float4\"\noffset = 1168\n"
      "count = 12\n";
  auto layout = rexglue::cli::ParseShaderBindingLayout(turned_on);
  REQUIRE(layout);
  CHECK(layout->compare_fetch.size() == 1);
  CHECK(layout->literal_rules.size() == 2);
  CHECK(layout->exact_texture_rules.size() == 1);
  CHECK(layout->fetch_constant_texture_rules.size() == 1);
  CHECK(layout->value_texture_rules.size() == 1);
  CHECK(layout->texture_classes.size() == 1);
  CHECK(layout->vertex_input_overrides.size() == 1);
  CHECK(layout->literal_rules[0].literals.size() == 3);
  CHECK(layout->literal_rules[1].literals.size() == 1);
  CHECK(layout->shader_names.size() == 1);
  CHECK(layout->declares_vertex_inputs);
  CHECK(layout->vertex_inputs == rex::xenos::MakeReferenceLayout().vertex_inputs);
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

REX_TEST_CASE("The layout reads the exact texture key and rules", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[accuracy]\ntextures = \"exact\"\n[[exact_texture]]\n"
      "[[exact_texture]]\nshaders = [\"5\"]\nslots = [0, 31]\nallow_unused = true\n");
  REQUIRE(layout);
  CHECK(layout->accuracy.textures == rex::xenos::Accuracy::kExact);
  REQUIRE(layout->exact_texture_rules.size() == 2);
  CHECK(layout->exact_texture_rules[0] == rex::xenos::ExactTextureRule{});
  CHECK(layout->exact_texture_rules[1] == rex::xenos::ExactTextureRule{{5}, {0, 31}, true});

  auto wrong = rexglue::cli::ParseShaderBindingLayout("[[exact_texture]]\nwords = []\n");
  REQUIRE_FALSE(wrong);
  CHECK(Mentions(wrong.error().message, "[[exact_texture]] number 1"));
  CHECK(Mentions(wrong.error().message, "shaders, slots, allow_unused"));
}

REX_TEST_CASE("The layout reads the fetch constant texture rules", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "[[fetch_constant_texture]]\n"
      "[[fetch_constant_texture]]\nshaders = [\"5\"]\nslots = [0, 31]\nallow_unused = true\n");
  REQUIRE(layout);
  REQUIRE(layout->fetch_constant_texture_rules.size() == 2);
  CHECK(layout->fetch_constant_texture_rules[0] == rex::xenos::FetchConstantTextureRule{});
  CHECK(layout->fetch_constant_texture_rules[1] ==
        rex::xenos::FetchConstantTextureRule{{5}, {0, 31}, true});

  auto wrong = rexglue::cli::ParseShaderBindingLayout("[[fetch_constant_texture]]\nwords = []\n");
  REQUIRE_FALSE(wrong);
  CHECK(Mentions(wrong.error().message, "[[fetch_constant_texture]] number 1"));
  CHECK(Mentions(wrong.error().message, "shaders, slots, allow_unused"));
}

REX_TEST_CASE("The layout reads the value texture rules", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n"
      "[[value_texture]]\n"
      "[[value_texture]]\nshaders = [\"5\"]\nslots = [0, 31]\nallow_unused = true\n");
  REQUIRE(layout);
  REQUIRE(layout->value_texture_rules.size() == 2);
  CHECK(layout->value_texture_rules[0] == rex::xenos::ValueTextureRule{});
  CHECK(layout->value_texture_rules[1] == rex::xenos::ValueTextureRule{{5}, {0, 31}, true});

  auto wrong =
      rexglue::cli::ParseShaderBindingLayout("base = \"xd3d\"\n[[value_texture]]\nwords = []\n");
  REQUIRE_FALSE(wrong);
  CHECK(Mentions(wrong.error().message, "[[value_texture]] number 1"));
  CHECK(Mentions(wrong.error().message, "shaders, slots, allow_unused"));
}

REX_TEST_CASE("A value texture rule adds the rows of its slots after the other shared constants",
              "[rexglue][shadergen]") {
  const auto base = rex::xenos::MakeXD3DLayout();
  auto every = rexglue::cli::ParseShaderBindingLayout("base = \"xd3d\"\n[[value_texture]]\n");
  REQUIRE(every);
  REQUIRE(every->shared_constants.size() == base.shared_constants.size() + 1);
  CHECK(every->shared_constants.back() ==
        rex::xenos::SharedConstant{"g_TextureValues", rex::xenos::SharedConstantType::kFloat4, 2528,
                                   96});
  CHECK(rex::xenos::GetTextureValueSlotCount(*every) == 32);
  for (const rex::xenos::SharedConstant& constant : base.shared_constants) {
    INFO(constant.name);
    const rex::xenos::SharedConstant* kept = every->FindSharedConstant(constant.name);
    REQUIRE(kept != nullptr);
    CHECK(*kept == constant);
  }

  // The highest slot of the rules bounds the rows.
  auto listed = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n[[value_texture]]\nslots = [0, 3]\n[[value_texture]]\nslots = [1]\n");
  REQUIRE(listed);
  CHECK(listed->shared_constants.back() ==
        rex::xenos::SharedConstant{"g_TextureValues", rex::xenos::SharedConstantType::kFloat4, 2528,
                                   12});
  CHECK(rex::xenos::GetTextureValueSlotCount(*listed) == 4);

  auto with_project = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n[[value_texture]]\nslots = [0, 3]\n"
      "[[shared_constant]]\nname = \"g_Scale\"\ntype = \"float4\"\noffset = 2560\ncount = 2\n");
  REQUIRE(with_project);
  const rex::xenos::SharedConstant* scale = with_project->FindSharedConstant("g_Scale");
  REQUIRE(scale != nullptr);
  CHECK(scale->offset == 2560);
  CHECK(with_project->shared_constants.back() ==
        rex::xenos::SharedConstant{"g_TextureValues", rex::xenos::SharedConstantType::kFloat4, 2592,
                                   12});
}

REX_TEST_CASE("A layout without a value texture rule has the shared constants of the base",
              "[rexglue][shadergen]") {
  auto xd3d = rexglue::cli::ParseShaderBindingLayout("base = \"xd3d\"\n");
  REQUIRE(xd3d);
  CHECK(*xd3d == rex::xenos::MakeXD3DLayout());
  CHECK(rex::xenos::GetTextureValueSlotCount(*xd3d) == 0);
  auto reference = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(reference);
  CHECK(*reference == rex::xenos::MakeReferenceLayout());

  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  rex::xenos::AddTextureValueConstant(layout);
  CHECK(layout == rex::xenos::MakeXD3DLayout());
}

REX_TEST_CASE(
    "The rows of the value texture rules are the renderer's with the base xd3d and the "
    "project's with another base",
    "[rexglue][shadergen]") {
  constexpr const char* kRows =
      "[[shared_constant]]\nname = \"g_TextureValues\"\ntype = \"{}\"\noffset = 2528\n"
      "count = {}\n";
  for (const char* rules : {"", "[[value_texture]]\n"}) {
    auto named = rexglue::cli::ParseShaderBindingLayout(
        std::format("base = \"xd3d\"\n{}{}", rules, std::format(kRows, "float4", 6)));
    REQUIRE_FALSE(named);
    CHECK(
        Mentions(named.error().message,
                 "[[shared_constant]] number 1: the renderer of the SDK fills the shared constant "
                 "'g_TextureValues'"));
  }

  auto missing = rexglue::cli::ParseShaderBindingLayout("[[value_texture]]\n");
  REQUIRE_FALSE(missing);
  CHECK(Mentions(missing.error().message,
                 "[[value_texture]] needs the shared constant g_TextureValues of type float4 with "
                 "3 rows for each slot"));
  for (const auto& [type, count] :
       {std::pair{"uint4", 6}, std::pair{"float4", 4}, std::pair{"float4", 0}}) {
    INFO(type << " " << count);
    auto wrong = rexglue::cli::ParseShaderBindingLayout(
        std::format("[[value_texture]]\n{}", std::format(kRows, type, count)));
    REQUIRE_FALSE(wrong);
    CHECK(Mentions(wrong.error().message, "[[value_texture]] needs the shared constant"));
  }

  auto declared = rexglue::cli::ParseShaderBindingLayout(
      std::format("[[value_texture]]\n{}", std::format(kRows, "float4", 6)));
  REQUIRE(declared);
  REQUIRE(declared->shared_constants.size() == 1);
  CHECK(declared->shared_constants[0] ==
        rex::xenos::SharedConstant{"g_TextureValues", rex::xenos::SharedConstantType::kFloat4, 2528,
                                   6});
  CHECK(rex::xenos::GetTextureValueSlotCount(*declared) == 2);
  // Without a rule the project has a constant of its own with the name.
  CHECK(rexglue::cli::ParseShaderBindingLayout(std::format(kRows, "uint4", 4)));
}

REX_TEST_CASE("The base xd3d gives the layout of an XD3D renderer", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"toml(
base = "xd3d"
trim_output = false
)toml");
  REQUIRE(layout);
  CHECK(layout->header == rex::xenos::kReferenceShaderXD3DName);
  CHECK(layout->geometry_shaders);
  CHECK_FALSE(layout->trim_output);
  CHECK(layout->shared_cbuffer_register == "b2, space10");
  const auto offset_of = [&layout](std::string_view name) {
    const rex::xenos::SharedConstant* constant = layout->FindSharedConstant(name);
    REQUIRE(constant != nullptr);
    return constant->offset;
  };
  CHECK(offset_of("g_BooleansArray") == 512);
  CHECK(offset_of("g_VertexElements") == 2080);
  CHECK(offset_of("g_AlphaToCoverage") == 2408);
  CHECK(offset_of("g_ClipPlaneCullOnly") == 2412);
  CHECK(offset_of("g_ClipPlanes") == 2416);
  CHECK(offset_of("g_HalfPixelSize") == 2512);
  const rex::xenos::VertexInputBinding* color = layout->FindVertexInput(0, ShaderUsage::kColor, 0);
  REQUIRE(color != nullptr);
  CHECK(color->location == 13);
  CHECK(color->wrapper == "rexDecodeVertexInput(rexVertexInputType(13), {input})");
}

REX_TEST_CASE("A base that is not reference or xd3d is an error", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("base = \"xbox\"\n");
  REQUIRE_FALSE(layout);
  CHECK(Mentions(layout.error().message, "base 'xbox' is not reference or xd3d"));
}

REX_TEST_CASE("A shared constant of a file with the base xd3d is added to the table of the base",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n"
      "[[shared_constant]]\nname = \"g_Scale\"\ntype = \"float\"\noffset = 2520\n");
  REQUIRE(layout);
  const auto base = rex::xenos::MakeXD3DLayout();
  REQUIRE(layout->shared_constants.size() == base.shared_constants.size() + 1);
  for (const rex::xenos::SharedConstant& constant : base.shared_constants) {
    INFO(constant.name);
    const rex::xenos::SharedConstant* kept = layout->FindSharedConstant(constant.name);
    REQUIRE(kept != nullptr);
    CHECK(*kept == constant);
  }
  CHECK(layout->shared_constants.back().name == "g_Scale");
}

REX_TEST_CASE("A shared constant of a file with the base xd3d cannot take a name or a place of it",
              "[rexglue][shadergen]") {
  auto named = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n"
      "[[shared_constant]]\nname = \"g_PointSize\"\ntype = \"uint\"\noffset = 2520\n");
  REQUIRE_FALSE(named);
  CHECK(Mentions(named.error().message,
                 "[[shared_constant]] number 1: the renderer of the SDK fills the shared constant "
                 "'g_PointSize'"));

  auto placed = rexglue::cli::ParseShaderBindingLayout(
      "base = \"xd3d\"\n"
      "[[shared_constant]]\nname = \"g_Scale\"\ntype = \"float\"\noffset = 512\n");
  REQUIRE_FALSE(placed);
  CHECK(Mentions(placed.error().message, "'g_Scale' at offset 512 overlaps 'g_BooleansArray'"));
}

REX_TEST_CASE("A vertex input of a file with the base xd3d replaces the one at its location",
              "[rexglue][shadergen]") {
  const auto parse = [](std::string_view inputs) {
    return rexglue::cli::ParseShaderBindingLayout(std::format("base = \"xd3d\"\n{}", inputs));
  };
  const auto base = rex::xenos::MakeXD3DLayout();

  auto layout = parse(
      "[[vertex_input]]\nusage = \"Position\"\nindex = 1\nlocation = 12\n"
      "[[vertex_input]]\nusage = \"Color\"\nindex = 2\nlocation = 11\n");
  REQUIRE(layout);
  CHECK_FALSE(layout->declares_vertex_inputs);
  REQUIRE(layout->vertex_inputs.size() == base.vertex_inputs.size());
  CHECK(layout->vertex_inputs[12].usage == ShaderUsage::kPosition);
  CHECK(layout->vertex_inputs[12].usage_index == 1);
  CHECK(layout->vertex_inputs[12].wrapper ==
        "rexDecodeVertexInput(rexVertexInputType(12), {input})");
  CHECK(layout->vertex_inputs[11].wrapper ==
        "rexDecodeVertexInput(rexVertexInputType(11), {input})");
  CHECK(layout->vertex_inputs[10].usage_index == base.vertex_inputs[10].usage_index);

  const std::pair<const char*, const char*> refused[] = {
      {"[[vertex_input]]\nusage = \"Position\"\nindex = 1\n", "'location' is required"},
      {"[[vertex_input]]\nusage = \"Position\"\nindex = 1\nlocation = 16\n",
       "the location 16 is not one of 0 to 15"},
      {"[[vertex_input]]\nusage = \"Position\"\nindex = 1\nlocation = 12\nformat = "
       "\"32_32_FLOAT\"\n",
       "'format' cannot be set with the base xd3d"},
      {"[[vertex_input]]\nusage = \"Position\"\nlocation = 12\n",
       "POSITION0 is at location 12 and also at location 0"},
      {"[[vertex_input]]\nusage = \"Position\"\nindex = 1\nlocation = 12\n"
       "[[vertex_input]]\nusage = \"Position\"\nindex = 2\nlocation = 12\n",
       "the location 12 repeats number 1"},
  };
  for (const auto& [inputs, message] : refused) {
    INFO(inputs);
    auto result = parse(inputs);
    REQUIRE_FALSE(result);
    CHECK(Mentions(result.error().message, message));
  }
}
