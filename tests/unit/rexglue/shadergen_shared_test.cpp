/**
 * @file        tests/unit/rexglue/shadergen_shared_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <format>
#include <string>

#include "shadergen/shadergen_shared.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::u32;
using rex::xenos::SharedConstantType;

bool Mentions(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("The HLSL include of the reference layout loads each value on both targets",
              "[rexglue][shadergen]") {
  auto text = rexglue::cli::RenderSharedConstantsShader(rex::xenos::MakeReferenceLayout());
  REQUIRE(text);
  CHECK(Mentions(*text,
                 "#define g_BooleansArray(i) vk::RawBufferLoad<uint4>"
                 "(g_PushConstants.SharedConstants + 256 + (i) * 16)\n"));
  CHECK(Mentions(*text,
                 "#define g_HalfPixelOffset vk::RawBufferLoad<float2>"
                 "(g_PushConstants.SharedConstants + 288)\n"));
  CHECK(Mentions(*text,
                 "#define g_AlphaTestFunction vk::RawBufferLoad<uint>"
                 "(g_PushConstants.SharedConstants + 300)\n"));
  CHECK(Mentions(*text,
                 "#define REX_SHARED_CONSTANT_MEMBERS \\\n"
                 "    uint4 g_BooleansArray[2] : packoffset(c16); \\\n"
                 "    float2 g_HalfPixelOffset : packoffset(c18.x); \\\n"
                 "    float g_AlphaTestReference : packoffset(c18.z); \\\n"
                 "    uint g_AlphaTestFunction : packoffset(c18.w); \\\n"
                 "    int g_VertexIndexOffset : packoffset(c19.y); \\\n"
                 "    uint g_VertexIndexMin : packoffset(c19.z); \\\n"
                 "    uint g_VertexIndexMax : packoffset(c19.w); \\\n"
                 "    uint4 g_TextureFetchConstants[24] : packoffset(c20); \\\n"
                 "    uint g_PointSize : packoffset(c44.x); \\\n"
                 "    uint g_PointSizeMin : packoffset(c44.y); \\\n"
                 "    uint g_PointSizeMax : packoffset(c44.z); \\\n"
                 "    uint4 g_ExactTextureIndexes[12] : packoffset(c45); \\\n"
                 "    uint4 g_VertexElements[16] : packoffset(c57);\n"));
  CHECK_FALSE(Mentions(*text, "g_StackedTextureMask"));
  CHECK(Mentions(*text,
                 "#define g_TextureFetchConstants(i) vk::RawBufferLoad<uint4>"
                 "(g_PushConstants.SharedConstants + 320 + (i) * 16)\n"));
  CHECK(Mentions(*text,
                 "#define REX_TEXTURE_FETCH_WORD(slot, word) "
                 "(g_TextureFetchConstants(((slot) * 6u + (word)) / 4u)"
                 "[((slot) * 6u + (word)) % 4u])\n\n#else\n"));
  CHECK(Mentions(*text,
                 "#define REX_TEXTURE_FETCH_WORD(slot, word) "
                 "(g_TextureFetchConstants[((slot) * 6u + (word)) / 4u]"
                 "[((slot) * 6u + (word)) % 4u])\n\n#endif\n"));
  CHECK(Mentions(*text,
                 "#define g_VertexIndexOffset vk::RawBufferLoad<int>"
                 "(g_PushConstants.SharedConstants + 308)\n"));
}

REX_TEST_CASE("The HLSL include follows the push member and a table with no entries",
              "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.shared_push_member = "Shared";
  layout.shared_constants = {{"g_Third", SharedConstantType::kFloat3, 260, 0}};
  auto text = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(text);
  CHECK(Mentions(*text, "(g_PushConstants.Shared + 260)"));
  CHECK(Mentions(*text, "    float3 g_Third : packoffset(c16.y);"));

  layout.shared_constants.clear();
  auto empty = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(empty);
  CHECK(Mentions(*empty, "#define REX_SHARED_CONSTANT_MEMBERS\n"));
}

REX_TEST_CASE("The HLSL include selects the vertex formats of the layout", "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  auto every = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(every);
  CHECK_FALSE(Mentions(*every, "REX_VERTEX_FORMAT"));

  layout.vertex_formats = {rex::xenos::VertexFormat::k_8_8_8_8,
                           rex::xenos::VertexFormat::k_32_32_32_FLOAT};
  auto text = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(text);
  CHECK(Mentions(*text,
                 "#define REX_VERTEX_FORMATS\n#define REX_VERTEX_FORMAT_6\n"
                 "#define REX_VERTEX_FORMAT_57\n"));
}

REX_TEST_CASE("The C++ header of the reference layout places each value at its offset",
              "[rexglue][shadergen]") {
  auto text = rexglue::cli::RenderSharedConstantsHeader(rex::xenos::MakeReferenceLayout());
  REQUIRE(text);
  CHECK(Mentions(*text,
                 "struct SharedConstants {\n"
                 "  u8 padding_0[256];\n"
                 "  u32 g_BooleansArray[2][4];\n"
                 "  f32 g_HalfPixelOffset[2];\n"
                 "  f32 g_AlphaTestReference;\n"
                 "  u32 g_AlphaTestFunction;\n"
                 "  u8 padding_1[4];\n"
                 "  i32 g_VertexIndexOffset;\n"
                 "  u32 g_VertexIndexMin;\n"
                 "  u32 g_VertexIndexMax;\n"
                 "  u32 g_TextureFetchConstants[24][4];\n"
                 "  u32 g_PointSize;\n"
                 "  u32 g_PointSizeMin;\n"
                 "  u32 g_PointSizeMax;\n"
                 "  u8 padding_2[4];\n"
                 "  u32 g_ExactTextureIndexes[12][4];\n"
                 "  u32 g_VertexElements[16][4];\n"
                 "};\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_BooleansArray) == 256);\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_AlphaTestFunction) == 300);\n"));
  CHECK_FALSE(Mentions(*text, "g_StackedTextureMask"));
  CHECK(Mentions(*text,
                 "static_assert(offsetof(SharedConstants, g_TextureFetchConstants) == 320);\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_VertexIndexMax) == 316);\n"));
  CHECK(
      Mentions(*text, "static_assert(offsetof(SharedConstants, g_ExactTextureIndexes) == 720);\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_VertexElements) == 912);\n"));
  CHECK(Mentions(*text, "static_assert(sizeof(SharedConstants) == 1168);\n"));
  CHECK(Mentions(*text, "inline constexpr u32 kTextureFetchConstantSlots = 16;\n"));
  CHECK(Mentions(*text, "inline constexpr u32 kPosition0Location = 0;\n"));
  CHECK(Mentions(*text, "inline constexpr u32 kColor1Location = 12;\n"));
}

REX_TEST_CASE("The C++ header gives the host view of each texture format", "[rexglue][shadergen]") {
  using rex::xenos::TextureFormat;
  auto text = rexglue::cli::RenderSharedConstantsHeader(rex::xenos::MakeReferenceLayout());
  REQUIRE(text);
  std::string expected = "inline constexpr TextureView kTextureViews[64] = {\n";
  for (u32 format = 0; format < 64; ++format) {
    CAPTURE(format);
    const rex::gpu::fetch::TextureFormatRow& row = rex::gpu::fetch::kTextureFormatRows[format];
    const rex::xenos::TextureViewFormat view =
        rex::xenos::GetTextureViewFormat(static_cast<TextureFormat>(format));
    CHECK(view.unit_width == 1 << row.unit_shift_x);
    CHECK(view.unit_height == 1 << row.unit_shift_y);
    // Every field that the fetch reads lies inside the view element.
    for (const rex::gpu::fetch::TextureFormatChannel& channel : row.components) {
      CHECK(channel.word * 32 + channel.offset + channel.width <= view.view_bytes * 8);
    }
    expected +=
        std::format("    {{{}, {}, {}, {}, {}, {}}},\n", view.dxgi_format, view.vulkan_format,
                    view.unit_width, view.unit_height, view.stored_bytes, view.view_bytes);
  }
  expected += "};\n";
  CHECK(Mentions(*text, expected));

  struct Case {
    TextureFormat format;
    rex::xenos::TextureViewFormat view;
  };
  const Case cases[] = {
      {TextureFormat::k_8, {62, 13, 1, 1, 1, 1}},
      {TextureFormat::k_1, {42, 98, 32, 1, 4, 4}},
      {TextureFormat::k_5_6_5, {57, 74, 1, 1, 2, 2}},
      {TextureFormat::k_8_8_8_8, {42, 98, 1, 1, 4, 4}},
      {TextureFormat::k_Y1_Cr_Y0_Cb_REP, {42, 98, 2, 1, 4, 4}},
      {TextureFormat::k_32_AS_8, {42, 98, 4, 1, 4, 4}},
      {TextureFormat::k_DXT1, {17, 101, 4, 4, 8, 8}},
      {TextureFormat::k_DXT4_5, {3, 107, 4, 4, 16, 16}},
      {TextureFormat::k_32_32_32_FLOAT, {3, 107, 1, 1, 12, 16}},
      {TextureFormat::k_16_16_EDRAM, {42, 98, 1, 1, 0, 4}},
      {TextureFormat::k_16_16_16_16_EDRAM, {17, 101, 1, 1, 0, 8}},
      {TextureFormat::k_8_8_8_8_GAMMA_EDRAM, {42, 98, 1, 1, 0, 4}},
      {TextureFormat::k_2_10_10_10_FLOAT_EDRAM, {42, 98, 1, 1, 0, 4}},
  };
  for (const Case& test : cases) {
    const rex::xenos::TextureViewFormat view = rex::xenos::GetTextureViewFormat(test.format);
    CAPTURE(static_cast<u32>(test.format));
    CHECK(view.dxgi_format == test.view.dxgi_format);
    CHECK(view.vulkan_format == test.view.vulkan_format);
    CHECK(view.unit_width == test.view.unit_width);
    CHECK(view.unit_height == test.view.unit_height);
    CHECK(view.stored_bytes == test.view.stored_bytes);
    CHECK(view.view_bytes == test.view.view_bytes);
  }
}

REX_TEST_CASE("The C++ header gives the host format of each vertex input", "[rexglue][shadergen]") {
  using rex::xenos::VertexFormat;
  struct Case {
    VertexFormat format;
    bool is_signed;
    bool is_integer;
    rex::u32 dxgi;
    rex::u32 vk;
    /** The MTLVertexFormat value. */
    rex::u32 metal;
  };
  const Case cases[] = {
      {VertexFormat::k_8_8_8_8, false, false, 30, 41, 3},
      {VertexFormat::k_8_8_8_8, true, true, 32, 42, 6},
      {VertexFormat::k_2_10_10_10, false, false, 25, 68, 36},
      {VertexFormat::k_2_10_10_10, true, false, 42, 98, 36},
      {VertexFormat::k_10_11_11, true, false, 42, 98, 36},
      {VertexFormat::k_11_11_10, false, false, 42, 98, 36},
      {VertexFormat::k_16_16, false, true, 36, 81, 13},
      {VertexFormat::k_16_16, true, false, 38, 82, 16},
      {VertexFormat::k_16_16_16_16, false, false, 12, 95, 15},
      {VertexFormat::k_16_16_16_16, true, true, 14, 96, 18},
      {VertexFormat::k_16_16_FLOAT, false, false, 36, 81, 13},
      {VertexFormat::k_16_16_16_16_FLOAT, false, false, 12, 95, 15},
      {VertexFormat::k_32, false, false, 42, 98, 36},
      {VertexFormat::k_32, true, true, 43, 99, 32},
      {VertexFormat::k_32_32, false, true, 17, 101, 37},
      {VertexFormat::k_32_32, true, false, 18, 102, 33},
      {VertexFormat::k_32_32_32_32, false, true, 3, 107, 39},
      {VertexFormat::k_32_32_32_32, true, true, 4, 108, 35},
      {VertexFormat::k_32_FLOAT, false, false, 41, 100, 28},
      {VertexFormat::k_32_32_FLOAT, false, false, 16, 103, 29},
      {VertexFormat::k_32_32_32_FLOAT, false, false, 6, 106, 30},
      {VertexFormat::k_32_32_32_32_FLOAT, false, false, 2, 109, 31},
  };
  for (const Case& test : cases) {
    rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
    rex::xenos::VertexInputBinding& input = layout.vertex_inputs.front();
    input.format = test.format;
    input.is_signed = test.is_signed;
    input.is_integer = test.is_integer;
    input.swizzle = "xxxx";
    INFO(rex::xenos::GetVertexFormatName(test.format));
    INFO(rex::xenos::GetVertexInputType(input));
    REQUIRE(rex::xenos::CheckVertexInput(input).has_value());
    CHECK(rex::xenos::GetVertexInputDXGIFormat(input) == test.dxgi);
    CHECK(rex::xenos::GetVertexInputVulkanFormat(input) == test.vk);
    CHECK(rex::xenos::GetVertexInputMetalFormat(input) == test.metal);
    auto text = rexglue::cli::RenderSharedConstantsHeader(layout);
    REQUIRE(text);
    CHECK(Mentions(*text, std::format("inline constexpr u32 kPosition0Location = 0;\n"
                                      "inline constexpr u32 kPosition0DXGIFormat = {};\n"
                                      "inline constexpr u32 kPosition0VulkanFormat = {};\n"
                                      "inline constexpr u32 kPosition0MetalFormat = {};\n",
                                      test.dxgi, test.vk, test.metal)));
  }

  auto reference = rexglue::cli::RenderSharedConstantsHeader(rex::xenos::MakeReferenceLayout());
  REQUIRE(reference);
  CHECK(Mentions(*reference, "inline constexpr u32 kColor1DXGIFormat = 2;\n"));
  CHECK(Mentions(*reference, "inline constexpr u32 kColor1VulkanFormat = 109;\n"));
  CHECK(Mentions(*reference, "inline constexpr u32 kColor1MetalFormat = 31;\n"));
}

