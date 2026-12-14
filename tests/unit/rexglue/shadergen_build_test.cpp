/**
 * @file        tests/unit/rexglue/shadergen_build_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include <rex/platform/process.h>
#include <rex/xenos/shader_cache.h>

#include "file_text.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "rexglue/command/dxc_tool.h"
#include "rexglue/command/run_process.h"
#include "rexglue/command/shadergen_build.h"
#include "rexglue/command/shadergen_cache.h"
#include "rexglue/command/shadergen_layout.h"
#include "rexglue/command/shadergen_shared.h"
#include "temp_folder.h"
#include "xenos/shader/hlsl_translator.h"
#include "xenos/shader/shader_container.h"

namespace {

namespace fs = std::filesystem;
using rex::xenos::ShaderContainerType;
using rexglue::cli::ShaderTarget;

bool Has(const std::vector<std::string>& list, const char* word) {
  return std::find(list.begin(), list.end(), word) != list.end();
}

bool Mentions(const std::string& text, const char* needle) {
  return text.find(needle) != std::string::npos;
}

constexpr const char* kPixelSource = "float4 main() : SV_Target0 { return float4(1, 0, 0, 1); }\n";

/** Finds the dxc executable, and fails the test with the places searched when there is none. */
rexglue::cli::DxcTool FindRealDxc() {
  auto tool = rexglue::cli::FindDxc({});
  INFO((tool ? std::string() : tool.error().message));
  REQUIRE(tool);
  return std::move(*tool);
}

#ifndef _WIN32
/** Sets an environment variable for the life of the object. */
class EnvironmentOverride {
 public:
  EnvironmentOverride(const char* name, const char* value) : name_(name) {
    if (const char* old = std::getenv(name)) {
      old_ = old;
      had_ = true;
    }
    setenv(name, value, 1);
  }
  ~EnvironmentOverride() {
    if (had_) {
      setenv(name_, old_.c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

  EnvironmentOverride(const EnvironmentOverride&) = delete;
  EnvironmentOverride& operator=(const EnvironmentOverride&) = delete;

 private:
  const char* name_;
  std::string old_;
  bool had_ = false;
};
#endif

}  // namespace

REX_TEST_CASE("The layout holds the profiles and the compile arguments", "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"(
vertex_profile = "vs_6_1"
pixel_profile = "ps_6_2"
[compile.dxil]
arguments = ["-HV", "2021"]
pixel_arguments = ["-Qstrip_reflect"]
[compile.spirv]
vertex_arguments = ["-fvk-invert-y"]
)");
  REQUIRE(layout);
  CHECK(layout->vertex_profile == "vs_6_1");
  CHECK(layout->pixel_profile == "ps_6_2");
  CHECK(layout->dxil.arguments == std::vector<std::string>{"-HV", "2021"});
  CHECK(layout->dxil.vertex_arguments.empty());
  CHECK(layout->dxil.pixel_arguments == std::vector<std::string>{"-Qstrip_reflect"});
  CHECK(layout->spirv.arguments.empty());
  CHECK(layout->spirv.vertex_arguments == std::vector<std::string>{"-fvk-invert-y"});
}

REX_TEST_CASE("The reference layout compiles with the plain profiles and no arguments",
              "[rexglue][shadergen]") {
  const auto reference = rex::xenos::MakeReferenceLayout();
  CHECK(reference.vertex_profile == "vs_6_0");
  CHECK(reference.pixel_profile == "ps_6_0");
  CHECK(reference.dxil.arguments.empty());
  CHECK(reference.spirv.pixel_arguments.empty());
}

REX_TEST_CASE("A compile key that is not known names the allowed keys", "[rexglue][shadergen]") {
  auto table = rexglue::cli::ParseShaderBindingLayout("[compile.hlsl]\narguments = []\n");
  REQUIRE_FALSE(table);
  CHECK(Mentions(table.error().message, "'hlsl'"));
  CHECK(Mentions(table.error().message, "dxil, spirv"));

  auto key = rexglue::cli::ParseShaderBindingLayout("[compile.dxil]\nflags = []\n");
  REQUIRE_FALSE(key);
  CHECK(Mentions(key.error().message, "[compile.dxil]"));
  CHECK(Mentions(key.error().message, "arguments, vertex_arguments, pixel_arguments"));

  auto not_strings = rexglue::cli::ParseShaderBindingLayout("[compile.dxil]\narguments = [1]\n");
  REQUIRE_FALSE(not_strings);
  CHECK(Mentions(not_strings.error().message, "array of strings"));
}

REX_TEST_CASE("The compile arguments start with the fixed ones and keep the order of the layout",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout(R"(
[compile.dxil]
arguments = ["-HV", "2021"]
vertex_arguments = ["-Zi"]
pixel_arguments = ["-Qstrip_reflect"]
[compile.spirv]
arguments = ["-fvk-use-dx-layout"]
vertex_arguments = ["-fvk-invert-y"]
)");
  REQUIRE(layout);
  const std::vector<fs::path> directories = {"first", "second"};

  const auto dxil_vertex = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kVertex, 0, directories);
  CHECK(dxil_vertex == std::vector<std::string>{"-E", "main", "-T", "vs_6_0", "-I", "first", "-I",
                                                "second", "-HV", "2021", "-Zi"});
  CHECK_FALSE(Has(dxil_vertex, "-spirv"));

  const auto dxil_pixel = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kPixel, 0, directories);
  CHECK(Has(dxil_pixel, "-Qstrip_reflect"));
  CHECK_FALSE(Has(dxil_pixel, "-Zi"));
  CHECK(Has(dxil_pixel, "ps_6_0"));

