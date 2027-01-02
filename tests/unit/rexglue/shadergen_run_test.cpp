/**
 * @file        tests/unit/rexglue/shadergen_run_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/filesystem/file_system_factory.h>
#include <rex/string/text.h>

#include "base/xex_builder.h"
#include "codegen/tool_runtime.h"
#include "file_text.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "object_app.h"
#include "shadergen/dxc_tool.h"
#include "shadergen/metal_tool.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/shadergen_layout.h"
#include "shadergen/shadergen_run.h"
#include "shadergen/shadergen_shared.h"
#include "temp_folder.h"
#include "xenos/shader/shader_container.h"

namespace {

namespace fs = std::filesystem;
using namespace shader_test;
using rexglue::cli::RunShadergen;
using rexglue::cli::ShaderRunMode;
using rexglue::cli::ShaderRunOptions;

constexpr const char* kShadowFunction = "shadowCompare({texture}, {uv}, {ref})";

bool Mentions(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

std::string FormatHash(rex::u64 hash) {
  return std::format("{:016x}", hash);
}

/** What one run printed and returned. */
struct RunResult {
  rex::Result<void> result;
  std::string text;
};

/** A folder of shader files and the layout for one run. */
struct RunFolder {
  rex::test::TempFolder folder;

  /** Writes a shader file and returns the hash of its container. */
  rex::u64 Add(const char* name, const Program& program, Fixture fixture) const {
    fixture.microcode = program.Words();
    const Built built = Build(fixture);
    auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
    REQUIRE(container.has_value());
    Write(name, built.bytes);
    return container->GetHash();
  }

  void Write(const char* name, const std::vector<rex::u8>& bytes) const {
    const fs::path path = folder.path / "in" / name;
    fs::create_directories(path.parent_path());
    rex::test::WriteText(
        path, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
  }

  [[nodiscard]] fs::path GetOutput() const { return folder.path / "out"; }

  /** Runs over the input folder, or over one file of it when a name is given. */
  RunResult Run(ShaderRunMode mode, const std::string& layout, const char* file = nullptr,
                const std::vector<std::string>& targets = {}) const {
    ShaderRunOptions options;
    options.targets = targets;
    options.path = (file ? folder.path / "in" / file : folder.path / "in").generic_string();
    options.output = GetOutput().generic_string();
    if (!layout.empty()) {
      const fs::path layout_path = folder.path / "layout.toml";
      rex::test::WriteText(layout_path, layout);
      options.layout = layout_path.generic_string();
    }
    RunResult run;
    run.result = RunShadergen(mode, options, [&run](std::string_view text) { run.text += text; });
    return run;
  }
};

Fixture MakeShadowFixture() {
  Fixture fixture;
  fixture.vertex = false;
  fixture.pixel_outputs = kPixelOutputColor0;
  fixture.constants = {{"ShadowMap", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 1, 1}};
  return fixture;
}

TexFetchFields TapFetch(rex::u32 destination) {
  TexFetchFields fetch;
  fetch.destination = destination;
  fetch.constant = 0;
  fetch.destination_swizzle = FetchSwizzle(kX, kFetchKeep, kFetchKeep, kFetchKeep);
  return fetch;
}

ALU TapCompare(rex::u32 destination, rex::u32 tap, rex::u32 ref) {
  ALU alu;
  alu.vector_opcode = ALUVectorOpcode::kSgt;
  alu.vector_dest = destination;
  alu.vector_mask = 0b0001;
  alu.src1_register = tap;
  alu.src2_register = ref;
  return alu;
}

/** Exports the register to color 0, so the trimmed shader keeps the instructions that wrote it. */
ALU ExportColor(rex::u32 source) {
  ALU alu;
  alu.vector_dest = 0;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = source;
  alu.src2_register = source;
  return alu;
}

/** A pixel shader with one fetch whose result a compare reads. */
Program MakeTapProgram() {
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  program.AddBody(ExportColor(2));
  return program;
}

/**
 * A pixel shader with more fetches that feed a compare than one rule stores. Every compare writes
 * r11, which the color export reads.
 */
Program MakeManyTapProgram() {
  Program program;
  for (rex::u32 i = 0; i < 3; ++i) {
    program.Add(Exec(i * 6, 6, Sequence({true, false, true, false, true, false})));
  }
  program.Add(Exec(18, 1, Sequence({false}), true));
  for (rex::u32 i = 0; i < 9; ++i) {
    program.AddBody(TapFetch(1));
    program.AddBody(TapCompare(11, 1, 10));
  }
  program.AddBody(ExportColor(11));
  return program;
}

/** A pixel shader that has no fetch, so a compare rule cannot rewrite it. */
Program MakeAddProgram() {
  ALU alu;
  alu.vector_opcode = ALUVectorOpcode::kAdd;
  alu.vector_dest = 0;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = 0;
  alu.src2_register = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({false}), true));
  program.AddBody(alu);
  return program;
}

/** A vertex shader with one fetch of a usage. */
Program MakeVertexProgram() {
  VtxFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  return program;
}

Fixture MakeVertexFixture(ShaderUsage usage) {
  Fixture fixture;
  fixture.elements = {{usage, 0, 1}};
  return fixture;
}