REX_TEST_CASE("The C++ header pads gaps and the end of the block to a row",
              "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.shared_constants = {{"g_Late", SharedConstantType::kInt, 272, 0},
                             {"g_Early", SharedConstantType::kInt3, 256, 0}};
  auto text = rexglue::cli::RenderSharedConstantsHeader(layout);
  REQUIRE(text);
  CHECK(Mentions(*text,
                 "struct SharedConstants {\n"
                 "  u8 padding_0[256];\n"
                 "  i32 g_Early[3];\n"
                 "  u8 padding_1[4];\n"
                 "  i32 g_Late;\n"
                 "  u8 padding_2[12];\n"
                 "};\n"));
  CHECK(Mentions(*text, "static_assert(sizeof(SharedConstants) == 288);\n"));
}

REX_TEST_CASE("A table that is not valid renders nothing", "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.shared_constants.push_back({"g_HalfPixelOffset", SharedConstantType::kFloat, 320, 0});
  CHECK_FALSE(rexglue::cli::RenderSharedConstantsShader(layout));
  CHECK_FALSE(rexglue::cli::RenderSharedConstantsHeader(layout));
}

REX_TEST_CASE("A layout without rows for the fetch constants gets no word macro and no slot count",
              "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == "g_TextureFetchConstants";
  });
  REQUIRE(layout.FindSharedConstant("g_TextureFetchConstants") == nullptr);
  auto shader = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shader);
  CHECK_FALSE(Mentions(*shader, "REX_TEXTURE_FETCH_WORD"));
  auto header = rexglue::cli::RenderSharedConstantsHeader(layout);
  REQUIRE(header);
  CHECK_FALSE(Mentions(*header, "kTextureFetchConstantSlots"));
  CHECK_FALSE(Mentions(*header, "kTextureViews"));
  CHECK(rex::xenos::GetTextureFetchSlotCount(layout) == 0);

  layout.shared_constants.push_back(
      {"g_TextureFetchConstants", SharedConstantType::kUint4, 320, 0});
  shader = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shader);
  CHECK_FALSE(Mentions(*shader, "REX_TEXTURE_FETCH_WORD"));
  CHECK(rex::xenos::GetTextureFetchSlotCount(layout) == 0);
}

