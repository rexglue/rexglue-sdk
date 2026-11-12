/**
 * @file        tests/unit/rexglue/shadergen_cache_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <string>
#include <vector>

#include <rex/xenos/shader_cache.h>

#include "rexglue/command/shadergen_build.h"
#include "rexglue/command/shadergen_cache.h"

namespace {

using rex::xenos::ShaderContainerType;
using rexglue::cli::CompiledShader;
using rexglue::cli::ShaderTarget;

CompiledShader MakeShader(rex::u64 hash, ShaderContainerType type, rex::u32 mask,
                          std::vector<rex::u8> dxil, std::vector<rex::u8> spirv) {
  CompiledShader shader;
  shader.hash = hash;
  shader.type = type;
  shader.spec_mask = mask;
  shader.dxil = std::move(dxil);
  shader.spirv = std::move(spirv);
  return shader;
}

std::vector<CompiledShader> MakeShaders() {
  return {
      MakeShader(0x30, ShaderContainerType::kPixel, 0x2, {1, 2, 3, 4, 5, 6}, {9, 8, 7, 6}),
      MakeShader(0x10, ShaderContainerType::kVertex, 0, {0xAA, 0xBB, 0xCC, 0xDD}, {1, 1, 1, 1}),
      MakeShader(0x20, ShaderContainerType::kPixel, 0x6, {0x11}, {2, 2, 2, 2, 3, 3, 3, 3}),
  };
}

std::vector<ShaderTarget> Both() {
  return {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
}

bool Mentions(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("The cache files are the same for the same shaders in any order",
              "[rexglue][shadergen][cache]") {
  std::vector<CompiledShader> forward = MakeShaders();
  std::vector<CompiledShader> backward = MakeShaders();
  std::reverse(backward.begin(), backward.end());
  const rexglue::cli::ShaderCacheFiles first = rexglue::cli::RenderShaderCache(forward, Both());
  const rexglue::cli::ShaderCacheFiles second = rexglue::cli::RenderShaderCache(backward, Both());
  CHECK(first.source == second.source);
  CHECK(first.dxil == second.dxil);
  CHECK(first.spirv == second.spirv);
  CHECK(first.source == rexglue::cli::RenderShaderCache(forward, Both()).source);
}

REX_TEST_CASE("The cache sorts the entries by hash and aligns the objects",
              "[rexglue][shadergen][cache]") {
  const rexglue::cli::ShaderCacheFiles files =
      rexglue::cli::RenderShaderCache(MakeShaders(), Both());
  const std::string& text = files.source;

  // The DXIL objects are 4, 1 and 6 bytes in hash order, each starting at a multiple of 4.
  CHECK(Mentions(text, "{0x0000000000000010, rex::xenos::ShaderType::kVertex, 0x0, 0, 4, 0, 4},"));
  CHECK(Mentions(text, "{0x0000000000000020, rex::xenos::ShaderType::kPixel, 0x6, 4, 1, 4, 8},"));
  CHECK(Mentions(text, "{0x0000000000000030, rex::xenos::ShaderType::kPixel, 0x2, 8, 6, 12, 4},"));
  CHECK(text.find("0000000000000010") < text.find("0000000000000020"));
  CHECK(text.find("0000000000000020") < text.find("0000000000000030"));

  CHECK(files.dxil ==
        std::vector<rex::u8>{0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0, 0, 0, 1, 2, 3, 4, 5, 6});
  CHECK(files.spirv == std::vector<rex::u8>{1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 9, 8, 7, 6});
}

REX_TEST_CASE("The cache source embeds the object file of each target",
              "[rexglue][shadergen][cache]") {
  const std::string text = rexglue::cli::RenderShaderCache(MakeShaders(), Both()).source;
  CHECK(Mentions(text,
                 "alignas(4) constexpr u8 kDXIL[14] = {\n#embed \"shader_cache_dxil.bin\"\n};"));
  CHECK(Mentions(text,
                 "alignas(4) constexpr u8 kSPIRV[16] = {\n#embed \"shader_cache_spirv.bin\"\n};"));
  CHECK(Mentions(text, "#pragma clang diagnostic ignored \"-Wc23-extensions\""));
  CHECK_FALSE(Mentions(text, "0xAA"));
}

REX_TEST_CASE("A target that was not built has no bytes and empty objects",
              "[rexglue][shadergen][cache]") {
  const rexglue::cli::ShaderCacheFiles files =
      rexglue::cli::RenderShaderCache(MakeShaders(), {ShaderTarget::kDXIL});
  CHECK(Mentions(files.source,
                 "{0x0000000000000010, rex::xenos::ShaderType::kVertex, 0x0, 0, 4, 0, 0},"));
  CHECK(Mentions(files.source, "constexpr u8 kSPIRV[1] = {0};"));
  CHECK_FALSE(Mentions(files.source, "shader_cache_spirv.bin"));
  CHECK(files.dxil.size() == 14);
  CHECK(files.spirv.empty());

  const std::string neither = rexglue::cli::RenderShaderCache({}, Both()).source;
  CHECK(Mentions(neither, "constexpr rex::xenos::ShaderCacheEntry kEntries[1] = {};"));
  CHECK(Mentions(neither, "std::span<const ShaderCacheEntry>(kEntries, 0)"));
}

REX_TEST_CASE("The cache view finds a shader by hash and returns its objects",
              "[rexglue][shadergen][cache]") {
  static constexpr rex::u8 kDXIL[] = {0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0, 0, 0};
  static constexpr rex::u8 kSPIRV[] = {1, 1, 1, 1, 2, 2, 2, 2};
  static constexpr rex::xenos::ShaderCacheEntry kEntries[] = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 4, 0, 4},
      {0x20, rex::xenos::ShaderType::kPixel, 6, 4, 1, 4, 4},
      {0x40, rex::xenos::ShaderType::kPixel, 0, 0, 0, 0, 0},
  };
  static constexpr rex::xenos::ShaderCache kCache(kEntries, kDXIL, kSPIRV);

  CHECK(kCache.GetEntries().size() == 3);
  const rex::xenos::ShaderCacheEntry* found = kCache.FindEntry(0x20);
  REQUIRE(found != nullptr);
  CHECK(found->spec_mask == 6);
  const auto dxil = kCache.GetDXIL(*found);
  REQUIRE(dxil.size() == 1);
  CHECK(dxil[0] == 0x11);
  const auto spirv = kCache.GetSPIRV(*found);
  REQUIRE(spirv.size() == 4);
  CHECK(spirv[0] == 2);

  CHECK(kCache.FindEntry(0x10) == &kEntries[0]);
  CHECK(kCache.FindEntry(0x40) == &kEntries[2]);
  CHECK(kCache.GetDXIL(*kCache.FindEntry(0x40)).empty());
  CHECK(kCache.FindEntry(0x05) == nullptr);
  CHECK(kCache.FindEntry(0x30) == nullptr);
  CHECK(kCache.FindEntry(0x50) == nullptr);
}
