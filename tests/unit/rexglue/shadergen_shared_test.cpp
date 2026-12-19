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

#include <string>

#include "shadergen/shadergen_shared.h"

namespace {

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
                 "    uint g_StackedTextureMask : packoffset(c19.x);\n"));
  CHECK(Mentions(*text,
                 "#define g_StackedTextureMask vk::RawBufferLoad<uint>"
                 "(g_PushConstants.SharedConstants + 304)\n"));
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
                 "  u32 g_StackedTextureMask;\n"
                 "  u8 padding_1[12];\n"
                 "};\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_BooleansArray) == 256);\n"));
  CHECK(Mentions(*text, "static_assert(offsetof(SharedConstants, g_AlphaTestFunction) == 300);\n"));
  CHECK(
      Mentions(*text, "static_assert(offsetof(SharedConstants, g_StackedTextureMask) == 304);\n"));
  CHECK(Mentions(*text, "static_assert(sizeof(SharedConstants) == 320);\n"));
  CHECK(Mentions(*text, "inline constexpr u32 kPosition0Location = 0;\n"));
  CHECK(Mentions(*text, "inline constexpr u32 kColor1Location = 12;\n"));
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