std::string MakeCompareRule(const std::vector<rex::u64>& hashes, const std::string& extra = "") {
  std::string list;
  for (const rex::u64 hash : hashes) {
    list += std::format("{}\"0x{}\"", list.empty() ? "" : ", ", FormatHash(hash));
  }
  return std::format("[[compare_fetch]]\nshaders = [{}]\nregister = 1\nfunction = \"{}\"\n{}\n",
                     list, kShadowFunction, extra);
}

constexpr const char* kPositionInput = "[[vertex_input]]\nusage = \"Position\"\nlocation = 0\n";

}  // namespace

REX_TEST_CASE("A compare rule that hits more fetches in one shader than it stores fails the run",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 hash = files.Add("a.bin", MakeTapProgram(), MakeShadowFixture());
  CHECK(files.Run(ShaderRunMode::kHLSL, MakeCompareRule({hash})).result);

  RunFolder many;
  const rex::u64 many_hash = many.Add("a.bin", MakeManyTapProgram(), MakeShadowFixture());
  const RunResult run = many.Run(ShaderRunMode::kHLSL, MakeCompareRule({many_hash}));
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.text, "error: [[compare_fetch]] number 1: the shader " +
                               FormatHash(many_hash) + " has 1 fetches beyond the limit of " +
                               std::to_string(rex::gpu::HLSLShaderTranslator::kMaxCompareTaps)));
}

REX_TEST_CASE("A rule that lists a shader it rewrote nothing in fails the run",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 tap_hash = files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  const std::vector<rex::u64> listed = {tap_hash, add_hash};

  const RunResult run = files.Run(ShaderRunMode::kHLSL, MakeCompareRule(listed));
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.text,
                 "error: [[compare_fetch]] number 1: the rule rewrote nothing in the "
                 "shader " +
                     FormatHash(add_hash)));
  CHECK_FALSE(Mentions(run.text, "rewrote nothing in the shader " + FormatHash(tap_hash)));

  const RunResult allowed =
      files.Run(ShaderRunMode::kHLSL, MakeCompareRule(listed, "allow_unused = true"));
  CHECK(allowed.result);
}

REX_TEST_CASE("A literal rule fails the run for a listed literal that the shader does not have",
              "[rexglue][shadergen]") {
  ALU alu;
  alu.vector_opcode = ALUVectorOpcode::kAdd;
  alu.vector_dest = 0;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = 7;
  alu.src1_temp = false;
  alu.src2_register = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({false}), true));
  program.AddBody(alu);
  Fixture fixture = MakeShadowFixture();
  fixture.floats = {{256 + 7, {0x3A800000, 0x3F004000, 0x3F000000, 0x40000000}}};
  RunFolder files;
  const rex::u64 hash = files.Add("literal.bin", program, fixture);
  const auto make_layout = [&](const char* literals, const char* key = "") {
    return std::format(
        "[shader_names]\nground = \"0x{}\"\n\n[[literal_rule]]\nshaders = [\"ground\"]\n"
        "literals = [{}]\nexpression = \"({{value}} * 2.0)\"\n{}\n",
        FormatHash(hash), literals, key);
  };

  const RunResult run = files.Run(ShaderRunMode::kHLSL, make_layout(R"("c7.xz", "c7.w")"));
  CHECK(run.result);
  CHECK(Mentions(run.text, "rule [[literal_rule]] number 1 (c7.xzw): 1 shaders, 3 rewrites"));

  const RunResult unread = files.Run(ShaderRunMode::kHLSL, make_layout(R"("c7.x", "c9.xy")"));
  REQUIRE_FALSE(unread.result);
  CHECK(unread.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(unread.text,
                 "error: [[literal_rule]] number 1: the rule rewrote no literal c9.xy in "
                 "the shader " +
                     FormatHash(hash) + " (ground)"));

  CHECK(files.Run(ShaderRunMode::kHLSL, make_layout(R"("c7.x", "c9.xy")", "allow_unused = true"))
            .result);
}

REX_TEST_CASE("A vertex input override fails the run for an absent shader or an unfetched input",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 hash =
      files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  const auto make_override = [](rex::u64 shader, const char* usage) {
    return std::format(
        "{}\n[[vertex_input_override]]\nshader = \"0x{}\"\n\n[[vertex_input_override.input]]\n"
        "usage = \"{}\"\nlocation = 4\n",
        kPositionInput, FormatHash(shader), usage);
  };
  CHECK(files.Run(ShaderRunMode::kHLSL, make_override(hash, "Position")).result);

  const RunResult absent = files.Run(ShaderRunMode::kHLSL, make_override(hash ^ 1, "Position"));
  REQUIRE_FALSE(absent.result);
  CHECK(absent.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(absent.text, "error: [[vertex_input_override]] number 1: the shader " +
                                  FormatHash(hash ^ 1) + " is in no file of the run"));

  const RunResult unfetched = files.Run(ShaderRunMode::kHLSL, make_override(hash, "Normal"));
  REQUIRE_FALSE(unfetched.result);
  CHECK(unfetched.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(unfetched.text, "error: [[vertex_input_override]] number 1: the shader " +
                                     FormatHash(hash) + " never fetches the input Normal0"));
}