  const auto spirv_vertex = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kSPIRV, ShaderContainerType::kVertex, 0, directories);
  CHECK(spirv_vertex == std::vector<std::string>{"-E", "main", "-T", "vs_6_0", "-I", "first", "-I",
                                                 "second", "-spirv", "-fvk-use-dx-layout",
                                                 "-fvk-invert-y"});
  const auto spirv_pixel = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kSPIRV, ShaderContainerType::kPixel, 0, directories);
  CHECK_FALSE(Has(spirv_pixel, "-fvk-invert-y"));
  CHECK(Has(spirv_pixel, "-spirv"));
}

REX_TEST_CASE("A shader that reads specialization bits gets the variant profile for DXIL only",
              "[rexglue][shadergen]") {
  auto layout = rexglue::cli::ParseShaderBindingLayout("variant_profile = \"lib_6_3\"\n");
  REQUIRE(layout);
  const std::vector<fs::path> directories = {"first"};

  const auto variant = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kPixel, 2, directories);
  CHECK(variant == std::vector<std::string>{"-T", "lib_6_3", "-I", "first"});

  const auto plain = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kPixel, 0, directories);
  CHECK(plain == std::vector<std::string>{"-E", "main", "-T", "ps_6_0", "-I", "first"});

  const auto spirv = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kSPIRV, ShaderContainerType::kPixel, 2, directories);
  CHECK(spirv == std::vector<std::string>{"-E", "main", "-T", "ps_6_0", "-I", "first", "-spirv"});

  auto none = rexglue::cli::ParseShaderBindingLayout("");
  REQUIRE(none);
  const auto unset = rexglue::cli::MakeCompileArguments(
      *none, ShaderTarget::kDXIL, ShaderContainerType::kPixel, 2, directories);
  CHECK(Has(unset, "ps_6_0"));
}

REX_TEST_CASE("The targets are read once each in a fixed order", "[rexglue][shadergen]") {
  auto both = rexglue::cli::ParseShaderTargets({});
  REQUIRE(both);
  CHECK(*both == std::vector<ShaderTarget>{ShaderTarget::kDXIL, ShaderTarget::kSPIRV});

  auto reversed = rexglue::cli::ParseShaderTargets({"spirv", "dxil", "spirv"});
  REQUIRE(reversed);
  CHECK(*reversed == std::vector<ShaderTarget>{ShaderTarget::kDXIL, ShaderTarget::kSPIRV});

  auto unknown = rexglue::cli::ParseShaderTargets({"dxbc"});
  REQUIRE_FALSE(unknown);
  CHECK(Mentions(unknown.error().message, "'dxbc'"));
  CHECK(Mentions(unknown.error().message, "dxil, spirv"));
}

