/**
 * @file        tests/unit/gpu/shader_translation_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <bit>
#include <memory>
#include <string_view>
#include <utility>

#include <rex/string/text.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/translator.h"

namespace {

std::atomic<int> g_destroyed{0};

class CountedShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

  class CountedTranslation final : public Translation {
   public:
    CountedTranslation(Shader& shader, rex::u64 modification) : Translation(shader, modification) {}
    ~CountedTranslation() override { ++g_destroyed; }
  };

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(rex::u64 modification) override {
    return std::make_unique<CountedTranslation>(*this, modification);
  }
};

constexpr std::array<rex::u32, 2> kUcode{0, 0};

/** exec_end of one fetch at address 1 with the given fetch opcode, as big-endian guest ucode. */
std::array<rex::u32, 6> FetchProgram(rex::u32 fetch_opcode) {
  constexpr rex::u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);
  std::array<rex::u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12) | (0b01 << 16);
  ucode[1] = kExecEnd << 12;
  ucode[3] = fetch_opcode;
  for (rex::u32& dword : ucode) {
    dword = std::byteswap(dword);
  }
  return ucode;
}

class FetchCountingTranslator final : public rex::gpu::ShaderTranslator {
 public:
  int texture_fetches = 0;

 protected:
  void ProcessTextureFetchInstruction(const rex::gpu::ParsedTextureFetchInstruction&) override {
    ++texture_fetches;
  }
};

}  // namespace

REX_TEST_CASE("A destroyed translation is freed and its slot empties", "[gpu][shader]") {
  g_destroyed = 0;
  CountedShader shader(rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size());
  bool is_new = false;
  auto* first = shader.GetOrCreateTranslation(7, &is_new);
  CHECK(is_new);
  CHECK(shader.GetOrCreateTranslation(7, &is_new) == first);
  CHECK_FALSE(is_new);
  CHECK(g_destroyed == 0);
  shader.DestroyTranslation(7);
  CHECK(g_destroyed == 1);
  CHECK(shader.GetTranslation(7) == nullptr);
}

REX_TEST_CASE("A shader frees the translations it still holds", "[gpu][shader]") {
  g_destroyed = 0;
  {
    CountedShader shader(rex::xenos::ShaderType::kPixel, 2, kUcode.data(), kUcode.size());
    shader.GetOrCreateTranslation(1);
    shader.GetOrCreateTranslation(2);
    shader.GetOrCreateTranslation(3);
    CHECK(g_destroyed == 0);
  }
  CHECK(g_destroyed == 3);
}

REX_TEST_CASE("An undefined fetch opcode makes the ucode invalid", "[gpu][shader]") {
  // 0 is a vertex fetch; 1, 16 to 19 and 24 to 26 are the defined texture fetch opcodes.
  for (rex::u32 fetch_opcode : {2u, 15u, 20u, 31u}) {
    CAPTURE(fetch_opcode);
    const auto ucode = FetchProgram(fetch_opcode);
    CountedShader shader(rex::xenos::ShaderType::kPixel, 3, ucode.data(), ucode.size());
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm, {});
    CHECK(shader.GetTextureBindings().empty());
    CHECK(disasm.ToStringView().find("invalid") != std::string_view::npos);

    FetchCountingTranslator translator;
    auto* translation = shader.GetOrCreateTranslation(0);
    CHECK_FALSE(translator.TranslateAnalyzedShader(*translation));
    CHECK_FALSE(translation->IsValid());
    CHECK(translator.texture_fetches == 0);
  }
}