REX_TEST_CASE("A vertex input that no shader fetches fails the run", "[rexglue][shadergen]") {
  RunFolder files;
  files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  const std::string table =
      std::string(kPositionInput) + "\n[[vertex_input]]\nusage = \"Normal\"\nlocation = 1\n";

  const RunResult run = files.Run(ShaderRunMode::kHLSL, table);
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.text,
                 "error: [[vertex_input]] number 2: no shader of the run fetches "
                 "Normal0"));
  CHECK_FALSE(Mentions(run.text, "[[vertex_input]] number 1"));

  // The reference table is not a rule of the project, so a run without a layout file or with a
  // file that does not declare the table passes.
  CHECK(files.Run(ShaderRunMode::kHLSL, "").result);
  CHECK(files.Run(ShaderRunMode::kHLSL, "trim_output = false\n").result);
}

REX_TEST_CASE("A shadergen run checks a declared vertex input table equal to the reference table",
              "[rexglue][shadergen]") {
  RunFolder files;
  files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  const rex::xenos::ShaderBindingLayout reference = rex::xenos::MakeReferenceLayout();
  std::string table;
  for (const rex::xenos::VertexInputBinding& input : reference.vertex_inputs) {
    std::string_view semantic;
    std::string_view stem;
    REQUIRE(rex::xenos::GetUsageNames(input.usage, semantic, stem));
    table += std::format("[[vertex_input]]\nusage = \"{}\"\nindex = {}\nlocation = {}\n\n", stem,
                         input.usage_index, input.location);
  }
  auto parsed = rexglue::cli::ParseShaderBindingLayout(table);
  REQUIRE(parsed);
  REQUIRE(parsed->vertex_inputs == reference.vertex_inputs);

  const RunResult run = files.Run(ShaderRunMode::kHLSL, table);
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.text,
                 "error: [[vertex_input]] number 2: no shader of the run fetches "
                 "Position1"));
  CHECK_FALSE(Mentions(run.text, "[[vertex_input]] number 1:"));
}

REX_TEST_CASE("A shadergen run over a file with one shader skips the checks of the whole run",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 tap_hash = files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  const std::string layout =
      MakeCompareRule({tap_hash}) + MakeCompareRule({tap_hash ^ 1}) + kPositionInput +
      "\n[[vertex_input]]\nusage = \"Normal\"\nlocation = 1\n" +
      std::format(
          "\n[[vertex_input_override]]\nshader = \"0x{}\"\n\n"
          "[[vertex_input_override.input]]\nusage = \"Position\"\nlocation = 4\n",
          FormatHash(tap_hash ^ 2));

  const RunResult folder = files.Run(ShaderRunMode::kHLSL, layout);
  REQUIRE_FALSE(folder.result);
  CHECK(Mentions(folder.text,
                 "error: [[compare_fetch]] number 2: the rule rewrote nothing in the run"));
  CHECK(Mentions(folder.text, "error: [[compare_fetch]] number 2: the shader " +
                                  FormatHash(tap_hash ^ 1) + " is in no file of the run"));
  CHECK(Mentions(folder.text, "error: [[vertex_input]] number 2: no shader of the run fetches"));
  CHECK(Mentions(folder.text, "error: [[vertex_input_override]] number 1: the shader " +
                                  FormatHash(tap_hash ^ 2) + " is in no file of the run"));

  for (const char* file : {"tap.bin", "add.bin", "v.bin"}) {
    INFO(file);
    const RunResult one = files.Run(ShaderRunMode::kHLSL, layout, file);
    CHECK(one.result);
    CHECK_FALSE(Mentions(one.text, "error:"));
  }

  std::vector<rex::u8> pack = rex::test::ReadBytes(files.folder.path / "in" / "tap.bin");
  const std::vector<rex::u8> add = rex::test::ReadBytes(files.folder.path / "in" / "add.bin");
  pack.resize((pack.size() + 3) / 4 * 4);
  pack.insert(pack.end(), add.begin(), add.end());
  RunFolder packed;
  packed.Write("pack.bin", pack);
  const RunResult several = packed.Run(ShaderRunMode::kHLSL, layout, "pack.bin");
  REQUIRE_FALSE(several.result);
  CHECK(Mentions(several.text, "error: [[compare_fetch]] number 2: the shader " +
                                   FormatHash(tap_hash ^ 1) + " is in no file of the run"));

  // The checks of one shader stay.
  const RunResult listed = files.Run(ShaderRunMode::kHLSL, MakeCompareRule({add_hash}), "add.bin");
  REQUIRE_FALSE(listed.result);
  CHECK(Mentions(listed.text,
                 "error: [[compare_fetch]] number 1: the rule rewrote nothing in the "
                 "shader " +
                     FormatHash(add_hash)));
  CHECK_FALSE(Mentions(listed.text, "in the run"));
}