REX_TEST_CASE("The dependency file lists the files after the target", "[rexglue][shadergen]") {
  const auto files = rexglue::cli::ParseDependencies(
      "out.dxil: source.hlsl \\\n  dir/one.hlsli two\\ words.hlsli\\\n  /abs/three.hlsli\n");
  REQUIRE(files.size() == 4);
  CHECK(files[0] == fs::path("source.hlsl"));
  CHECK(files[1] == fs::path("dir/one.hlsli"));
  CHECK(files[2] == fs::path("two words.hlsli"));
  CHECK(files[3] == fs::path("/abs/three.hlsli"));

  // The colon of a volume letter does not end the target.
  const auto windows = rexglue::cli::ParseDependencies("C:/out/a.dxil: C:/src/a.hlsl\r\n");
  REQUIRE(windows.size() == 1);
  CHECK(windows[0] == fs::path("C:/src/a.hlsl"));

  CHECK(rexglue::cli::ParseDependencies("").empty());
  CHECK(rexglue::cli::ParseDependencies("target:\n").empty());
}

#ifndef _WIN32

REX_TEST_CASE("A process gives its output, its status and how it ended", "[rexglue][shadergen]") {
  const auto run = [](const char* script, std::chrono::milliseconds timeout) {
    return rexglue::cli::RunProcess("/bin/sh", {"-c", script}, timeout);
  };
  const auto exited = run("echo out; echo err 1>&2; exit 3", std::chrono::seconds(30));
  REQUIRE(exited.started);
  CHECK_FALSE(exited.crashed);
  CHECK_FALSE(exited.timed_out);
  CHECK(exited.status == 3);
  CHECK(Mentions(exited.output, "out"));
  CHECK(Mentions(exited.output, "err"));

  const auto crashed = run("kill -SEGV $$", std::chrono::seconds(30));
  REQUIRE(crashed.started);
  CHECK(crashed.crashed);
  CHECK(crashed.status == 11);

  const auto slow = run("sleep 30", std::chrono::milliseconds(200));
  REQUIRE(slow.started);
  CHECK(slow.timed_out);
  CHECK_FALSE(slow.crashed);

  const auto missing = rexglue::cli::RunProcess("/absent/program", {}, std::chrono::seconds(30));
  CHECK_FALSE(missing.started);
  CHECK_FALSE(missing.error.empty());
}

REX_TEST_CASE("The dxc search starts with the folder given and lists the places",
              "[rexglue][shadergen]") {
  rex::test::TempFolder folder;
  const fs::path script = folder.path / "dxc";
  rex::test::WriteText(script, "#!/bin/sh\necho 'fake dxc 1.0'\n");
  fs::permissions(script, fs::perms::owner_all);
  auto given = rexglue::cli::FindDxc(folder.path);
  REQUIRE(given);
  CHECK(given->executable == script);
  CHECK(given->version == "fake dxc 1.0");

  const EnvironmentOverride sdk("VULKAN_SDK", "/absent/sdk");
  const EnvironmentOverride path("PATH", "/absent/first:/absent/second");
  rex::test::TempFolder empty;
  auto none = rexglue::cli::FindDxc(empty.path);
  REQUIRE_FALSE(none);
  const std::string& message = none.error().message;
  CHECK(Mentions(message, "the directory given"));
  CHECK(Mentions(message, "VULKAN_SDK (/absent/sdk)"));
  CHECK(Mentions(message, "/absent/first"));
  CHECK(Mentions(message, "/absent/second"));
  CHECK(message.find("the directory given") < message.find("VULKAN_SDK"));
  CHECK(message.find("VULKAN_SDK") < message.find("/absent/first"));
}

