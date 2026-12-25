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

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/utility.h>
#include <rex/xenos/ucode.h>

#include "xenos/shader/shader.h"
#include "xenos/shader/translator.h"
#include "temp_folder.h"
#include "ucode_corpus.h"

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

  const std::vector<VertexBinding>& GetVertexBindings() const { return vertex_bindings_; }

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(rex::u64 modification) override {
    return std::make_unique<CountedTranslation>(*this, modification);
  }
};

class BindingShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

  const std::vector<VertexBinding>& GetBindings() const { return vertex_bindings_; }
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

/**
 * A vertex shader of 8 control flow instructions: alloc position, cond_exec b0 of a serialized ALU
 * instruction, cond_exec_pred, cond_call b1 to L6, cond_jmp b2 to L5, exec_end, exec and return.
 * Every exec runs the ALU add at address 4. Native endian.
 */
std::vector<rex::u32> ControlFlowProgram() {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::u32;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  constexpr u32 kAddress = 4;
  constexpr u32 kCondition = u32{1} << 10;
  const auto opcode = [](Opcode op) { return std::to_underlying(op) << 12; };
  std::vector<u32> ucode(size_t{kAddress + 1} * 3);
  detail::WriteControlFlow(ucode, 0, 0, (u32{1} << 9) | opcode(Opcode::kAlloc));
  detail::WriteControlFlow(ucode, 1, kAddress | (1 << 12) | (0b10 << 16),
                           kCondition | opcode(Opcode::kCondExec));
  detail::WriteControlFlow(ucode, 2, kAddress | (1 << 12),
                           kCondition | opcode(Opcode::kCondExecPred));
  detail::WriteControlFlow(ucode, 3, 6, (1 << 2) | kCondition | opcode(Opcode::kCondCall));
  detail::WriteControlFlow(ucode, 4, 5, (2 << 2) | kCondition | opcode(Opcode::kCondJmp));
  detail::WriteExec(ucode, 5, true, kAddress, 1, 0);
  detail::WriteExec(ucode, 6, false, kAddress, 1, 0);
  detail::WriteControlFlow(ucode, 7, 0, opcode(Opcode::kReturn));
  const auto add = detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 1, false, 0b1111,
                               {0, true}, {2, false}, {0, true});
  std::copy(add.words.begin(), add.words.end(),
            ucode.begin() + static_cast<std::ptrdiff_t>(kAddress) * 3);
  return ucode;
}