REX_TEST_CASE("The summary of a run counts the fetches of each texture class",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 tap_hash = files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  // Two classes with a function, and one of a format without a function. A class applies to an
  // exact slot alone.
  const std::string layout =
      "texture_class_limit = 1\n"
      "[accuracy]\ntextures = \"exact\"\n"
      "[[texture_class]]\nwords = [0, 6, 0, 0xA80D10, 0, 0x200]\n"
      "[[texture_class]]\nwords = [0x800, 6, 0, 0xA80D10, 0, 0x200]\n"
      "[[texture_class]]\nwords = [0, 18, 0, 0xA80D10, 0, 0x200]\n";
  const RunResult run = files.Run(ShaderRunMode::kHLSL, layout);
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(run.text,
                 "  rule [[texture_class]] number 1 (words 00000000 00000006 00000000 00A80D10 "
                 "00000000 00000200): 1 shaders, 1 rewrites\n"));
  CHECK(Mentions(run.text,
                 "00000200): 0 shaders, 0 rewrites\n"
                 "    1 fetches are past the texture_class_limit of their slot\n"));
  CHECK(Mentions(run.text,
                 "00000200): 0 shaders, 0 rewrites\n"
                 "    1 fetches have no function for this class\n"));

  const std::string other_slot = layout + "slots = [7]\n";
  const RunResult unused = files.Run(ShaderRunMode::kHLSL, other_slot);
  REQUIRE_FALSE(unused.result);
  CHECK(Mentions(unused.text, "0 rewrites, unused\n"));
  CHECK(Mentions(unused.text,
                 "error: [[texture_class]] number 3: the rule rewrote nothing in the run"));
  CHECK(files.Run(ShaderRunMode::kHLSL, other_slot + "allow_unused = true\n").result);

  const RunResult listed =
      files.Run(ShaderRunMode::kHLSL,
                layout + std::format("shaders = [\"{}\", \"{}\", \"{}\"]\n", FormatHash(tap_hash),
                                     FormatHash(add_hash), FormatHash(tap_hash ^ 1)));
  REQUIRE_FALSE(listed.result);
  CHECK(Mentions(listed.text, "error: [[texture_class]] number 3: the shader " +
                                  FormatHash(add_hash) +
                                  " fetches no 2D texture from a slot of the class"));
  CHECK(Mentions(listed.text, "error: [[texture_class]] number 3: the shader " +
                                  FormatHash(tap_hash ^ 1) + " is in no file of the run"));
  CHECK_FALSE(Mentions(listed.text, "the shader " + FormatHash(tap_hash) + " fetches no"));
}

REX_TEST_CASE("The summary of a run counts the instructions of each exact texture rule",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  const std::string layout = "[[exact_texture]]\n";
  const RunResult run = files.Run(ShaderRunMode::kHLSL, layout);
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(run.text, "  rule [[exact_texture]] number 1: 1 shaders, "));

  const RunResult unused = files.Run(ShaderRunMode::kHLSL, layout + "slots = [31]\n");
  REQUIRE_FALSE(unused.result);
  CHECK(Mentions(unused.text,
                 "error: [[exact_texture]] number 1: the rule rewrote nothing in the run"));

  const RunResult listed = files.Run(
      ShaderRunMode::kHLSL, layout + std::format("shaders = [\"{}\"]\n", FormatHash(add_hash)));
  REQUIRE_FALSE(listed.result);
  CHECK(Mentions(listed.text, "error: [[exact_texture]] number 1: the shader " +
                                  FormatHash(add_hash) + " reads no texture from a slot"));
}

REX_TEST_CASE("The summary of a run counts the instructions of each fetch constant texture rule",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  const std::string layout = "[[fetch_constant_texture]]\n";
  const RunResult run = files.Run(ShaderRunMode::kHLSL, layout);
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(run.text, "  rule [[fetch_constant_texture]] number 1: 1 shaders, "));

  const RunResult unused = files.Run(ShaderRunMode::kHLSL, layout + "slots = [31]\n");
  REQUIRE_FALSE(unused.result);
  CHECK(
      Mentions(unused.text,
               "error: [[fetch_constant_texture]] number 1: the rule rewrote nothing in the run"));

  const RunResult listed = files.Run(
      ShaderRunMode::kHLSL, layout + std::format("shaders = [\"{}\"]\n", FormatHash(add_hash)));
  REQUIRE_FALSE(listed.result);
  CHECK(Mentions(listed.text, "error: [[fetch_constant_texture]] number 1: the shader " +
                                  FormatHash(add_hash) + " reads no texture from a slot"));
}

REX_TEST_CASE("The summary of a run counts the instructions of each value texture rule",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 add_hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("tap.bin", MakeTapProgram(), MakeShadowFixture());
  // The reference table with the rows of every slot after it.
  std::string constants;
  rex::u32 end = 0;
  for (const rex::xenos::SharedConstant& constant :
       rex::xenos::MakeReferenceLayout().shared_constants) {
    constants +=
        std::format("[[shared_constant]]\nname = \"{}\"\ntype = \"{}\"\noffset = {}\ncount = {}\n",
                    constant.name, rex::xenos::GetSharedConstantTypeName(constant.type),
                    constant.offset, constant.count);
    end = std::max(end, constant.offset + rex::xenos::GetSharedConstantSize(constant));
  }
  constants += std::format(
      "[[shared_constant]]\nname = \"g_TextureValues\"\ntype = \"float4\"\noffset = {}\n"
      "count = 48\n",
      (end + 15) / 16 * 16);
  const RunResult run = files.Run(ShaderRunMode::kHLSL, "[[value_texture]]\n" + constants);
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(run.text, "  rule [[value_texture]] number 1: 1 shaders, "));

  const RunResult unused =
      files.Run(ShaderRunMode::kHLSL, "[[value_texture]]\nslots = [31]\n" + constants);
  REQUIRE_FALSE(unused.result);
  CHECK(Mentions(unused.text,
                 "error: [[value_texture]] number 1: the rule rewrote nothing in the run"));

  const RunResult listed = files.Run(
      ShaderRunMode::kHLSL,
      std::format("[[value_texture]]\nshaders = [\"{}\"]\n", FormatHash(add_hash)) + constants);
  REQUIRE_FALSE(listed.result);
  CHECK(Mentions(listed.text, "error: [[value_texture]] number 1: the shader " +
                                  FormatHash(add_hash) +
                                  " scales no fetch from a slot of the rule"));
}