#endif

/** One HLSL file in a temporary folder, compiled by the dxc found on this machine. */
struct DxcRun {
  rex::test::TempFolder folder;
  rexglue::cli::DxcTool tool = FindRealDxc();

  rexglue::cli::DxcOutput Compile(const std::string& source, std::vector<std::string> arguments,
                                  const char* name = "shader") const {
    rexglue::cli::DxcRequest request;
    request.source = folder.path / (std::string(name) + ".hlsl");
    rex::test::WriteText(request.source, source);
    request.arguments = std::move(arguments);
    request.object = folder.path / (std::string(name) + ".obj");
    request.dependencies = folder.path / (std::string(name) + ".d");
    return rexglue::cli::RunDxc(tool, request, std::chrono::minutes(5));
  }
};

REX_TEST_CASE("The dxc executable reports its version and compiles to DXIL and SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  CHECK_FALSE(run.tool.version.empty());

  const rexglue::cli::DxcOutput dxil = run.Compile(kPixelSource, {"-E", "main", "-T", "ps_6_0"});
  INFO(dxil.diagnostics);
  REQUIRE(dxil.ok);
  REQUIRE(dxil.object.size() > 4);
  CHECK(std::memcmp(dxil.object.data(), "DXBC", 4) == 0);

  const rexglue::cli::DxcOutput spirv =
      run.Compile(kPixelSource, {"-E", "main", "-T", "ps_6_0", "-spirv"});
  INFO(spirv.diagnostics);
  REQUIRE(spirv.ok);
  REQUIRE(spirv.object.size() > 4);
  rex::u32 magic = 0;
  std::memcpy(&magic, spirv.object.data(), sizeof(magic));
  CHECK(magic == 0x07230203u);
}

REX_TEST_CASE("A compile that dxc refuses returns the diagnostics", "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rexglue::cli::DxcOutput bad = run.Compile(
      "float4 main() : SV_Target0 { return undefined_name; }\n", {"-E", "main", "-T", "ps_6_0"});
  CHECK_FALSE(bad.ok);
  CHECK(bad.object.empty());
  CHECK(Mentions(bad.diagnostics, "undefined_name"));
}

REX_TEST_CASE("The included files come from the dependency file and the folders keep their order",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const fs::path first = run.folder.path / "first";
  const fs::path second = run.folder.path / "second";
  fs::create_directories(first);
  fs::create_directories(second);
  rex::test::WriteText(second / "value.hlsli", "#define VALUE 0.5\n");
  rex::test::WriteText(second / "only_second.hlsli", "#define SECOND 1\n");
  const std::string source =
      "#include \"value.hlsli\"\n#include \"only_second.hlsli\"\n"
      "float4 main() : SV_Target0 { return float4(VALUE, SECOND, 0, 1); }\n";
  const std::vector<std::string> arguments = {"-E", "main",         "-T", "ps_6_0",
                                              "-I", first.string(), "-I", second.string()};

  const rexglue::cli::DxcOutput only_second = run.Compile(source, arguments);
  INFO(only_second.diagnostics);
  REQUIRE(only_second.ok);
  const auto has_include = [&](const rexglue::cli::DxcOutput& out, const fs::path& wanted) {
    return std::any_of(out.includes.begin(), out.includes.end(), [&](const fs::path& include) {
      return fs::weakly_canonical(include) == fs::weakly_canonical(wanted);
    });
  };
  CHECK(has_include(only_second, second / "value.hlsli"));
  CHECK(has_include(only_second, second / "only_second.hlsli"));

  // A file in the first folder wins over the one in the second.
  rex::test::WriteText(first / "value.hlsli", "#define VALUE 0.25\n");
  const rexglue::cli::DxcOutput shadowed = run.Compile(source, arguments);
  REQUIRE(shadowed.ok);
  CHECK(has_include(shadowed, first / "value.hlsli"));
  CHECK_FALSE(has_include(shadowed, second / "value.hlsli"));

  const rexglue::cli::DxcOutput missing = run.Compile(
      "#include \"absent.hlsli\"\nfloat4 main() : SV_Target0 { return 0; }\n", arguments);
  CHECK_FALSE(missing.ok);
  CHECK(Mentions(missing.diagnostics, "absent.hlsli"));
}

