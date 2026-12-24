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

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "file_text.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "shadergen/dxc_tool.h"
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
    const fs::path path = folder.path / "in" / name;
    fs::create_directories(path.parent_path());
    rex::test::WriteText(path, std::string_view(reinterpret_cast<const char*>(built.bytes.data()),
                                                built.bytes.size()));
    return container->GetHash();
  }

  [[nodiscard]] fs::path GetOutput() const { return folder.path / "out"; }

  /** Runs over the input folder, or over one file of it when a name is given. */
  RunResult Run(ShaderRunMode mode, const std::string& layout, const char* file = nullptr) const {
    ShaderRunOptions options;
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

Alu TapCompare(rex::u32 destination, rex::u32 tap, rex::u32 ref) {
  Alu alu;
  alu.vector_opcode = AluVectorOpcode::kSgt;
  alu.vector_dest = destination;
  alu.vector_mask = 0b0001;
  alu.src1_register = tap;
  alu.src2_register = ref;
  return alu;
}

/** Exports the register to color 0, so the trimmed shader keeps the instructions that wrote it. */
Alu ExportColor(rex::u32 source) {
  Alu alu;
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
  Alu alu;
  alu.vector_opcode = AluVectorOpcode::kAdd;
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
  Alu alu;
  alu.vector_opcode = AluVectorOpcode::kAdd;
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

REX_TEST_CASE("A shadergen run over one file skips the checks of the whole run",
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

REX_TEST_CASE("A run that fails a check or refuses a shader writes no cache files",
              "[rexglue][shadergen]") {
  const auto has_cache_files = [](const RunFolder& files) {
    const fs::path out = files.GetOutput();
    return fs::exists(out / rexglue::cli::kShaderCacheFileName) ||
           fs::exists(out / rexglue::cli::kShaderCacheDXILFileName) ||
           fs::exists(out / rexglue::cli::kShaderCacheSPIRVFileName) ||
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

  RunFolder refused;
  refused.Add("v.bin", MakeVertexProgram(), Fixture{});
  const RunResult run = refused.Run(ShaderRunMode::kBuild, "");
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kFormat);
  CHECK(Mentions(run.text, "refused "));
  CHECK_FALSE(has_cache_files(refused));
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
}

REX_TEST_CASE("A refused shader does not hide the errors of the layout rules",
              "[rexglue][shadergen]") {
  RunFolder files;
  const rex::u64 hash = files.Add("v.bin", MakeVertexProgram(), Fixture{});
  const RunResult run = files.Run(ShaderRunMode::kHLSL, MakeCompareRule({hash ^ 1}));
  REQUIRE_FALSE(run.result);
  CHECK(run.result.error().category == rex::ErrorCategory::kFormat);
  CHECK(Mentions(run.text, "refused "));
  CHECK(Mentions(run.text, "error: [[compare_fetch]] number 1: the shader " + FormatHash(hash ^ 1) +
                               " is in no file of the run"));
}