REX_TEST_CASE("A disasm run prints the microcode and writes it to a file", "[rexglue][shadergen]") {
  const RunFolder folder;
  const rex::u64 hash = folder.Add("tap.pso", MakeTapProgram(), MakeShadowFixture());

  ShaderRunOptions options;
  options.path = (folder.folder.path / "in" / "tap.pso").generic_string();
  std::string printed;
  REQUIRE(RunShadergen(ShaderRunMode::kDisasm, options, [&printed](std::string_view text) {
            printed += text;
          }).has_value());
  CHECK(Mentions(printed, "tfetch2D r1"));

  REQUIRE(folder.Run(ShaderRunMode::kDisasm, "").result.has_value());
  CHECK(Mentions(rex::test::ReadText(folder.GetOutput() / (FormatHash(hash) + ".txt")),
                 "tfetch2D r1"));
}

REX_TEST_CASE("A run that fails a check writes no cache files", "[rexglue][shadergen]") {
  const auto has_cache_files = [](const RunFolder& files) {
    const fs::path out = files.GetOutput();
    return fs::exists(out / rexglue::cli::kShaderCacheFileName) ||
           fs::exists(out / rexglue::cli::kShaderCacheDXILFileName) ||
           fs::exists(out / rexglue::cli::kShaderCacheSPIRVFileName) ||
           fs::exists(out / rexglue::cli::kShaderCacheMetalFileName) ||
           fs::exists(out / rexglue::cli::kSharedConstantsHeaderFileName);
  };

  RunFolder unknown;
  const rex::u64 hash = unknown.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  const RunResult failed_check = unknown.Run(ShaderRunMode::kBuild, MakeCompareRule({hash ^ 1}));
  REQUIRE_FALSE(failed_check.result);
  CHECK(failed_check.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(failed_check.text, "is in no file of the run"));
  CHECK(fs::is_directory(unknown.GetOutput()));
  CHECK_FALSE(has_cache_files(unknown));
}

REX_TEST_CASE("A build run refuses the metal target with the XD3D layout", "[rexglue][shadergen]") {
  RunFolder files;
  files.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  const RunResult run =
      files.Run(ShaderRunMode::kBuild, "base = \"xd3d\"\n", nullptr, {"dxil", "metal"});
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.result.error().message, "does not support the metal target"));
}

REX_TEST_CASE("A build run that succeeds writes the cache files and the shared constants header",
              "[rexglue][shadergen][dxc]") {
  auto dxc = rexglue::cli::FindDxc({});
  INFO((dxc ? std::string() : dxc.error().message));
  REQUIRE(dxc);

  RunFolder files;
  files.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  const RunResult run = files.Run(ShaderRunMode::kBuild, "");
  INFO(run.text);
  REQUIRE(run.result);

  for (const char* name :
       {rexglue::cli::kShaderCacheFileName, rexglue::cli::kShaderCacheDXILFileName,
        rexglue::cli::kShaderCacheSPIRVFileName, rexglue::cli::kSharedConstantsHeaderFileName}) {
    INFO(name);
    const fs::path path = files.GetOutput() / name;
    REQUIRE(fs::is_regular_file(path));
    CHECK(fs::file_size(path) > 0);
  }
  // The file of the Metal target, which was not built, is written empty.
  const fs::path metal = files.GetOutput() / rexglue::cli::kShaderCacheMetalFileName;
  REQUIRE(fs::is_regular_file(metal));
  CHECK(fs::file_size(metal) == 0);
  CHECK(Mentions(run.text, "  dxc: "));
  CHECK(Mentions(run.text, "  targets: dxil, spirv\n"));
  CHECK_FALSE(Mentions(run.text, "  metal: "));
}

#ifdef __APPLE__

REX_TEST_CASE("A build run for Metal writes the libraries and empty files for the other targets",
              "[rexglue][shadergen][metal]") {
  if (auto tool = rexglue::cli::FindMetal("macosx"); !tool) {
    SKIP(tool.error().message);
  }
  RunFolder files;
  files.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  const RunResult run =
      files.Run(ShaderRunMode::kBuild, "alpha_test_variants = true\n", nullptr, {"metal"});
  INFO(run.text);
  REQUIRE(run.result);
  CHECK(Mentions(run.text, "  metal: Apple metal version "));
  CHECK(Mentions(run.text, "  metal path: "));
  CHECK(Mentions(run.text, "  targets: metal\n"));
  CHECK_FALSE(Mentions(run.text, "  dxc: "));
  CHECK(Mentions(run.text, "  shaders with and without the alpha test: 1\n"));

  const fs::path out = files.GetOutput();
  for (const char* name :
       {rexglue::cli::kShaderCacheFileName, rexglue::cli::kShaderCacheMetalFileName,
        rexglue::cli::kSharedConstantsHeaderFileName}) {
    INFO(name);
    REQUIRE(fs::is_regular_file(out / name));
    CHECK(fs::file_size(out / name) > 0);
  }
  for (const char* name :
       {rexglue::cli::kShaderCacheDXILFileName, rexglue::cli::kShaderCacheSPIRVFileName}) {
    INFO(name);
    REQUIRE(fs::is_regular_file(out / name));
    CHECK(fs::file_size(out / name) == 0);
  }
  const std::string source = rex::test::ReadText(out / rexglue::cli::kShaderCacheFileName);
  CHECK(Mentions(source, "#embed \"shader_cache_metal.bin\""));
  CHECK(Mentions(source, "constexpr u8 kDXIL[1] = {0};"));
  CHECK(Mentions(source, "constexpr rex::xenos::ShaderCacheEntry kEntries[2] = {"));
}