REX_TEST_CASE("A build compiles every shader for every target and reports every failure",
              "[rexglue][shadergen][dxc]") {
  rex::test::TempFolder work;
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
  input.work_directory = work.path;
  const auto make = [](rex::u64 hash, const char* name, const std::string& text) {
    rexglue::cli::BuildShader shader;
    shader.hash = hash;
    shader.name = name;
    shader.type = ShaderContainerType::kPixel;
    shader.text = text;
    return shader;
  };
  input.shaders.push_back(make(0x30, "0000000000000030", kPixelSource));
  input.shaders.push_back(make(0x20, "0000000000000020", "float4 main() : SV_Target0 { bad1 }"));
  input.shaders.push_back(make(0x10, "0000000000000010", kPixelSource));
  input.shaders.push_back(make(0x40, "0000000000000040", "float4 main() : SV_Target0 { bad2 }"));

  rexglue::cli::BuildOutput output;
  auto status = rexglue::cli::CompileShaders(input, output);
  INFO((status ? std::string() : status.error().message));
  REQUIRE(status);
  CHECK_FALSE(output.dxc_version.empty());

  // The two good shaders are kept in the order of their hashes, with both objects.
  REQUIRE(output.shaders.size() == 2);
  CHECK(output.shaders[0].hash == 0x10);
  CHECK(output.shaders[1].hash == 0x30);
  CHECK_FALSE(output.shaders[0].dxil.empty());
  CHECK_FALSE(output.shaders[0].spirv.empty());

  // Both bad shaders fail for both targets, and every failure names the hash and the target.
  REQUIRE(output.failures.size() == 4);
  CHECK(Mentions(output.failures[0], "0000000000000020 dxil:"));
  CHECK(Mentions(output.failures[1], "0000000000000020 spirv:"));
  CHECK(Mentions(output.failures[2], "0000000000000040 dxil:"));
  CHECK(Mentions(output.failures[3], "0000000000000040 spirv:"));
}

REX_TEST_CASE("A project header that includes the reference header compiles for every target",
              "[rexglue][shadergen][dxc]") {
  rex::test::TempFolder work;
  rex::test::TempFolder includes;
  rex::test::WriteText(includes.path / "title.hlsli",
                       "#include \"rexglue_shader.hlsli\"\n#define TITLE_ALPHA 1.0\n");
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
  input.work_directory = work.path;
  input.layout.header = "title.hlsli";
  input.include_directories = {includes.path};
  rexglue::cli::BuildShader shader;
  shader.hash = 0x50;
  shader.name = "0000000000000050";
  shader.type = ShaderContainerType::kPixel;
  shader.text =
      "#include \"title.hlsli\"\n"
      "float4 main() : SV_Target0 { return float4(1, 0, 0, TITLE_ALPHA); }\n";
  input.shaders.push_back(shader);

  rexglue::cli::BuildOutput output;
  auto status = rexglue::cli::CompileShaders(input, output);
  INFO((status ? std::string() : status.error().message));
  REQUIRE(status);
  INFO((output.failures.empty() ? std::string() : output.failures[0]));
  CHECK(output.failures.empty());
  REQUIRE(output.shaders.size() == 1);
  CHECK_FALSE(output.shaders[0].dxil.empty());
  CHECK_FALSE(output.shaders[0].spirv.empty());
}