/** Checks that two analyzed shaders gathered the same information. */
void CheckSameAnalysis(const CountedShader& a, const CountedShader& b) {
  REQUIRE(a.IsUcodeAnalyzed());
  REQUIRE(b.IsUcodeAnalyzed());
  const auto& a_textures = a.GetTextureBindings();
  const auto& b_textures = b.GetTextureBindings();
  REQUIRE(a_textures.size() == b_textures.size());
  for (size_t i = 0; i < a_textures.size(); ++i) {
    CHECK(a_textures[i].fetch_constant == b_textures[i].fetch_constant);
    CHECK(a_textures[i].binding_index == b_textures[i].binding_index);
  }
  const auto& a_vertices = a.GetVertexBindings();
  const auto& b_vertices = b.GetVertexBindings();
  REQUIRE(a_vertices.size() == b_vertices.size());
  for (size_t i = 0; i < a_vertices.size(); ++i) {
    CHECK(a_vertices[i].fetch_constant == b_vertices[i].fetch_constant);
    CHECK(a_vertices[i].stride_words == b_vertices[i].stride_words);
    CHECK(a_vertices[i].attributes.size() == b_vertices[i].attributes.size());
  }
  const auto& a_map = a.GetConstantRegisterMap();
  const auto& b_map = b.GetConstantRegisterMap();
  CHECK(std::ranges::equal(a_map.float_bitmap, b_map.float_bitmap));
  CHECK(a_map.loop_bitmap == b_map.loop_bitmap);
  CHECK(std::ranges::equal(a_map.bool_bitmap, b_map.bool_bitmap));
  CHECK(std::ranges::equal(a_map.vertex_fetch_bitmap, b_map.vertex_fetch_bitmap));
  CHECK(a_map.float_count == b_map.float_count);
  CHECK(a_map.float_dynamic_addressing == b_map.float_dynamic_addressing);
  CHECK(a.GetLabelAddresses() == b.GetLabelAddresses());
  CHECK(a.GetCFPairIndexBound() == b.GetCFPairIndexBound());
  CHECK(a.GetRegisterStaticAddressBound() == b.GetRegisterStaticAddressBound());
  CHECK(a.HasRegisterDynamicAddressing() == b.HasRegisterDynamicAddressing());
  CHECK(a.DoesKillPixels() == b.DoesKillPixels());
  CHECK(a.IsDepthWritten() == b.IsDepthWritten());
  CHECK(a.GetWritesInterpolators() == b.GetWritesInterpolators());
  CHECK(a.GetWritesPointSizeEdgeFlagKillVertex() == b.GetWritesPointSizeEdgeFlagKillVertex());
  CHECK(a.GetWritesColorTargets() == b.GetWritesColorTargets());
  CHECK(a.HasTextureFetchInstructionResults() == b.HasTextureFetchInstructionResults());
  CHECK(a.GetMemExportStreamConstants() == b.GetMemExportStreamConstants());
  CHECK(a.HasUnknownMemExportStream() == b.HasUnknownMemExportStream());
  CHECK(a.GetMemExportMultiplierConstants() == b.GetMemExportMultiplierConstants());
  CHECK(a.HasUnknownMemExportMultiplier() == b.HasUnknownMemExportMultiplier());
  CHECK(a.GetMemExportEMWritten() == b.GetMemExportEMWritten());
  CHECK(a.GetMemExportEMPotentiallyWrittenBeforeEnd() ==
        b.GetMemExportEMPotentiallyWrittenBeforeEnd());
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

REX_TEST_CASE("Analysis gathers the texture fetch constants of each instruction dimension",
              "[gpu]") {
  const std::vector<rex::u32> ucode = rex::test::BuildForcedFilteringPixelUcode();
  CountedShader shader(rex::xenos::ShaderType::kPixel, 3, ucode.data(), ucode.size(),
                       std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, {}, false);
  CHECK(shader.GetTextureMasksByDimension() ==
        std::array<rex::u32, 4>{0, 0b1100'0111, 0b0011'1000, 0});
}

REX_TEST_CASE("An undefined fetch opcode makes the ucode invalid", "[gpu]") {
  // 0 is a vertex fetch; 1, 16 to 19 and 24 to 26 are the defined texture fetch opcodes.
  for (rex::u32 fetch_opcode : {2u, 15u, 20u, 31u}) {
    CAPTURE(fetch_opcode);
    const auto ucode = FetchProgram(fetch_opcode);
    CountedShader shader(rex::xenos::ShaderType::kPixel, 3, ucode.data(), ucode.size());
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm, {}, true);
    CHECK(shader.GetTextureBindings().empty());
    CHECK(disasm.ToStringView().find("invalid") != std::string_view::npos);

    FetchCountingTranslator translator;
    auto* translation = shader.GetOrCreateTranslation(0);
    CHECK_FALSE(translator.TranslateAnalyzedShader(*translation));
    CHECK_FALSE(translation->IsValid());
    CHECK(translator.texture_fetches == 0);
  }
}

REX_TEST_CASE("Analysis gives the same results with and without the ucode disassembly",
              "[gpu][shader]") {
  struct Program {
    rex::xenos::ShaderType type;
    std::vector<rex::u32> ucode;
    std::endian endian;
  };
  std::vector<Program> programs;
  for (auto& corpus_shader : rex::test::MakeCorpus(64, 7)) {
    programs.push_back({corpus_shader.type, std::move(corpus_shader.ucode), std::endian::native});
  }
  programs.push_back(
      {rex::xenos::ShaderType::kPixel, rex::test::BuildLoopPixelUcode(), std::endian::native});
  const auto fetch = FetchProgram(2);
  programs.push_back(
      {rex::xenos::ShaderType::kPixel, {fetch.begin(), fetch.end()}, std::endian::big});
  programs.push_back(
      {rex::xenos::ShaderType::kVertex,
       rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kAddressRelative),
       std::endian::native});
  programs.push_back({rex::xenos::ShaderType::kVertex, ControlFlowProgram(), std::endian::native});

  rex::string::StringBuffer disasm;
  for (size_t i = 0; i < programs.size(); ++i) {
    CAPTURE(i);
    const Program& program = programs[i];
    CountedShader with(program.type, i, program.ucode.data(), program.ucode.size(), program.endian);
    CountedShader without(program.type, i, program.ucode.data(), program.ucode.size(),
                          program.endian);
    with.AnalyzeUcode(disasm, {}, true);
    without.AnalyzeUcode(disasm, {}, false);
    CheckSameAnalysis(with, without);
    CHECK_FALSE(with.GetUcodeDisassembly().empty());
    CHECK(without.GetUcodeDisassembly().empty());
    if (i + 1 == programs.size()) {
      const std::string& text = with.GetUcodeDisassembly();
      for (std::string_view word : {"alloc", "serialize", "call", "ret", "jmp"}) {
        CAPTURE(word);
        REQUIRE(text.find(word) != std::string::npos);
      }
    }
  }
}