REX_TEST_CASE(
    "The manifest step builds the Metal target, skips an unchanged run and builds a "
    "changed layout",
    "[rexglue][shadergen][manifest][metal]") {
  if (auto tool = rexglue::cli::FindMetal("macosx"); !tool) {
    SKIP(tool.error().message);
  }
  RunFolder files;
  files.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  files.Add("v.bin", MakeVertexProgram(), MakeVertexFixture(ShaderUsage::kPosition));
  rex::test::WriteText(files.folder.path / "layout.toml", "");
  rex::codegen::ShadersConfig config;
  config.input = "in";
  config.layout = "layout.toml";
  config.out_directory_path = "out";
  config.targets = {"metal"};

  int builds = 0;
  int dxc_queries = 0;
  std::string text;
  rexglue::cli::ShaderBuildHooks hooks;
  hooks.get_dxc_version = [&](const fs::path&) -> rex::Result<std::string> {
    ++dxc_queries;
    return std::string("dxc");
  };
  hooks.get_metal_version = [](const rexglue::cli::ShaderBuildJob&) -> rex::Result<std::string> {
    auto tool = rexglue::cli::FindMetal("macosx");
    if (!tool) {
      return rex::Err<std::string>(tool.error());
    }
    return tool->version;
  };
  hooks.build = [&](const rexglue::cli::ShaderBuildJob& job,
                    rexglue::cli::ShaderBuildReport& report) -> rex::Result<void> {
    ++builds;
    ShaderRunOptions options;
    options.path = job.input.generic_string();
    options.output = job.output.generic_string();
    options.layout = job.layout.generic_string();
    options.targets = job.targets;
    return RunShadergen(
        ShaderRunMode::kBuild, options, [&text](std::string_view part) { text += part; }, &report);
  };
  const auto run = [&] {
    return rexglue::cli::BuildManifestShaders(config, files.folder.path, "tool", 7, 1, hooks,
                                              false);
  };

  auto first = run();
  INFO(text);
  INFO((first ? std::string() : first.error().message));
  REQUIRE(first);
  CHECK(first->built);
  const fs::path metal = files.GetOutput() / rexglue::cli::kShaderCacheMetalFileName;
  REQUIRE(fs::is_regular_file(metal));
  CHECK(fs::file_size(metal) > 0);
  CHECK(fs::is_regular_file(files.GetOutput() / rexglue::cli::kShaderCacheStampFileName));
  const std::string first_library = rex::test::ReadText(metal);

  auto second = run();
  REQUIRE(second);
  CHECK_FALSE(second->built);
  CHECK(builds == 1);

  rex::test::WriteText(files.folder.path / "layout.toml",
                       "[compile.metal]\nminimum_os = \"14.0\"\n");
  auto third = run();
  INFO((third ? std::string() : third.error().message));
  REQUIRE(third);
  CHECK(third->built);
  CHECK(builds == 2);
  CHECK(rex::test::ReadText(metal) != first_library);
  auto fourth = run();
  REQUIRE(fourth);
  CHECK_FALSE(fourth->built);
  CHECK(builds == 2);
  CHECK(dxc_queries == 0);
}

#endif  // __APPLE__

REX_TEST_CASE("A build run counts the objects with and without the alpha test",
              "[rexglue][shadergen][dxc]") {
  auto dxc = rexglue::cli::FindDxc({});
  INFO((dxc ? std::string() : dxc.error().message));
  REQUIRE(dxc);

  RunFolder files;
  files.Add("a.bin", MakeAddProgram(), MakeShadowFixture());
  const RunResult one = files.Run(ShaderRunMode::kBuild, "");
  INFO(one.text);
  REQUIRE(one.result);
  CHECK(Mentions(one.text, "  shaders compiled: 1 of 1\n  objects per target: 1\n"));
  CHECK_FALSE(Mentions(one.text, "shaders with and without the alpha test"));

  const RunResult two = files.Run(ShaderRunMode::kBuild, "alpha_test_variants = true\n");
  INFO(two.text);
  REQUIRE(two.result);
  CHECK(Mentions(two.text,
                 "  shaders compiled: 1 of 1\n  objects per target: 2\n"
                 "  shaders with and without the alpha test: 1\n"));
}

REX_TEST_CASE("A refused shader does not hide the errors of the layout rules",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 hash = files.Add("v.bin", MakeVertexProgram(), Fixture{});
  const RunResult run = files.Run(ShaderRunMode::kHLSL, MakeCompareRule({hash ^ 1}));
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kConfig);
  CHECK(Mentions(run.text, "warning: refused "));
  CHECK(Mentions(run.text, "error: [[compare_fetch]] number 1: the shader " + FormatHash(hash ^ 1) +
                               " is in no file of the run"));
}