REX_TEST_CASE("The HLSL include gives the value row macro only for a layout with the rows",
              "[rexglue][shadergen]") {
  for (const bool is_xd3d : {false, true}) {
    INFO(is_xd3d);
    const rex::xenos::ShaderBindingLayout base =
        is_xd3d ? rex::xenos::MakeXD3DLayout() : rex::xenos::MakeReferenceLayout();
    rex::xenos::ShaderBindingLayout layout = base;
    layout.value_texture_rules.push_back({{}, {0, 3}, false});
    rex::xenos::AddTextureValueConstant(layout);
    const rex::xenos::SharedConstant* rows = layout.FindSharedConstant("g_TextureValues");
    REQUIRE(rows != nullptr);
    CHECK(rows->count == 12);
    auto shader = rexglue::cli::RenderSharedConstantsShader(layout);
    REQUIRE(shader);
    CHECK(Mentions(*shader,
                   "#define REX_TEXTURE_VALUE(slot, row) "
                   "g_TextureValues((slot) * 3u + (row))\n"));
    CHECK(Mentions(*shader,
                   "#define REX_TEXTURE_VALUE(slot, row) "
                   "g_TextureValues[(slot) * 3u + (row)]\n"));
    CHECK(Mentions(
        *shader, std::format("float4 g_TextureValues[12] : packoffset(c{});", rows->offset / 16)));
    auto header = rexglue::cli::RenderSharedConstantsHeader(layout);
    REQUIRE(header);
    CHECK(Mentions(*header, "  f32 g_TextureValues[12][4];\n"));

    // The rows without a rule give no macro.
    rex::xenos::ShaderBindingLayout only_rows = layout;
    only_rows.value_texture_rules.clear();
    auto only_rows_shader = rexglue::cli::RenderSharedConstantsShader(only_rows);
    REQUIRE(only_rows_shader);
    CHECK_FALSE(Mentions(*only_rows_shader, "REX_TEXTURE_VALUE"));
    CHECK(Mentions(*only_rows_shader, "float4 g_TextureValues[12]"));

    // A rule without the rows changes neither file.
    rex::xenos::ShaderBindingLayout without = base;
    without.value_texture_rules.push_back({});
    auto base_shader = rexglue::cli::RenderSharedConstantsShader(base);
    auto base_header = rexglue::cli::RenderSharedConstantsHeader(base);
    REQUIRE(base_shader);
    REQUIRE(base_header);
    CHECK_FALSE(Mentions(*base_shader, "REX_TEXTURE_VALUE"));
    CHECK_FALSE(Mentions(*base_shader, "g_TextureValues"));
    auto without_shader = rexglue::cli::RenderSharedConstantsShader(without);
    auto without_header = rexglue::cli::RenderSharedConstantsHeader(without);
    REQUIRE(without_shader);
    REQUIRE(without_header);
    CHECK(*without_shader == *base_shader);
    CHECK(*without_header == *base_header);
  }
}

REX_TEST_CASE("The slot count of the fetch constants is the rows that hold six dwords each",
              "[rexglue][shadergen]") {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  // More rows than the reference table holds would reach into the entries after the fetch
  // constants.
  std::erase_if(layout.shared_constants,
                [](const rex::xenos::SharedConstant& constant) { return constant.offset > 320; });
  rex::xenos::SharedConstant& rows = layout.shared_constants.back();
  REQUIRE(rows.name == "g_TextureFetchConstants");
  const rex::u32 counts[][2] = {{1, 0}, {2, 1}, {3, 2}, {6, 4}, {24, 16}, {25, 16}, {27, 18}};
  for (const auto& test : counts) {
    rows.count = test[0];
    INFO(test[0]);
    CHECK(rex::xenos::GetTextureFetchSlotCount(layout) == test[1]);
    auto header = rexglue::cli::RenderSharedConstantsHeader(layout);
    REQUIRE(header);
    CHECK(Mentions(*header, std::format("kTextureFetchConstantSlots = {};\n", test[1])) ==
          (test[1] != 0));
  }
}