REX_TEST_CASE("AnalyzeUcode disassembles only for a dump path or the GPU dev log",
              "[gpu][shader]") {
  const auto corpus = rex::test::MakeCorpus(2, 11);
  CountedShader shader(corpus[0].type, 0, corpus[0].ucode.data(), corpus[0].ucode.size(),
                       std::endian::native);
  rex::string::StringBuffer disasm;

  // The gpu category may already be added by another test.
  const rex::log::LogCategory* const gpu_log[] = {&rex::log::gpu};
  rex::ScopeGuard remove_category;
  if (REX_LOGGER().AddCategories(gpu_log)) {
    remove_category = rex::ScopeGuard([&gpu_log] { REX_LOGGER().RemoveCategories(gpu_log); });
  }
  auto gpu_level = REX_SETTINGS().Find("log.categories.gpu");
  REQUIRE(gpu_level);
  rex::ScopeGuard restore_level([old_level = (*gpu_level)->GetText()] {
    if (!REX_SETTINGS().SetText("log.categories.gpu", old_level)) {
      std::fprintf(stderr, "gpu log level reset failed\n");
    }
  });

  SECTION("the GPU log below dev") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "info"));
    REQUIRE_FALSE(rex::log::gpu.IsEnabled(rex::log::Level::kDev));
    shader.AnalyzeUcode(disasm, {});
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK(shader.GetUcodeDisassembly().empty());
  }

  SECTION("the GPU dev log") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "dev"));
    REQUIRE(rex::log::gpu.IsEnabled(rex::log::Level::kDev));
    shader.AnalyzeUcode(disasm, {});
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK_FALSE(shader.GetUcodeDisassembly().empty());
  }

  SECTION("a dump path") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "info"));
    const rex::test::TempFolder dump_folder("rex_shader_dump_");
    shader.AnalyzeUcode(disasm, rex::string::PathToUTF8(dump_folder.path), false);
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK_FALSE(shader.GetUcodeDisassembly().empty());
  }
}

REX_TEST_CASE("An eA write without a c# addend marks the memexport stream unknown", "[gpu]") {
  using rex::test::SecondMemExportStream;
  struct Case {
    SecondMemExportStream second;
    std::set<rex::u32> constants;
    bool unknown;
  };
  const Case cases[] = {
      {SecondMemExportStream::kConstant, {5, 6}, false},
      {SecondMemExportStream::kAddressRelative, {5}, true},
      {SecondMemExportStream::kTemp, {5}, true},
  };
  for (const Case& c : cases) {
    CAPTURE(std::to_underlying(c.second));
    const auto ucode = rex::test::BuildMemExportVertexUcode(c.second);
    CountedShader shader(rex::xenos::ShaderType::kVertex, 4, ucode.data(), ucode.size(),
                         std::endian::native);
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm, {});
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK(shader.GetMemExportEMWritten() == 0b1);
    CHECK(shader.GetMemExportStreamConstants() == c.constants);
    CHECK(shader.HasUnknownMemExportStream() == c.unknown);
  }
}

REX_TEST_CASE("A vertex fetch not bound to a declaration analyzes to a binding with stride 0",
              "[gpu][shader]") {
  // An exece of the one fetch after it, and a full vertex fetch to r0.xyzw with format, stride and
  // offset all 0.
  constexpr std::array<rex::u32, 6> kUnbound{0x00011001, 0x00002000, 0, 0x00080000, 0x00000688, 0};
  BindingShader shader(rex::xenos::ShaderType::kVertex, 3, kUnbound.data(), kUnbound.size(),
                       std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, std::string());
  REQUIRE(shader.IsUcodeAnalyzed());
  REQUIRE(shader.GetBindings().size() == 1);
  CHECK(shader.GetBindings()[0].stride_words == 0);
  REQUIRE(shader.GetBindings()[0].attributes.size() == 1);
  CHECK_FALSE(shader.GetBindings()[0].attributes[0].fetch_instr.attributes.has_data_format);
}