namespace {

/** The modules that a run over a XEX reads it with. */
struct XEXModules {
  rex::test::TempFolder root{"rexglue_shadergen_tool_"};
  rex::test::ObjectApp<rex::codegen::ToolApp> tools{"shadergen_test", root.path};
};

std::vector<rex::u8> BuildShader(const Program& program, Fixture fixture) {
  fixture.microcode = program.Words();
  return Build(fixture).bytes;
}

rex::u64 HashShader(const std::vector<rex::u8>& bytes) {
  const auto container = rex::xenos::ShaderContainer::Parse(bytes);
  REQUIRE(container.has_value());
  return container->GetHash();
}

/** An image that starts as a PE image does and holds zeros. */
std::vector<rex::u8> MakeImage() {
  std::vector<rex::u8> image(0x2000, 0);
  image[0] = 0x4D;
  image[1] = 0x5A;
  image[2] = 0x90;
  return image;
}

void Place(std::vector<rex::u8>& image, size_t offset, const std::vector<rex::u8>& bytes) {
  REQUIRE(offset + bytes.size() <= image.size());
  std::copy(bytes.begin(), bytes.end(), image.begin() + static_cast<std::ptrdiff_t>(offset));
}

/** An encrypted and compressed XEX with the image at 0x82000000. */
std::vector<rex::u8> PackXEX(std::vector<rex::u8> image) {
  rex::test::XEXSpec spec;
  spec.compression = rex::kernel::kXEXCompressionNormal;
  spec.encrypted = true;
  spec.image = std::move(image);
  return rex::test::BuildXEX(spec);
}

}  // namespace

REX_TEST_CASE("A run finds the shaders inside an encrypted and compressed XEX",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  const std::vector<rex::u8> tap = BuildShader(MakeTapProgram(), MakeShadowFixture());
  const std::vector<rex::u8> add = BuildShader(MakeAddProgram(), MakeShadowFixture());
  std::vector<rex::u8> image = MakeImage();
  Place(image, 0x100, tap);
  Place(image, 0x400, add);
  Place(image, 0x700, tap);
  const RunFolder files;
  files.Write("game.xex", PackXEX(image));

  const RunResult info = files.Run(ShaderRunMode::kInfo, "", "game.xex");
  INFO(info.text);
  CHECK(info.result);
  CHECK(Mentions(info.text, "game.xex: 3 shaders\n"));
  CHECK(Mentions(info.text, FormatHash(HashShader(tap)) + " pixel game.xex@0x82000100\n"));
  CHECK(Mentions(info.text, FormatHash(HashShader(add)) + " pixel game.xex@0x82000400\n"));
  CHECK(Mentions(info.text, FormatHash(HashShader(tap)) + " pixel game.xex@0x82000700\n"));

  const RunResult hlsl = files.Run(ShaderRunMode::kHLSL, "", "game.xex");
  INFO(hlsl.text);
  CHECK(hlsl.result);
  CHECK(Mentions(hlsl.text, "  repeated shaders: 1\n  shaders written: 2\n"));
  CHECK(fs::exists(files.GetOutput() / (FormatHash(HashShader(tap)) + ".hlsl")));
  CHECK(fs::exists(files.GetOutput() / (FormatHash(HashShader(add)) + ".hlsl")));
}

REX_TEST_CASE("The container magic is a shader only when a shader follows it",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  std::vector<rex::u8> image = MakeImage();
  // The magic and data that is no header.
  rex::test::PutBE32(image, 0x100, 0x102A1100);
  for (size_t i = 0x104; i < 0x180; ++i) {
    image[i] = static_cast<rex::u8>(i * 37 + 11);
  }
  // A header that the parser accepts, with no microcode.
  rex::test::PutBE32(image, 0x200, 0x102A1100);
  rex::test::PutBE32(image, 0x204, 0x100);
  rex::test::PutBE32(image, 0x218, 0x24);
  // A shader that is not at a multiple of 4.
  Place(image, 0x402, BuildShader(MakeAddProgram(), MakeShadowFixture()));
  const RunFolder files;
  files.Write("game.xex", PackXEX(image));

  files.Write("game.bin", image);

  for (const auto& [name, base] : {std::pair{"game.xex", 0x82000000U}, std::pair{"game.bin", 0U}}) {
    const RunResult run = files.Run(ShaderRunMode::kInfo, "", name);
    INFO(run.text);
    CHECK_FALSE(run.result);
    CHECK(Mentions(run.text, std::format("warning: {}@0x{:08X} ", name, base + 0x100)));
    CHECK(Mentions(run.text, std::format("warning: {}@0x{:08X} ", name, base + 0x200)));
    CHECK(Mentions(run.text, std::format("failed {}: the file holds no shader\n", name)));
  }
  const RunResult folder = files.Run(ShaderRunMode::kInfo, "");
  INFO(folder.text);
  CHECK(folder.result);
  CHECK(Mentions(folder.text, "  skipped files: 2\n"));
}