REX_TEST_CASE("Files that repeat a shader count once and a clash is an error",
              "[rexglue][shadergen]") {
  rexglue::cli::ShaderInputs inputs;
  const std::string text = "float4 main() : SV_Target0 { return 0; }";

  auto first = inputs.Add(0x10, "a.bin", text);
  REQUIRE(first);
  CHECK(*first);
  auto repeat = inputs.Add(0x10, "copy/a.bin", text);
  REQUIRE(repeat);
  CHECK_FALSE(*repeat);
  auto other = inputs.Add(0x20, "b.bin", text);
  REQUIRE(other);
  CHECK(*other);

  auto clash = inputs.Add(0x10, "c.bin", text + " // changed");
  REQUIRE_FALSE(clash);
  CHECK(Mentions(clash.error().message, "a.bin"));
  CHECK(Mentions(clash.error().message, "c.bin"));
  CHECK(Mentions(clash.error().message, "0000000000000010"));
}

namespace {

#ifdef _WIN32
constexpr const char* kSpirvValName = "spirv-val.exe";
constexpr char kPathSeparator = ';';
#else
constexpr const char* kSpirvValName = "spirv-val";
constexpr char kPathSeparator = ':';
#endif

/** Finds spirv-val beside the dxc executable or on the path, or returns an empty path. */
fs::path FindSpirvVal(const fs::path& dxc) {
  std::vector<fs::path> places = {dxc.parent_path() / kSpirvValName};
  if (const auto path = rex::platform::GetEnvironmentValue("PATH")) {
    size_t start = 0;
    while (start <= path->size()) {
      const size_t end = path->find(kPathSeparator, start);
      const std::string folder =
          path->substr(start, end == std::string::npos ? std::string::npos : end - start);
      if (!folder.empty()) {
        places.push_back(fs::path(folder) / kSpirvValName);
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
  }
  for (const fs::path& place : places) {
    std::error_code error;
    if (fs::is_regular_file(place, error)) {
      return place;
    }
  }
  return {};
}

/** Translates a fixture shader with the reference layout into HLSL. */
std::string TranslateFixture(const shader_test::Program& program, shader_test::Fixture fixture) {
  fixture.microcode = program.Words();
  const shader_test::Built built = shader_test::Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  auto text =
      rex::gpu::HlslShaderTranslator::Translate(*container, rex::xenos::MakeReferenceLayout());
  INFO((text ? std::string() : text.error().message));
  REQUIRE(text);
  return *text;
}

/** A vertex shader that writes an indexed constant plus a register to the position. */
std::string MakeVertexFixture() {
  shader_test::Alu alu;
  alu.vector_opcode = shader_test::AluVectorOpcode::kAdd;
  alu.vector_dest = 62;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = 10;
  alu.src1_temp = false;
  alu.const_0_relative = true;
  alu.const_address_register_relative = true;
  alu.src2_register = 1;
  shader_test::Program program;
  program.Add(shader_test::Exec(0, 1, shader_test::Sequence({false}), true));
  program.AddBody(alu);
  shader_test::Fixture fixture;
  fixture.constants = {{"g_Matrix", rex::xenos::ConstantRegisterSet::kFloat, 10, 4}};
  return TranslateFixture(program, fixture);
}

/** A pixel shader that writes a constant times a register to the first color output. */
std::string MakePixelFixture() {
  shader_test::Alu alu;
  alu.vector_opcode = shader_test::AluVectorOpcode::kMul;
  alu.vector_dest = 0;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = 2;
  alu.src1_temp = false;
  alu.src2_register = 1;
  shader_test::Program program;
  program.Add(shader_test::Exec(0, 1, shader_test::Sequence({false}), true));
  program.AddBody(alu);
  shader_test::Fixture fixture;
  fixture.vertex = false;
  fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  fixture.constants = {{"g_Tint", rex::xenos::ConstantRegisterSet::kFloat, 2, 1}};
  return TranslateFixture(program, fixture);
}

}  // namespace

REX_TEST_CASE(
    "A translated vertex shader compiles to DXIL, both stages compile to valid SPIR-V, "
    "and both read back from the cache",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::test::WriteText(run.folder.path / rex::xenos::kReferenceShaderHeaderName,
                       std::string(rex::xenos::GetReferenceShaderHeader()));
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shared);
  rex::test::WriteText(run.folder.path / rex::xenos::kSharedConstantsShaderName, *shared);
  struct Stage {
    const char* name;
    ShaderContainerType type;
    std::string text;
    bool dxil;
  };
  const Stage stages[] = {
      {"vertex", ShaderContainerType::kVertex, MakeVertexFixture(), true},
      {"pixel", ShaderContainerType::kPixel, MakePixelFixture(), false},
  };
  CHECK(Mentions(stages[0].text, "float4 g_Matrix[4] : packoffset(c10);"));
  CHECK(Mentions(stages[0].text, "g_Matrix[min((uint)(INDEX), 245u)]"));
  const auto reads_matrix = [](const std::string& text) {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
      if (!line.starts_with("#define") && Mentions(line, "g_Matrix(")) {
        return true;
      }
    }
    return false;
  };
  CHECK(reads_matrix(stages[0].text));
  std::vector<rexglue::cli::CompiledShader> shaders;
  std::vector<fs::path> modules;
  for (const Stage& stage : stages) {
    INFO(stage.name);
    INFO(stage.text);
    rexglue::cli::CompiledShader shader;
    if (stage.dxil) {
      const std::string dxil_name = std::string(stage.name) + "_dxil";
      const rexglue::cli::DxcOutput dxil =
          run.Compile(stage.text,
                      rexglue::cli::MakeCompileArguments(layout, ShaderTarget::kDXIL, stage.type, 0,
                                                         {run.folder.path}),
                      dxil_name.c_str());
      INFO(dxil.diagnostics);
      REQUIRE(dxil.ok);
      shader.dxil = dxil.object;
    }
    const rexglue::cli::DxcOutput spirv =
        run.Compile(stage.text,
                    rexglue::cli::MakeCompileArguments(layout, ShaderTarget::kSPIRV, stage.type, 0,
                                                       {run.folder.path}),
                    stage.name);
    INFO(spirv.diagnostics);
    REQUIRE(spirv.ok);

    shader.hash = shaders.size() + 1;
    shader.type = stage.type;
    shader.spirv = spirv.object;
    shaders.push_back(std::move(shader));
    modules.push_back(run.folder.path / (std::string(stage.name) + ".obj"));
  }