REX_TEST_CASE("Shaders run alike from a shader file, an archive and a XEX",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  const std::vector<rex::u8> add = BuildShader(MakeAddProgram(), MakeShadowFixture());
  const std::vector<rex::u8> refused = BuildShader(MakeVertexProgram(), Fixture{});
  std::vector<rex::u8> image = MakeImage();
  Place(image, 0x100, add);
  Place(image, 0x400, refused);

  const RunFolder shaders;
  shaders.Write("add.bin", add);
  shaders.Write("refused.bin", refused);
  const RunFolder archive;
  archive.Write("pack.bin", image);
  const RunFolder xex;
  xex.Write("game.xex", PackXEX(image));

  const std::string file = FormatHash(HashShader(add)) + ".hlsl";
  const std::string warning = "warning: refused " + FormatHash(HashShader(refused)) + " ";
  std::vector<std::string> outputs;
  for (const auto& [folder, place] :
       {std::pair{&shaders, "refused.bin: "}, std::pair{&archive, "pack.bin@0x00000400: "},
        std::pair{&xex, "game.xex@0x82000400: "}}) {
    const RunResult run = folder->Run(ShaderRunMode::kHLSL, "");
    INFO(run.text);
    CHECK(run.result);
    CHECK(Mentions(run.text, warning + place));
    CHECK(Mentions(run.text,
                   "  shaders read: 2\n  repeated shaders: 0\n  shaders written: 1\n"
                   "  shaders refused: 1\n"));
    outputs.push_back(rex::test::ReadText(folder->GetOutput() / file));
  }
  CHECK_FALSE(outputs[0].empty());
  CHECK(outputs[0] == outputs[1]);
  CHECK(outputs[0] == outputs[2]);
}

REX_TEST_CASE("A shader file and a XEX that holds the same shader give one output",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  const RunFolder files;
  const rex::u64 hash = files.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  std::vector<rex::u8> image = MakeImage();
  Place(image, 0x100, BuildShader(MakeAddProgram(), MakeShadowFixture()));
  files.Write("game.xex", PackXEX(image));

  const RunResult run = files.Run(ShaderRunMode::kHLSL, "");
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(run.text, "  repeated shaders: 1\n  shaders written: 1\n"));
  CHECK(fs::exists(files.GetOutput() / (FormatHash(hash) + ".hlsl")));
}

REX_TEST_CASE("A damaged XEX fails a run and a patch in a folder is skipped",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  std::vector<rex::u8> image = MakeImage();
  Place(image, 0x100, BuildShader(MakeAddProgram(), MakeShadowFixture()));
  const std::vector<rex::u8> xex = PackXEX(image);

  rex::filesystem::IFileSystemFactory* factory = REX_FILESYSTEM_FACTORY();
  REQUIRE(factory);
  const auto base = factory->ParseXEX(xex);
  REQUIRE(base);
  rex::test::XEXSpec patch_spec;
  patch_spec.module_flags = rex::kernel::kXEXModulePatchDelta;
  patch_spec.compression = rex::kernel::kXEXCompressionDelta;
  patch_spec.patch_descriptor = rex::test::BuildPatchDescriptor(**base);
  patch_spec.patch_body = rex::test::BuildPatchBody();

  const RunFolder patched;
  patched.Add("add.bin", MakeAddProgram(), MakeShadowFixture());
  patched.Write("game.xexp", rex::test::BuildXEX(patch_spec));
  const RunResult folder = patched.Run(ShaderRunMode::kInfo, "");
  INFO(folder.text);
  CHECK(folder.result);
  CHECK(Mentions(folder.text, "  skipped files: 1\n"));
  CHECK_FALSE(patched.Run(ShaderRunMode::kInfo, "", "game.xexp").result);

  std::vector<rex::u8> undecodable = xex;
  undecodable[undecodable.size() - 0x100] ^= 0xFF;
  const std::vector<rex::u8> truncated(xex.begin(), xex.begin() + 0x20);
  for (const std::vector<rex::u8>& damaged : {undecodable, truncated}) {
    const RunFolder files;
    files.Write("game.xex", damaged);
    for (const char* file : {static_cast<const char*>(nullptr), "game.xex"}) {
      const RunResult run = files.Run(ShaderRunMode::kInfo, "", file);
      INFO(run.text);
      CHECK_FALSE(run.result);
      CHECK(Mentions(run.text, "failed game.xex: "));
    }
  }
}

REX_TEST_CASE("A disasm run of a XEX writes a file for each shader into a folder",
              "[rexglue][shadergen]") {
  XEXModules modules;
  REQUIRE(modules.tools.Start());
  const std::vector<rex::u8> tap = BuildShader(MakeTapProgram(), MakeShadowFixture());
  const std::vector<rex::u8> add = BuildShader(MakeAddProgram(), MakeShadowFixture());
  std::vector<rex::u8> image = MakeImage();
  Place(image, 0x100, tap);
  Place(image, 0x400, add);
  const RunFolder files;
  files.Write("game.xex", PackXEX(image));

  const RunResult run = files.Run(ShaderRunMode::kDisasm, "", "game.xex");
  INFO(run.text);
  CHECK(run.result);
  CHECK(Mentions(rex::test::ReadText(files.GetOutput() / (FormatHash(HashShader(tap)) + ".txt")),
                 "tfetch2D r1"));
  CHECK(fs::exists(files.GetOutput() / (FormatHash(HashShader(add)) + ".txt")));
}

REX_TEST_CASE("A folder with a file named outside the code page of the host is read",
              "[rexglue][shadergen]") {
  const RunFolder folder;
  folder.Add("shader.pso", MakeAddProgram(), MakeShadowFixture());
  const fs::path name = rex::string::to_path("\xE6\x97\xA5.txt");
  rex::test::WriteText(folder.folder.path / "in" / name, "no shader");

  const RunResult run = folder.Run(ShaderRunMode::kInfo, "");
  REQUIRE(run.result);
  CHECK(Mentions(run.text, "skipped files: 1"));
}