  const auto files =
      rexglue::cli::RenderShaderCache(shaders, {ShaderTarget::kDXIL, ShaderTarget::kSPIRV});
  INFO((files ? std::string() : files.error().message));
  REQUIRE(files);
  const rex::xenos::ShaderCache cache(files->entries,
                                      rex::xenos::ShaderBlock{files->dxil, files->dxil_size},
                                      rex::xenos::ShaderBlock{files->spirv, files->spirv_size});
  const auto dxil_objects = cache.LoadDXIL();
  INFO((dxil_objects ? std::string() : dxil_objects.error().message));
  REQUIRE(dxil_objects);
  const auto spirv_objects = cache.LoadSPIRV();
  INFO((spirv_objects ? std::string() : spirv_objects.error().message));
  REQUIRE(spirv_objects);
  for (const rexglue::cli::CompiledShader& shader : shaders) {
    INFO(shader.hash);
    const rex::xenos::ShaderCacheEntry* entry = cache.FindEntry(shader.hash);
    REQUIRE(entry != nullptr);
    CHECK(std::ranges::equal(dxil_objects->Get(*entry), shader.dxil));
    CHECK(std::ranges::equal(spirv_objects->Get(*entry), shader.spirv));
  }

  const fs::path validator = FindSpirvVal(run.tool.executable);
  if (validator.empty()) {
    SKIP("spirv-val is not beside " << run.tool.executable.string() << " or on the path");
  }
  for (const fs::path& module : modules) {
    INFO(module.string());
    const rexglue::cli::ProcessResult result = rexglue::cli::RunProcess(
        validator, {"--target-env", "vulkan1.2", module.string()}, std::chrono::minutes(1));
    INFO(result.output);
    INFO(result.error);
    REQUIRE(result.started);
    CHECK_FALSE(result.timed_out);
    CHECK(result.status == 0);
  }
}
