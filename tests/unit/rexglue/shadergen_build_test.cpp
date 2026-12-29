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
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <rex/platform/process.h>
#include <rex/string/text.h>
#include <rex/xenos/shader_cache.h>

#include "file_text.h"
#include "gpu/test_layout.h"
#include "gpu/hlsl_view_read.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "reference_shader.h"
#include "codegen/file_io.h"
#include "shadergen/dxc_tool.h"
#include "shadergen/metal_tool.h"
#include "shadergen/run_process.h"
#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/shadergen_layout.h"
#include "shadergen/shadergen_shared.h"
#include "temp_folder.h"
#include "shadergen/hlsl_translator.h"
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
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kVertex, directories);
  CHECK(dxil_vertex == std::vector<std::string>{"-E", "main", "-T", "vs_6_0", "-I", "first", "-I",
                                                "second", "-HV", "2021", "-Zi"});
  CHECK_FALSE(Has(dxil_vertex, "-spirv"));

  const auto dxil_pixel = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kDXIL, ShaderContainerType::kPixel, directories);
  CHECK(Has(dxil_pixel, "-Qstrip_reflect"));
  CHECK_FALSE(Has(dxil_pixel, "-Zi"));
  CHECK(Has(dxil_pixel, "ps_6_0"));

  const auto spirv_vertex = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kSPIRV, ShaderContainerType::kVertex, directories);
  CHECK(spirv_vertex == std::vector<std::string>{"-E", "main", "-T", "vs_6_0", "-I", "first", "-I",
                                                 "second", "-spirv", "-fvk-use-dx-layout",
                                                 "-fvk-invert-y"});
  const auto spirv_pixel = rexglue::cli::MakeCompileArguments(
      *layout, ShaderTarget::kSPIRV, ShaderContainerType::kPixel, directories);
  CHECK_FALSE(Has(spirv_pixel, "-fvk-invert-y"));
  CHECK(Has(spirv_pixel, "-spirv"));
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
  CHECK(Mentions(unknown.error().message, "dxil, spirv, metal"));

  auto metal = rexglue::cli::ParseShaderTargets({"metal"});
  REQUIRE(metal);
  CHECK(*metal == std::vector<ShaderTarget>{ShaderTarget::kMetal});
  auto all = rexglue::cli::ParseShaderTargets({"metal", "spirv", "dxil", "metal"});
  REQUIRE(all);
  CHECK(*all ==
        std::vector<ShaderTarget>{ShaderTarget::kDXIL, ShaderTarget::kSPIRV, ShaderTarget::kMetal});
  CHECK(std::string(rexglue::cli::GetShaderTargetName(ShaderTarget::kDXIL)) == "dxil");
  CHECK(std::string(rexglue::cli::GetShaderTargetName(ShaderTarget::kSPIRV)) == "spirv");
  CHECK(std::string(rexglue::cli::GetShaderTargetName(ShaderTarget::kMetal)) == "metal");
}

REX_TEST_CASE(
    "The Metal arguments are the standard, the minimum OS, the float arguments, the "
    "include directories and the layout arguments",
    "[rexglue][shadergen]") {
  const std::vector<fs::path> directories = {"first", "second"};
  const rex::xenos::ShaderBindingLayout reference = rex::xenos::MakeReferenceLayout();
  const auto plain = rexglue::cli::MakeCompileArguments(reference, ShaderTarget::kMetal,
                                                        ShaderContainerType::kPixel, directories);
  CHECK(plain == std::vector<std::string>{"-std=metal3.0", "-mmacosx-version-min=13.0",
                                          "-fmetal-math-mode=safe", "-ffp-contract=off",
                                          "-fpreserve-invariance", "-x", "metal", "-I", "first",
                                          "-I", "second"});

  auto layout = rexglue::cli::ParseShaderBindingLayout(R"(
[compile.dxil]
arguments = ["-HV", "2021"]
[compile.metal]
arguments = ["-D", "TITLE"]
vertex_arguments = ["-D", "VERTEX"]
pixel_arguments = ["-D", "PIXEL"]
standard = "metal3.1"
minimum_os = "17.0"
sdk = "iphoneos"
)");
  REQUIRE(layout);
  const auto vertex = rexglue::cli::MakeCompileArguments(*layout, ShaderTarget::kMetal,
                                                         ShaderContainerType::kVertex, {});
  CHECK(vertex == std::vector<std::string>{"-std=metal3.1", "-mios-version-min=17.0",
                                           "-fmetal-math-mode=safe", "-ffp-contract=off",
                                           "-fpreserve-invariance", "-x", "metal", "-D", "TITLE",
                                           "-D", "VERTEX"});
  const auto pixel = rexglue::cli::MakeCompileArguments(*layout, ShaderTarget::kMetal,
                                                        ShaderContainerType::kPixel, {});
  CHECK(Has(pixel, "PIXEL"));
  CHECK_FALSE(Has(pixel, "VERTEX"));
  CHECK_FALSE(Has(pixel, "-HV"));
  CHECK_FALSE(Has(pixel, "main"));

  layout->metal_compile.sdk = "iphonesimulator";
  CHECK(Has(rexglue::cli::MakeCompileArguments(*layout, ShaderTarget::kMetal,
                                               ShaderContainerType::kPixel, {}),
            "-mios-simulator-version-min=17.0"));
  // The arguments of the other targets do not change with the Metal table.
  CHECK(rexglue::cli::MakeCompileArguments(*layout, ShaderTarget::kDXIL,
                                           ShaderContainerType::kPixel, {}) ==
        std::vector<std::string>{"-E", "main", "-T", "ps_6_0", "-HV", "2021"});
}

#ifdef __APPLE__

REX_TEST_CASE("A build for Metal alone compiles a library for each shader without dxc",
              "[rexglue][shadergen][metal]") {
  auto tool = rexglue::cli::FindMetal("macosx");
  if (!tool) {
    SKIP(tool.error().message);
  }
  CHECK(Mentions(tool->version, "metal version"));
  CHECK(
      Mentions(tool->version, "(-fmetal-math-mode=safe -ffp-contract=off -fpreserve-invariance)"));
  CHECK(tool->version.find('\n') == std::string::npos);
  CHECK(fs::is_regular_file(tool->compiler));
  CHECK(fs::is_regular_file(tool->linker));
  CHECK(fs::is_directory(tool->sdk_path));

  rex::test::TempFolder work;
  rex::test::TempFolder includes;
  rex::test::WriteText(includes.path / "title.h", "#define TITLE_RED 0.5\n");
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kMetal};
  input.work_directory = work.path;
  input.include_directories = {includes.path};
  // A folder with no dxc in it does not fail the build, since no target runs dxc.
  input.dxc_directory = work.path / "absent";
  const auto make = [](rex::u64 hash, const char* name, ShaderContainerType type,
                       const std::string& text) {
    rexglue::cli::BuildShader shader;
    shader.hash = hash;
    shader.name = name;
    shader.type = type;
    shader.text = text;
    return shader;
  };
  const std::string pixel =
      "#include <metal_stdlib>\n#include \"title.h\"\nusing namespace metal;\n"
      "fragment float4 shaderMain(float4 position [[position]]) {\n"
      "#ifdef REX_NO_ALPHA_TEST\n  return float4(TITLE_RED, 0.0, 0.0, 1.0);\n"
      "#else\n  if (position.x < 4.0) { discard_fragment(); }\n"
      "  return float4(TITLE_RED, 1.0, 0.0, 1.0);\n#endif\n}\n";
  const std::string vertex =
      "#include <metal_stdlib>\nusing namespace metal;\n"
      "struct Output { float4 position [[position]]; };\n"
      "vertex Output shaderMain(uint index [[vertex_id]]) {\n"
      "  Output output; output.position = float4(float(index), 0.0, 0.0, 1.0); return output;\n}\n";
  input.shaders.push_back(make(0x30, "0000000000000030", ShaderContainerType::kPixel, pixel));
  input.shaders.push_back(make(0x20, "0000000000000020", ShaderContainerType::kPixel,
                               "fragment float4 shaderMain() { bad1 }"));
  input.shaders.push_back(make(0x10, "0000000000000010", ShaderContainerType::kVertex, vertex));
  input.shaders[0].alpha_test_variants = true;

  rexglue::cli::BuildOutput output;
  auto status = rexglue::cli::CompileShaders(input, output);
  INFO((status ? std::string() : status.error().message));
  REQUIRE(status);
  CHECK(output.dxc_version.empty());
  CHECK(output.dxc_path.empty());
  CHECK(output.metal_version == tool->version);
  CHECK(output.metal_path == tool->compiler);

  const auto is_library = [](const std::vector<rex::u8>& bytes) {
    return bytes.size() > 4 && std::equal(bytes.begin(), bytes.begin() + 4, "MTLB");
  };
  REQUIRE(output.shaders.size() == 2);
  CHECK(output.shaders[0].hash == 0x10);
  CHECK(output.shaders[1].hash == 0x30);
  CHECK(is_library(output.shaders[0].metal));
  CHECK(output.shaders[0].metal_no_alpha_test.empty());
  CHECK(is_library(output.shaders[1].metal));
  CHECK(is_library(output.shaders[1].metal_no_alpha_test));
  CHECK(output.shaders[1].metal != output.shaders[1].metal_no_alpha_test);
  CHECK(output.shaders[0].dxil.empty());
  CHECK(output.shaders[0].spirv.empty());

  REQUIRE(output.failures.size() == 1);
  CHECK(Mentions(output.failures[0], "0000000000000020 metal:"));
  CHECK(Mentions(output.failures[0], "bad1"));

  // The files of the compiler and of the work folder are not among the included files.
  REQUIRE(output.includes.size() == 1);
  CHECK(output.includes.begin()->filename() == "title.h");

  // The same sources in another work folder give the same libraries.
  rex::test::TempFolder other_work;
  input.work_directory = other_work.path;
  rexglue::cli::BuildOutput again;
  REQUIRE(rexglue::cli::CompileShaders(input, again));
  REQUIRE(again.shaders.size() == 2);
  CHECK(again.shaders[0].metal == output.shaders[0].metal);
  CHECK(again.shaders[1].metal == output.shaders[1].metal);
  CHECK(again.shaders[1].metal_no_alpha_test == output.shaders[1].metal_no_alpha_test);
}

REX_TEST_CASE("The arguments of the compile.metal table reach the Metal compiler",
              "[rexglue][shadergen][metal]") {
  if (auto tool = rexglue::cli::FindMetal("macosx"); !tool) {
    SKIP(tool.error().message);
  }
  rex::test::TempFolder work;
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kMetal};
  input.work_directory = work.path;
  rexglue::cli::BuildShader shader;
  shader.hash = 0x7;
  shader.name = "0000000000000007";
  shader.type = ShaderContainerType::kPixel;
  shader.text =
      "#include <metal_stdlib>\nusing namespace metal;\n"
      "fragment float4 shaderMain() { return float4(TITLE_VALUE, STAGE_VALUE, 0.0, 1.0); }\n";
  input.shaders.push_back(shader);

  rexglue::cli::BuildOutput output;
  REQUIRE(rexglue::cli::CompileShaders(input, output));
  REQUIRE(output.failures.size() == 1);
  CHECK(Mentions(output.failures[0], "TITLE_VALUE"));

  input.layout.metal_compile.arguments = {"-D", "TITLE_VALUE=0.25"};
  input.layout.metal_compile.pixel_arguments = {"-D", "STAGE_VALUE=0.5"};
  input.layout.metal_compile.vertex_arguments = {"-D", "STAGE_VALUE=bad"};
  REQUIRE(rexglue::cli::CompileShaders(input, output));
  INFO((output.failures.empty() ? std::string() : output.failures[0]));
  CHECK(output.failures.empty());
  REQUIRE(output.shaders.size() == 1);
  CHECK_FALSE(output.shaders[0].metal.empty());

  // A standard the compiler does not know fails the shader with what the compiler printed.
  input.layout.metal_compile.standard = "metal0.5";
  REQUIRE(rexglue::cli::CompileShaders(input, output));
  REQUIRE(output.failures.size() == 1);
  CHECK(Mentions(output.failures[0], "0000000000000007 metal:"));
  CHECK(Mentions(output.failures[0], "metal0.5"));
}

REX_TEST_CASE("A Metal library equals the one the compiler and metallib make through xcrun",
              "[rexglue][shadergen][metal]") {
  auto tool = rexglue::cli::FindMetal("macosx");
  if (!tool) {
    SKIP(tool.error().message);
  }
  rex::test::TempFolder work;
  const fs::path source = work.path / "shader.metal";
  rex::test::WriteText(source,
                       "#include <metal_stdlib>\nusing namespace metal;\n"
                       "fragment float4 shaderMain(float4 position [[position]]) {\n"
                       "  return float4(position.x * 0.5, 0.25, 0.0, 1.0);\n}\n");
  rexglue::cli::MetalRequest request;
  request.source = source;
  request.arguments = rexglue::cli::MakeCompileArguments(
      rex::xenos::MakeReferenceLayout(), ShaderTarget::kMetal, ShaderContainerType::kPixel, {});
  request.object = work.path / "direct.air";
  request.library = work.path / "direct.metallib";
  request.dependencies = work.path / "direct.d";
  const rexglue::cli::MetalOutput direct =
      rexglue::cli::RunMetal(*tool, request, std::chrono::minutes(5));
  INFO(direct.diagnostics);
  REQUIRE(direct.ok);

  const auto run = [](std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"-sdk", "macosx"});
    const rexglue::cli::ProcessResult result =
        rexglue::cli::RunProcess("/usr/bin/xcrun", arguments, std::chrono::minutes(5));
    INFO(result.output);
    REQUIRE(result.started);
    REQUIRE(result.status == 0);
  };
  const std::string object = rex::codegen::PathToGenericUTF8(work.path / "xcrun.air");
  const fs::path library = work.path / "xcrun.metallib";
  std::vector<std::string> compile = {"metal"};
  compile.insert(compile.end(), request.arguments.begin(), request.arguments.end());
  compile.push_back(
      std::format("-ffile-prefix-map={}=.", rex::codegen::PathToGenericUTF8(work.path)));
  compile.insert(compile.end(), {"-c", rex::codegen::PathToGenericUTF8(source), "-o", object});
  run(compile);
  run({"metallib", object, "-o", rex::codegen::PathToGenericUTF8(library)});
  const std::vector<rex::u8> through_xcrun = rex::test::ReadBytes(library);
  REQUIRE_FALSE(through_xcrun.empty());
  CHECK(direct.library == through_xcrun);
}

REX_TEST_CASE("A compile with the precompiled Metal types gives the library of one without",
              "[rexglue][shadergen][metal]") {
  auto tool = rexglue::cli::FindMetal("macosx");
  if (!tool) {
    SKIP(tool.error().message);
  }
  rex::test::TempFolder work;
  rex::test::TempFolder includes;
  rex::test::WriteText(includes.path / "title.h", "#define TITLE_RED 0.5\n");
  const fs::path source = work.path / "shader.metal";
  rex::test::WriteText(
      source,
      "#include <metal_stdlib>\n#include \"title.h\"\nusing namespace metal;\n"
      "struct Heap { array<texture2d<float>, 4> views; array<texture3d<uint>, 4> bits; };\n"
      "fragment float4 shaderMain(float4 position [[position]],\n"
      "    const device Heap& heap [[buffer(1)]], sampler state [[sampler(0)]]) {\n"
      "  float4 color = heap.views[1].sample(state, position.xy);\n"
      "  uint4 stored = heap.bits[2].read(uint3(0, 1, 2), 0);\n"
      "  return color * TITLE_RED + float4(stored);\n}\n");
  const std::vector<std::string> arguments =
      rexglue::cli::MakeCompileArguments(rex::xenos::MakeReferenceLayout(), ShaderTarget::kMetal,
                                         ShaderContainerType::kPixel, {includes.path});
  const fs::path precompiled = work.path / "types.pch";
  REQUIRE(
      rexglue::cli::PrecompileMetalTypes(*tool, arguments, precompiled, std::chrono::minutes(5)));
  CHECK(fs::is_regular_file(precompiled));

  const auto compile = [&](const char* name, const std::vector<std::string>& with,
                           const fs::path& loaded) {
    rexglue::cli::MetalRequest request;
    request.source = source;
    request.arguments = with;
    request.object = work.path / (std::string(name) + ".air");
    request.library = work.path / (std::string(name) + ".metallib");
    request.dependencies = work.path / (std::string(name) + ".d");
    request.precompiled = loaded;
    return rexglue::cli::RunMetal(*tool, request, std::chrono::minutes(5));
  };
  const rexglue::cli::MetalOutput plain = compile("plain", arguments, {});
  INFO(plain.diagnostics);
  REQUIRE(plain.ok);
  const rexglue::cli::MetalOutput loaded = compile("loaded", arguments, precompiled);
  INFO(loaded.diagnostics);
  REQUIRE(loaded.ok);
  CHECK(loaded.library == plain.library);
  // The header of the precompiled file is not among the included files.
  REQUIRE(loaded.includes.size() == 1);
  CHECK(loaded.includes[0].filename() == "title.h");
  CHECK(loaded.includes == plain.includes);

  // A file made for other arguments is not loaded, and the shader compiles without it.
  std::vector<std::string> defined = arguments;
  defined.insert(defined.end(), {"-D", "TITLE_OTHER=1"});
  const rexglue::cli::MetalOutput other = compile("other", defined, precompiled);
  INFO(other.diagnostics);
  REQUIRE(other.ok);
  CHECK(other.library == plain.library);

  // Arguments the compiler refuses give no file.
  std::vector<std::string> refused = arguments;
  refused.push_back("-std=metal0.5");
  CHECK_FALSE(rexglue::cli::PrecompileMetalTypes(*tool, refused, work.path / "refused.pch",
                                                 std::chrono::minutes(5)));
}

#endif  // __APPLE__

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

REX_TEST_CASE("The paths of a dependency file are UTF-8", "[rexglue][shadergen]") {
  const auto files = rexglue::cli::ParseDependencies(
      "a.dxil: C:/\xE6\x97\xA5\xE6\x9C\xAC/a.hlsl \\\n  C:/Jos\xC3\xA9/common.hlsli\n");
  REQUIRE(files.size() == 2);
  CHECK(files[0] == rex::string::to_path("C:/\xE6\x97\xA5\xE6\x9C\xAC/a.hlsl"));
  CHECK(files[1] == rex::string::to_path("C:/Jos\xC3\xA9/common.hlsli"));
  CHECK(rex::codegen::PathToGenericUTF8(files[1]) == "C:/Jos\xC3\xA9/common.hlsli");
}

REX_TEST_CASE("A relative work folder records no file of its own", "[rexglue][shadergen][dxc]") {
  rex::test::TempFolder work;
  rex::test::TempFolder includes;
  rex::test::WriteText(includes.path / "title.hlsli",
                       "#include \"rexglue_shader.hlsli\"\n#define TITLE_ALPHA 1.0\n");
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kDXIL};
  input.work_directory = "cache";
  input.layout.header = "title.hlsli";
  input.include_directories = {includes.path};
  rexglue::cli::BuildShader shader;
  shader.hash = 0x52;
  shader.name = "0000000000000052";
  shader.type = ShaderContainerType::kPixel;
  shader.text =
      "#include \"title.hlsli\"\n"
      "float4 main() : SV_Target0 { return float4(1, 0, 0, TITLE_ALPHA); }\n";
  input.shaders.push_back(shader);

  const std::filesystem::path previous = std::filesystem::current_path();
  std::filesystem::current_path(work.path);
  rexglue::cli::BuildOutput output;
  auto status = rexglue::cli::CompileShaders(input, output);
  std::filesystem::current_path(previous);
  INFO((status ? std::string() : status.error().message));
  REQUIRE(status);
  CHECK(output.failures.empty());
  REQUIRE(output.includes.size() == 1);
  CHECK(output.includes.begin()->filename() == "title.hlsli");
}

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
  input.shaders[0].vertex_buffer_inputs = 0x5;

  rexglue::cli::BuildOutput output;
  auto status = rexglue::cli::CompileShaders(input, output);
  INFO((status ? std::string() : status.error().message));
  REQUIRE(status);
  CHECK_FALSE(output.dxc_version.empty());

  // The two good shaders are kept in the order of their hashes, with both objects.
  REQUIRE(output.shaders.size() == 2);
  CHECK(output.shaders[0].hash == 0x10);
  CHECK(output.shaders[1].hash == 0x30);
  CHECK(output.shaders[0].vertex_buffer_inputs == 0);
  CHECK(output.shaders[1].vertex_buffer_inputs == 0x5);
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

REX_TEST_CASE(
    "A project header that includes the arithmetic file and defines the texture names compiles for "
    "every target",
    "[rexglue][shadergen][dxc]") {
  rex::test::TempFolder work;
  rex::test::TempFolder includes;
  rex::test::WriteText(
      includes.path / "title.hlsli",
      "#include \"rexglue_shader_arithmetic.hlsli\"\n"
      "Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);\n"
      "SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);\n"
      "float4 tfetch2D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float2 "
      "texCoord, float2 offset)\n"
      "{\n"
      "\treturn g_Texture2DDescriptorHeap[textureIndex].Sample("
      "g_SamplerDescriptorHeap[samplerIndex], texCoord + offset) * float(fetch.words[0]);\n"
      "}\n");
  rexglue::cli::BuildInput input;
  input.targets = {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
  input.work_directory = work.path;
  input.layout.header = "title.hlsli";
  input.include_directories = {includes.path};
  rexglue::cli::BuildShader shader;
  shader.hash = 0x51;
  shader.name = "0000000000000051";
  shader.type = ShaderContainerType::kPixel;
  shader.text =
      "#include \"title.hlsli\"\n"
      "#ifdef REXGLUE_SHADER_TEXTURE_HLSLI\n"
      "#error the arithmetic file includes the texture file\n"
      "#endif\n"
      "float4 main(float4 a : TEXCOORD0) : SV_Target0\n"
      "{\n"
      "\trexTextureFetch fetch = rexMakeTextureFetch(1u, 0u, 0u, 0u, 0u, 0u);\n"
      "\treturn tfetch2D(0u, 0u, fetch, a.xy, a.zw);\n"
      "}\n";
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

/** Translates a fixture shader with a layout into HLSL. */
std::string TranslateFixture(
    const shader_test::Program& program, shader_test::Fixture fixture,
    const rex::xenos::ShaderBindingLayout& layout = shader_test::MakeTestLayout()) {
  fixture.microcode = program.Words();
  const shader_test::Built built = shader_test::Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  auto text = rex::gpu::HLSLShaderTranslator::Translate(*container, layout);
  INFO((text ? std::string() : text.error().message));
  REQUIRE(text);
  return text->text;
}

/** A program of ALU instructions in exec blocks of four, the last of which ends the shader. */
shader_test::Program MakeALUProgram(const std::vector<shader_test::ALU>& instructions) {
  shader_test::Program program;
  const rex::u32 count = static_cast<rex::u32>(instructions.size());
  for (rex::u32 first = 0; first < count; first += 4) {
    const rex::u32 block = std::min<rex::u32>(4, count - first);
    program.Add(shader_test::Exec(first, block, 0, first + block == count));
  }
  for (const shader_test::ALU& instruction : instructions) {
    program.AddBody(instruction);
  }
  return program;
}

/** The instruction that adds two registers into the position or the first color output. */
shader_test::ALU MakeOutputInstruction(bool vertex, rex::u32 first, rex::u32 second) {
  shader_test::ALU alu;
  alu.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
  alu.vector_dest = vertex ? 62 : 0;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = first;
  alu.src2_register = second;
  return alu;
}

shader_test::Fixture MakeStageFixture(bool vertex) {
  shader_test::Fixture fixture;
  if (!vertex) {
    fixture.vertex = false;
    fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  }
  return fixture;
}

/** Writes the reference header and the shared constants of a layout beside the shaders. */
void WriteHeaders(const DxcRun& run, const rex::xenos::ShaderBindingLayout& layout) {
  rex::test::WriteReferenceShaderFiles(run.folder.path);
  auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shared);
  rex::test::WriteText(run.folder.path / rex::xenos::kSharedConstantsShaderName, *shared);
}

/**
 * Compiles a shader for one target with the arguments of a layout. The object is the file with the
 * name and the extension obj in the folder of the run.
 */
rexglue::cli::DxcOutput CompileForTarget(const DxcRun& run,
                                         const rex::xenos::ShaderBindingLayout& layout,
                                         const std::string& name, ShaderContainerType type,
                                         const std::string& text, ShaderTarget target) {
  INFO(name);
  INFO(text);
  rexglue::cli::DxcOutput output =
      run.Compile(text, rexglue::cli::MakeCompileArguments(layout, target, type, {run.folder.path}),
                  name.c_str());
  INFO(output.diagnostics);
  REQUIRE(output.ok);
  return output;
}

/**
 * Compiles a shader for DXIL and for SPIR-V with the arguments of a layout. The SPIR-V module is
 * the file with the name and the extension obj in the folder of the run.
 *
 * @return The SPIR-V words.
 */
std::vector<rex::u32> CompileForEveryTarget(const DxcRun& run,
                                            const rex::xenos::ShaderBindingLayout& layout,
                                            const std::string& name, ShaderContainerType type,
                                            const std::string& text) {
  CompileForTarget(run, layout, name + "_dxil", type, text, ShaderTarget::kDXIL);
  const rexglue::cli::DxcOutput spirv =
      CompileForTarget(run, layout, name, type, text, ShaderTarget::kSPIRV);
  std::vector<rex::u32> words(spirv.object.size() / sizeof(rex::u32));
  std::memcpy(words.data(), spirv.object.data(), words.size() * sizeof(rex::u32));
  return words;
}

/** Checks SPIR-V modules of a run with spirv-val, or skips the test when it is not found. */
void ValidateModules(const DxcRun& run, const std::vector<fs::path>& modules,
                     const std::vector<std::string>& options = {}) {
  const fs::path validator = FindSpirvVal(run.tool.executable);
  if (validator.empty()) {
    SKIP("spirv-val is not beside " << run.tool.executable.string() << " or on the path");
  }
  for (const fs::path& module : modules) {
    INFO(module.string());
    std::vector<std::string> arguments = {"--target-env", "vulkan1.2"};
    arguments.insert(arguments.end(), options.begin(), options.end());
    arguments.push_back(module.string());
    const rexglue::cli::ProcessResult result =
        rexglue::cli::RunProcess(validator, arguments, std::chrono::minutes(1));
    INFO(result.output);
    INFO(result.error);
    REQUIRE(result.started);
    CHECK_FALSE(result.timed_out);
    CHECK(result.status == 0);
  }
}

/** The listing that dxc writes for the object of a compile with the given name. */
std::string Disassemble(const DxcRun& run, const std::string& name) {
  const rexglue::cli::ProcessResult result = rexglue::cli::RunProcess(
      run.tool.executable, {"-dumpbin", (run.folder.path / (name + ".obj")).string()},
      std::chrono::minutes(1));
  INFO(result.output);
  INFO(result.error);
  REQUIRE(result.started);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
  return result.output;
}

/** A vertex shader that writes an element of a constant array plus a register to the position. */
std::string MakeVertexFixture() {
  shader_test::ALU alu;
  alu.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
  alu.vector_dest = 62;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = 12;
  alu.src1_temp = false;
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
  shader_test::ALU alu;
  alu.vector_opcode = shader_test::ALUVectorOpcode::kMul;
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
    "A translated vertex shader and pixel shader compile to DXIL and valid SPIR-V and read back "
    "from the cache",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::test::WriteReferenceShaderFiles(run.folder.path);
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shared);
  rex::test::WriteText(run.folder.path / rex::xenos::kSharedConstantsShaderName, *shared);
  struct Stage {
    const char* name;
    ShaderContainerType type;
    std::string text;
  };
  const Stage stages[] = {
      {"vertex", ShaderContainerType::kVertex, MakeVertexFixture()},
      {"pixel", ShaderContainerType::kPixel, MakePixelFixture()},
  };
  CHECK(Mentions(stages[0].text, "float4 g_Matrix[4] : packoffset(c10);"));
  CHECK(Mentions(stages[0].text, "#define g_Matrix(INDEX) g_Matrix[INDEX]"));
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
    const std::string dxil_name = std::string(stage.name) + "_dxil";
    const rexglue::cli::DxcOutput dxil =
        run.Compile(stage.text,
                    rexglue::cli::MakeCompileArguments(layout, ShaderTarget::kDXIL, stage.type,
                                                       {run.folder.path}),
                    dxil_name.c_str());
    INFO(dxil.diagnostics);
    REQUIRE(dxil.ok);
    shader.dxil = dxil.object;
    const rexglue::cli::DxcOutput spirv =
        run.Compile(stage.text,
                    rexglue::cli::MakeCompileArguments(layout, ShaderTarget::kSPIRV, stage.type,
                                                       {run.folder.path}),
                    stage.name);
    INFO(spirv.diagnostics);
    REQUIRE(spirv.ok);

    shader.hash = shaders.size() + 1;
    shader.type = stage.type;
    shader.vertex_buffer_inputs = stage.type == ShaderContainerType::kVertex ? 0x5 : 0;
    shader.fetch_constant_textures = stage.type == ShaderContainerType::kPixel ? 0x9 : 0;
    shader.cube_textures = stage.type == ShaderContainerType::kPixel ? 0x2 : 0;
    shader.spirv = spirv.object;
    shaders.push_back(std::move(shader));
    modules.push_back(run.folder.path / (std::string(stage.name) + ".obj"));
  }

  const auto files =
      rexglue::cli::RenderShaderCache(shaders, {ShaderTarget::kDXIL, ShaderTarget::kSPIRV});
  INFO((files ? std::string() : files.error().message));
  REQUIRE(files);
  const rex::xenos::ShaderCache cache(
      files->entries, rex::xenos::CompressedShaderObjects{files->dxil, files->dxil_size},
      rex::xenos::CompressedShaderObjects{files->spirv, files->spirv_size});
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
    CHECK(entry->vertex_buffer_inputs == shader.vertex_buffer_inputs);
    CHECK(entry->fetch_constant_textures == shader.fetch_constant_textures);
    CHECK(entry->cube_textures == shader.cube_textures);
  }

  ValidateModules(run, modules);
}

namespace {

/**
 * One instruction for each sum, product, limit, transcendental and address register operation,
 * then the output.
 */
std::vector<shader_test::ALU> MakeArithmeticInstructions(bool vertex) {
  using shader_test::ALUScalarOpcode;
  using shader_test::ALUVectorOpcode;
  std::vector<shader_test::ALU> instructions;
  for (const ALUVectorOpcode opcode :
       {ALUVectorOpcode::kAdd, ALUVectorOpcode::kMul, ALUVectorOpcode::kMad, ALUVectorOpcode::kDp4,
        ALUVectorOpcode::kDp3, ALUVectorOpcode::kDp2Add, ALUVectorOpcode::kMax,
        ALUVectorOpcode::kMin, ALUVectorOpcode::kMax4, ALUVectorOpcode::kDst,
        ALUVectorOpcode::kMaxA, ALUVectorOpcode::kFrc, ALUVectorOpcode::kSetpGtPush}) {
    shader_test::ALU alu;
    alu.vector_opcode = opcode;
    alu.vector_dest = 2;
    alu.vector_mask = 0b1111;
    alu.vector_clamp = opcode == ALUVectorOpcode::kFrc;
    alu.src1_register = 0x80;
    alu.src2_register = 1;
    alu.src2_negate = true;
    alu.src3_register = 2;
    instructions.push_back(alu);
  }
  for (const ALUScalarOpcode opcode :
       {ALUScalarOpcode::kAdds,      ALUScalarOpcode::kSubs,   ALUScalarOpcode::kAddsPrev,
        ALUScalarOpcode::kSubsPrev,  ALUScalarOpcode::kMuls,   ALUScalarOpcode::kMulsPrev,
        ALUScalarOpcode::kMulsPrev2, ALUScalarOpcode::kMaxs,   ALUScalarOpcode::kMins,
        ALUScalarOpcode::kExp,       ALUScalarOpcode::kLog,    ALUScalarOpcode::kLogc,
        ALUScalarOpcode::kRcp,       ALUScalarOpcode::kRcpc,   ALUScalarOpcode::kRcpf,
        ALUScalarOpcode::kRsq,       ALUScalarOpcode::kRsqc,   ALUScalarOpcode::kRsqf,
        ALUScalarOpcode::kSqrt,      ALUScalarOpcode::kSin,    ALUScalarOpcode::kCos,
        ALUScalarOpcode::kMaxAs,     ALUScalarOpcode::kMaxAsf, ALUScalarOpcode::kFrcs,
        ALUScalarOpcode::kSetpPop}) {
    shader_test::ALU alu;
    alu.scalar_opcode = opcode;
    alu.scalar_dest = 3;
    alu.scalar_mask = 0b0001;
    alu.scalar_clamp = opcode == ALUScalarOpcode::kFrcs;
    alu.src3_register = 1;
    alu.src3_swizzle =
        shader_test::ALUSwizzle(shader_test::kY, shader_test::kY, shader_test::kZ, shader_test::kX);
    instructions.push_back(alu);
  }
  instructions.push_back(MakeOutputInstruction(vertex, 2, 3));
  return instructions;
}

}  // namespace

REX_TEST_CASE("Shaders with every exact arithmetic operation compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.accuracy.vertex_math = rex::xenos::Accuracy::kExact;
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  layout.trim_output = false;
  WriteHeaders(run, layout);
  std::vector<fs::path> modules;
  for (const bool vertex : {true, false}) {
    const std::string text = TranslateFixture(MakeALUProgram(MakeArithmeticInstructions(vertex)),
                                              MakeStageFixture(vertex), layout);
    CHECK(Mentions(text, "asfloat(rexDot4Bits("));
    CHECK(Mentions(text, "rexFrcBits("));
    CHECK(Mentions(text, "rexRsqBits("));
    const std::string name = vertex ? "exact_vertex" : "exact_pixel";
    CompileForEveryTarget(run, layout, name,
                          vertex ? ShaderContainerType::kVertex : ShaderContainerType::kPixel,
                          text);
    modules.push_back(run.folder.path / (name + ".obj"));
  }
  ValidateModules(run, modules);
}

REX_TEST_CASE("Shaders with every fast arithmetic operation compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.trim_output = false;
  WriteHeaders(run, layout);
  std::vector<fs::path> modules;
  struct Mode {
    const char* name;
    bool vertex;
    rex::xenos::Accuracy vertex_math;
  };
  using rex::xenos::Accuracy;
  for (const Mode mode :
       {Mode{"console_vertex", true, Accuracy::kExact}, Mode{"fast_vertex", true, Accuracy::kFast},
        Mode{"fast_pixel", false, Accuracy::kFast}}) {
    INFO(mode.name);
    layout.accuracy.vertex_math = mode.vertex_math;
    const bool is_exact = mode.vertex && mode.vertex_math == Accuracy::kExact;
    const std::string text =
        TranslateFixture(MakeALUProgram(MakeArithmeticInstructions(mode.vertex)),
                         MakeStageFixture(mode.vertex), layout);
    CHECK(Mentions(text, is_exact ? "asfloat(rexDot4Bits(" : "float4 p = "));
    CHECK(Mentions(text, "precise float4 p = ") == (mode.vertex && !is_exact));
    CHECK(Mentions(text, is_exact ? "rexRsqBits(" : "rexRsqf("));
    CHECK(Mentions(text, "rexFrcBits(") == is_exact);
    CHECK(Mentions(text, "out precise float4 oPos") == mode.vertex);
    CompileForEveryTarget(run, layout, mode.name,
                          mode.vertex ? ShaderContainerType::kVertex : ShaderContainerType::kPixel,
                          text);
    modules.push_back(run.folder.path / (std::string(mode.name) + ".obj"));
  }
  ValidateModules(run, modules);
}

REX_TEST_CASE(
    "Shaders that read the constant file by a relative index compile to DXIL and valid "
    "SPIR-V",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  std::vector<fs::path> modules;
  for (const bool trim : {false, true}) {
    layout.trim_output = trim;
    for (const bool vertex : {true, false}) {
      shader_test::ALU relative;
      relative.vector_opcode = shader_test::ALUVectorOpcode::kMaxA;
      relative.vector_dest = 2;
      relative.vector_mask = 0b1111;
      relative.src1_register = 10;
      relative.src1_temp = false;
      relative.const_0_relative = true;
      relative.const_address_register_relative = true;
      relative.src2_register = 1;
      shader_test::ALU named;
      named.vector_opcode = shader_test::ALUVectorOpcode::kMad;
      named.vector_dest = 3;
      named.vector_mask = 0b1111;
      named.src1_register = 4;
      named.src1_temp = false;
      named.src2_register = 12;
      named.src2_temp = false;
      named.src3_register = 30;
      named.src3_temp = false;
      shader_test::Fixture fixture = MakeStageFixture(vertex);
      fixture.constants = {{"g_Color", rex::xenos::ConstantRegisterSet::kFloat, 4, 1},
                           {"g_Matrix", rex::xenos::ConstantRegisterSet::kFloat, 10, 4}};
      const std::string text = TranslateFixture(
          MakeALUProgram({relative, named, MakeOutputInstruction(vertex, 2, 3)}), fixture, layout);
      CHECK(Mentions(text, "rexReadConstantFile(a0 + 10)"));
      CHECK(Mentions(text, "float4 g_ConstantFile[256] : packoffset(c0);"));
      CHECK(Mentions(text, "#define g_Matrix(INDEX) g_ConstantFile[10 + (INDEX)]"));
      CHECK(Mentions(text, "#define c30 g_ConstantFile[30]"));
      CHECK(Mentions(text, "return g_VertexConstant0;") == !vertex);
      const std::string name =
          std::string(trim ? "trimmed_" : "full_") + (vertex ? "file_vertex" : "file_pixel");
      CompileForEveryTarget(run, layout, name,
                            vertex ? ShaderContainerType::kVertex : ShaderContainerType::kPixel,
                            text);
      modules.push_back(run.folder.path / (name + ".obj"));
    }
  }
  ValidateModules(run, modules);
}

REX_TEST_CASE("Vertex shaders with and without a point size write compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  std::vector<fs::path> modules;
  for (const bool writes_size : {false, true}) {
    std::vector<shader_test::ALU> instructions = {MakeOutputInstruction(true, 0, 1)};
    if (writes_size) {
      shader_test::ALU size = MakeOutputInstruction(true, 0, 1);
      size.vector_dest = 63;
      size.vector_mask = 0b0001;
      instructions.push_back(size);
    }
    const std::string text =
        TranslateFixture(MakeALUProgram(instructions), MakeStageFixture(true), layout);
    CHECK(Mentions(text, "rexPointSizeEighths(") == writes_size);
    const std::string name = writes_size ? "written_size_vertex" : "default_size_vertex";
    const std::vector<rex::u32> words =
        CompileForEveryTarget(run, layout, name, ShaderContainerType::kVertex, text);
    // OpDecorate with the decoration BuiltIn and the value PointSize.
    constexpr rex::u32 kOpDecorate = 71;
    constexpr rex::u32 kDecorationBuiltIn = 11;
    constexpr rex::u32 kBuiltInPointSize = 1;
    bool is_decorated = false;
    for (size_t i = 0; i + 3 < words.size(); ++i) {
      is_decorated |= words[i] == (4u << 16 | kOpDecorate) && words[i + 2] == kDecorationBuiltIn &&
                      words[i + 3] == kBuiltInPointSize;
    }
    CHECK(is_decorated);
    modules.push_back(run.folder.path / (name + ".obj"));
  }
  ValidateModules(run, modules);
}

namespace {

/** The count of the instructions with an opcode in a SPIR-V module. */
rex::u32 CountInstructions(const std::vector<rex::u32>& words, rex::u32 opcode) {
  rex::u32 count = 0;
  size_t position = 5;
  while (position < words.size()) {
    const rex::u32 length = words[position] >> 16;
    if (length == 0) {
      break;
    }
    count += static_cast<rex::u32>((words[position] & 0xFFFF) == opcode);
    position += length;
  }
  return count;
}

/** The float additions and products of a SPIR-V module, those without NoContraction. */
struct ContractionCount {
  rex::u32 total = 0;
  rex::u32 open = 0;
};

ContractionCount CountContractions(const std::vector<rex::u32>& words) {
  constexpr rex::u32 kOpDecorate = 71;
  constexpr rex::u32 kDecorationNoContraction = 42;
  constexpr rex::u32 kOpFAdd = 129;
  constexpr rex::u32 kOpFSub = 131;
  constexpr rex::u32 kOpFMul = 133;
  constexpr rex::u32 kOpVectorTimesScalar = 142;
  constexpr rex::u32 kOpDot = 148;
  std::set<rex::u32> decorated;
  std::vector<rex::u32> results;
  size_t position = 5;
  while (position < words.size()) {
    const rex::u32 length = words[position] >> 16;
    if (length == 0 || position + length > words.size()) {
      break;
    }
    const rex::u32 opcode = words[position] & 0xFFFF;
    if (opcode == kOpDecorate && length == 3 && words[position + 2] == kDecorationNoContraction) {
      decorated.insert(words[position + 1]);
    }
    if (opcode == kOpFAdd || opcode == kOpFSub || opcode == kOpFMul ||
        opcode == kOpVectorTimesScalar || opcode == kOpDot) {
      results.push_back(words[position + 2]);
    }
    position += length;
  }
  ContractionCount count;
  count.total = static_cast<rex::u32>(results.size());
  for (const rex::u32 result : results) {
    count.open += static_cast<rex::u32>(!decorated.contains(result));
  }
  return count;
}

/** A number of float operations of a DXIL listing, and the text of their instructions. */
struct DxilFloatCount {
  rex::u32 total = 0;
  /** The strict instructions, one per line. */
  std::string strict_lines;
  /** The instructions that are not strict, one per line. */
  std::string fast_lines;
};

/** The float operations of a DXIL listing. */
struct DxilFloatCounts {
  /** The fadd, fsub and fmul instructions, strict without the fast flag. */
  DxilFloatCount sums_and_products;
  /** The fdiv instructions, strict without the fast flag, and the float calls of dx.op, strict
   * with dx.precise. */
  DxilFloatCount divisions_and_calls;
};

DxilFloatCounts CountDxilFloatOperations(const std::string& listing) {
  DxilFloatCounts counts;
  std::istringstream lines(listing);
  for (std::string line; std::getline(lines, line);) {
    const auto add_instruction = [&line](DxilFloatCount& count, const std::string& opcode) {
      if (line.find(" = " + opcode + " ") != std::string::npos) {
        ++count.total;
        const bool is_strict = line.find(" = " + opcode + " fast ") == std::string::npos;
        (is_strict ? count.strict_lines : count.fast_lines) += line + '\n';
      }
    };
    add_instruction(counts.sums_and_products, "fadd");
    add_instruction(counts.sums_and_products, "fsub");
    add_instruction(counts.sums_and_products, "fmul");
    add_instruction(counts.divisions_and_calls, "fdiv");
    if (Mentions(line, " = call ") && Mentions(line, "float @dx.op.")) {
      ++counts.divisions_and_calls.total;
      DxilFloatCount& calls = counts.divisions_and_calls;
      (Mentions(line, "!dx.precise") ? calls.strict_lines : calls.fast_lines) += line + '\n';
    }
  }
  return counts;
}

/** The descriptor set and binding of each resource variable of a SPIR-V module. */
std::set<std::pair<rex::u32, rex::u32>> GetDescriptorBindings(const std::vector<rex::u32>& words) {
  constexpr rex::u32 kOpDecorate = 71;
  constexpr rex::u32 kDecorationBinding = 33;
  constexpr rex::u32 kDecorationDescriptorSet = 34;
  std::map<rex::u32, rex::u32> sets;
  std::map<rex::u32, rex::u32> bindings;
  size_t position = 5;
  while (position < words.size()) {
    const rex::u32 length = words[position] >> 16;
    if (length == 0) {
      break;
    }
    if ((words[position] & 0xFFFF) == kOpDecorate && length == 4 && position + 3 < words.size()) {
      const rex::u32 target = words[position + 1];
      const rex::u32 decoration = words[position + 2];
      if (decoration == kDecorationDescriptorSet) {
        sets[target] = words[position + 3];
      } else if (decoration == kDecorationBinding) {
        bindings[target] = words[position + 3];
      }
    }
    position += length;
  }
  std::set<std::pair<rex::u32, rex::u32>> result;
  for (const auto& [target, set] : sets) {
    const auto binding = bindings.find(target);
    result.insert({set, binding == bindings.end() ? UINT32_MAX : binding->second});
  }
  return result;
}

/** One OpTypeImage of a SPIR-V module. */
struct SpirvImageType {
  /** True when the sampled type is an unsigned integer of 32 bits. */
  bool is_uint_sampled = false;
  rex::u32 dim = 0;
  rex::u32 format = 0;
};

/** The image types of a SPIR-V module in the order of their declarations. */
std::vector<SpirvImageType> GetImageTypes(const std::vector<rex::u32>& words) {
  constexpr rex::u32 kOpTypeInt = 21;
  constexpr rex::u32 kOpTypeImage = 25;
  std::set<rex::u32> uint_types;
  std::vector<SpirvImageType> images;
  size_t position = 5;
  while (position < words.size()) {
    const rex::u32 length = words[position] >> 16;
    if (length == 0 || position + length > words.size()) {
      break;
    }
    const rex::u32 opcode = words[position] & 0xFFFF;
    if (opcode == kOpTypeInt && length == 4 && words[position + 2] == 32 &&
        words[position + 3] == 0) {
      uint_types.insert(words[position + 1]);
    } else if (opcode == kOpTypeImage && length >= 9) {
      images.push_back(
          {uint_types.contains(words[position + 2]), words[position + 3], words[position + 8]});
    }
    position += length;
  }
  return images;
}

constexpr rex::u32 kSpirvOpFunction = 54;
constexpr rex::u32 kSpirvOpFunctionCall = 57;
constexpr rex::u32 kSpirvOpKill = 252;
constexpr rex::u32 kSpirvOpTerminateInvocation = 4416;
constexpr rex::u32 kSpirvOpDemoteToHelperInvocation = 5380;

}  // namespace

REX_TEST_CASE("A fast vertex shader keeps every float addition and product strict",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  for (rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
    if (input.usage == rex::xenos::ShaderUsage::kNormal) {
      input.format = rex::xenos::VertexFormat::k_10_11_11;
      input.is_signed = true;
      input.swizzle = "xyz1";
    }
  }
  WriteHeaders(run, layout);

  // The fetches follow the one control flow pair.
  shader_test::Fixture fixture = MakeStageFixture(true);
  fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1},
                      {rex::xenos::ShaderUsage::kNormal, 0, 2}};
  fixture.constants = {{"g_Bones", rex::xenos::ConstantRegisterSet::kFloat, 10, 4}};
  shader_test::VtxFetchFields position;
  position.destination = 1;
  shader_test::VtxFetchFields normal;
  normal.destination = 2;
  normal.exp_adjust = 1;
  shader_test::ALU address;
  address.vector_opcode = shader_test::ALUVectorOpcode::kMaxA;
  address.vector_dest = 3;
  address.vector_mask = 0b1111;
  address.src1_register = 1;
  address.src2_register = 1;
  shader_test::ALU skinned;
  skinned.vector_opcode = shader_test::ALUVectorOpcode::kMad;
  skinned.vector_dest = 4;
  skinned.vector_mask = 0b1111;
  skinned.src1_register = 1;
  skinned.src2_register = 10;
  skinned.src2_temp = false;
  skinned.const_0_relative = true;
  skinned.const_address_register_relative = true;
  skinned.src3_register = 2;
  shader_test::ALU dot = MakeOutputInstruction(true, 4, 3);
  dot.vector_opcode = shader_test::ALUVectorOpcode::kDp4;
  shader_test::Program program;
  program.Add(
      shader_test::Exec(0, 5, shader_test::Sequence({true, true, false, false, false}), true));
  program.AddBody(position);
  program.AddBody(normal);
  program.AddBody(address);
  program.AddBody(skinned);
  program.AddBody(dot);

  const std::string text = TranslateFixture(program, fixture, layout);
  CHECK(Mentions(text, "rexVertexElement2("));
  CHECK(Mentions(text, "rexAddress(floor(vh))"));
  const ContractionCount count = CountContractions(
      CompileForEveryTarget(run, layout, "contraction_vertex", ShaderContainerType::kVertex, text));
  CHECK(count.total > 0);
  CHECK(count.open == 0);
  const DxilFloatCounts dxil =
      CountDxilFloatOperations(Disassemble(run, "contraction_vertex_dxil"));
  CHECK(dxil.sums_and_products.total > 0);
  INFO(dxil.sums_and_products.fast_lines);
  CHECK(dxil.sums_and_products.fast_lines.empty());
}

REX_TEST_CASE("A fast pixel shader has no strict float operation", "[rexglue][shadergen][dxc]") {
  using shader_test::ALUScalarOpcode;
  using shader_test::ALUVectorOpcode;
  constexpr rex::u32 kFirstResult = 2;
  constexpr rex::u32 kSum = 8;
  constexpr rex::u32 kFetched = 9;
  constexpr rex::u32 kCubeFetched = 11;
  constexpr rex::u32 kUnnormalizedFetched = 12;
  constexpr rex::u32 kFeedScale = 8;
  constexpr rex::u32 kSumScale = 9;
  const rex::u32 replicate_x =
      shader_test::ALUSwizzle(shader_test::kX, shader_test::kX, shader_test::kX, shader_test::kX);
  const auto make_vector = [](ALUVectorOpcode opcode, rex::u32 destination, rex::u32 first,
                              rex::u32 second, bool second_is_register) {
    shader_test::ALU alu;
    alu.vector_opcode = opcode;
    alu.vector_dest = destination;
    alu.vector_mask = 0b1111;
    alu.src1_register = first;
    alu.src2_register = second;
    alu.src2_temp = second_is_register;
    return alu;
  };
  const auto make_scalar = [replicate_x](ALUScalarOpcode opcode, rex::u32 source) {
    shader_test::ALU alu;
    alu.scalar_opcode = opcode;
    alu.src3_register = source;
    alu.src3_swizzle = replicate_x;
    return alu;
  };

  std::vector<shader_test::ALU> instructions;
  rex::u32 result = kFirstResult;
  for (const ALUScalarOpcode opcode :
       {ALUScalarOpcode::kRcp, ALUScalarOpcode::kRcpf, ALUScalarOpcode::kRsq,
        ALUScalarOpcode::kRsqf, ALUScalarOpcode::kLog, ALUScalarOpcode::kExp}) {
    instructions.push_back(make_vector(ALUVectorOpcode::kAdd, 1, 0, result, false));
    instructions.push_back(make_vector(ALUVectorOpcode::kMul, 1, 1, kFeedScale, false));
    shader_test::ALU scalar = make_scalar(opcode, 1);
    scalar.scalar_dest = result++;
    scalar.scalar_mask = 0b0001;
    instructions.push_back(scalar);
  }
  instructions.push_back(make_scalar(ALUScalarOpcode::kKillsGt, kFirstResult));
  instructions.push_back(
      make_vector(ALUVectorOpcode::kAdd, kSum, kFirstResult, kFirstResult + 1, true));
  for (rex::u32 next = kFirstResult + 2; next < result; ++next) {
    instructions.push_back(make_vector(ALUVectorOpcode::kAdd, kSum, kSum, next, true));
  }
  instructions.push_back(make_vector(ALUVectorOpcode::kMul, kSum, kSum, kSumScale, false));

  shader_test::Program program;
  const rex::u32 count = static_cast<rex::u32>(instructions.size());
  for (rex::u32 first = 0; first < count; first += 4) {
    program.Add(shader_test::Exec(first, std::min<rex::u32>(4, count - first), 0));
  }
  program.Add(shader_test::Exec(
      count, 6, shader_test::Sequence({true, true, true, false, false, false}), true));
  for (const shader_test::ALU& instruction : instructions) {
    program.AddBody(instruction);
  }
  shader_test::TexFetchFields fetch;
  fetch.source = kFirstResult;
  fetch.destination = kFetched;
  program.AddBody(fetch);
  shader_test::TexFetchFields cube_fetch;
  cube_fetch.constant = 1;
  cube_fetch.source = kSum;
  cube_fetch.destination = kCubeFetched;
  cube_fetch.dimension = 3;
  program.AddBody(cube_fetch);
  shader_test::TexFetchFields unnormalized_fetch;
  unnormalized_fetch.constant = 2;
  unnormalized_fetch.source = kFirstResult + 1;
  unnormalized_fetch.destination = kUnnormalizedFetched;
  unnormalized_fetch.unnormalized = true;
  program.AddBody(unnormalized_fetch);
  program.AddBody(make_vector(ALUVectorOpcode::kAdd, kSum, kSum, kCubeFetched, true));
  program.AddBody(make_vector(ALUVectorOpcode::kAdd, kSum, kSum, kUnnormalizedFetched, true));
  program.AddBody(MakeOutputInstruction(false, kSum, kFetched));

  shader_test::Fixture fixture = MakeStageFixture(false);
  fixture.interpolators = {{rex::xenos::ShaderUsage::kTexCoord, 0, 0}};
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  const std::string text = TranslateFixture(program, fixture, layout);
  for (const char* expected :
       {"rexRcp(r1.x)", "rexRcpf(r1.x)", "rexRsq(r1.x)", "rexRsqf(r1.x)", "rexLog(r1.x)",
        "rexExp(r1.x)", "discard;", "tfetch2D(", "tfetchCube(", "rexGetHostCoordinate2D("}) {
    INFO(expected);
    CHECK(Mentions(text, expected));
  }

  DxcRun run;
  WriteHeaders(run, layout);
  const ContractionCount contractions = CountContractions(
      CompileForEveryTarget(run, layout, "contraction_pixel", ShaderContainerType::kPixel, text));
  CHECK(contractions.total > 0);
  CHECK(contractions.open == contractions.total);
  const std::string listing = Disassemble(run, "contraction_pixel_dxil");
  // The zero check of a product, which compares the float bits with those of FLT_MIN.
  CHECK(Mentions(listing, "8388608"));
  const DxilFloatCounts dxil = CountDxilFloatOperations(listing);
  CHECK(dxil.sums_and_products.total > 0);
  INFO(dxil.sums_and_products.strict_lines);
  CHECK(dxil.sums_and_products.strict_lines.empty());
  CHECK(dxil.divisions_and_calls.total > 0);
  INFO(dxil.divisions_and_calls.strict_lines);
  CHECK(dxil.divisions_and_calls.strict_lines.empty());
}

REX_TEST_CASE("The reference arguments make DXC end a discarded pixel with OpKill",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  const std::string text = "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
                           "\"\n"
                           "float4 main(float4 color : COLOR0) : SV_Target0\n"
                           "{\n"
                           "\tif (color.x > 0.5)\n"
                           "\t{\n"
                           "\t\tdiscard;\n"
                           "\t}\n"
                           "\treturn color;\n"
                           "}\n";
  const std::vector<rex::u32> words =
      CompileForEveryTarget(run, layout, "discard_pixel", ShaderContainerType::kPixel, text);
  CHECK(CountInstructions(words, kSpirvOpKill) == 1);
  CHECK(CountInstructions(words, kSpirvOpDemoteToHelperInvocation) == 0);
  CHECK(CountInstructions(words, kSpirvOpTerminateInvocation) == 0);
}

REX_TEST_CASE("A pixel shader with the alpha test variants builds with and without the alpha test",
              "[rexglue][shadergen][dxc]") {
  rex::test::TempFolder work;
  const shader_test::Program program = MakeALUProgram({MakeOutputInstruction(false, 1, 2)});
  const auto build = [&](bool alpha_test, bool variants) {
    rexglue::cli::BuildInput input;
    input.targets = {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
    input.work_directory = work.path;
    input.layout = rex::xenos::MakeReferenceLayout();
    input.layout.alpha_test = alpha_test;
    input.layout.alpha_test_variants = variants;
    rexglue::cli::BuildShader shader;
    shader.hash = 0x60;
    shader.name = "0000000000000060";
    shader.type = ShaderContainerType::kPixel;
    shader.text = TranslateFixture(program, MakeStageFixture(false), input.layout);
    shader.alpha_test_variants = variants;
    input.shaders.push_back(shader);
    rexglue::cli::BuildOutput output;
    auto status = rexglue::cli::CompileShaders(input, output);
    INFO((status ? std::string() : status.error().message));
    REQUIRE(status);
    INFO((output.failures.empty() ? std::string() : output.failures[0]));
    REQUIRE(output.failures.empty());
    REQUIRE(output.shaders.size() == 1);
    return std::move(output.shaders[0]);
  };
  const auto count_discards = [](const std::vector<rex::u8>& object) {
    std::vector<rex::u32> words(object.size() / sizeof(rex::u32));
    std::memcpy(words.data(), object.data(), words.size() * sizeof(rex::u32));
    return CountInstructions(words, kSpirvOpKill) +
           CountInstructions(words, kSpirvOpTerminateInvocation) +
           CountInstructions(words, kSpirvOpDemoteToHelperInvocation);
  };

  const rexglue::cli::CompiledShader both = build(true, true);
  const rexglue::cli::CompiledShader with_test = build(true, false);
  const rexglue::cli::CompiledShader without_test = build(false, false);
  CHECK(with_test.dxil_no_alpha_test.empty());
  CHECK(with_test.spirv_no_alpha_test.empty());
  REQUIRE_FALSE(both.dxil_no_alpha_test.empty());
  REQUIRE_FALSE(both.spirv_no_alpha_test.empty());
  CHECK(both.dxil == with_test.dxil);
  CHECK(both.spirv == with_test.spirv);
  CHECK(both.dxil_no_alpha_test == without_test.dxil);
  CHECK(both.spirv_no_alpha_test == without_test.spirv);
  CHECK(both.dxil != both.dxil_no_alpha_test);
  CHECK(count_discards(both.spirv) > 0);
  CHECK(count_discards(both.spirv_no_alpha_test) == 0);
}

REX_TEST_CASE(
    "The descriptor heaps of the reference shader header use Vulkan descriptor sets 0 to 2",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  const std::string text =
      "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
      "\"\n"
      "float4 main(float4 uv : TEXCOORD0) : SV_Target0\n"
      "{\n"
      "\tconst uint index = 0;\n"
      "\tint4 texel = int4(uv);\n"
      "\treturn float4(g_ExactTexture2DDescriptorHeap[index].Load(texel.xyz) +\n"
      "\t\tg_ExactTexture3DDescriptorHeap[index].Load(texel) +\n"
      "\t\tg_ExactTextureCubeDescriptorHeap[index].Load(texel) +\n"
      "\t\tg_ExactTexture2DArrayDescriptorHeap[index].Load(texel));\n"
      "}\n";
  const std::vector<rex::u32> words =
      CompileForEveryTarget(run, layout, "heap_pixel", ShaderContainerType::kPixel, text);
  const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 1}, {1, 2}, {1, 3}, {2, 1}};
  const std::set<std::pair<rex::u32, rex::u32>> bindings = GetDescriptorBindings(words);
  for (const auto& [set, binding] : bindings) {
    UNSCOPED_INFO("set " << set << " binding " << binding);
  }
  CHECK(bindings == expected);
  ValidateModules(run, {run.folder.path / "heap_pixel.obj"});
}

REX_TEST_CASE("Every texture function of a slot that is not exact compiles to DXIL and SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  std::string body;
  struct Dimension {
    std::string_view name;
    std::string_view coordinate;
    std::string_view offset;
    std::string_view volume_filters;
    std::string_view gradients;
  };
  constexpr Dimension kDimensions[] = {
      {"1D", "uv.x", "1u", "", "rexGetHostGradients(float3(uv.x, 0.0, 0.0))"},
      {"2D", "uv.xy", "uint2(1u, 2u)", "", "rexGetHostGradients(float3(uv.xy, 0.0))"},
      {"3D", "uv.xyz", "uint3(1u, 2u, 1u)", ", uint2(3u, 3u)", "rexGetHostGradients(uv.xyz)"},
      {"Cube", "uv.xyz", "uint3(1u, 2u, 1u)", "",
       "rexGetHostCubeGradients(REX_TEXTURE_FETCH(0), uv.xyz, unnormalized, uint3(1u, 2u, 1u))"}};
  for (const Dimension& d : kDimensions) {
    body += std::format(
        "\t{{\n"
        "\t\trexGradients gradients = {4};\n"
        "\t\tfor (uint computed = 0u; computed < 2u; ++computed)\n"
        "\t\t{{\n"
        "\t\t\tresult += tfetch{0}FetchConstant(index, index, REX_TEXTURE_FETCH(0), {1}, "
        "unnormalized, "
        "{2}, "
        "uint4(3u, 3u, 3u, 7u){3}, computed != 0u, gradients, true, asuint(uv.w), 8u);\n"
        "\t\t}}\n"
        "\t\tresult += getCompTexLOD{0}(index, index, REX_TEXTURE_FETCH(0), {1}, unnormalized);\n"
        "\t\tresult += getWeights{0}(REX_TEXTURE_FETCH(0), "
        "rexGetHostWeightsCoordinate{0}(REX_TEXTURE_FETCH(0), {1}, unnormalized, {2}), false, {2}, "
        "uint4(3u, 3u, 3u, 7u){3}, false, gradients, false, 0u, 0u);\n"
        "\t}}\n",
        d.name, d.coordinate, d.offset, d.volume_filters, d.gradients);
  }
  body +=
      "\tresult += tfetchCubeFetchConstant(index, index, REX_TEXTURE_FETCH(0), uv.xyz, "
      "unnormalized, "
      "uint3(0u, 0u, 0u), uint4(3u, 3u, 3u, 7u), true, rexGetHostCubeRegisterGradients("
      "REX_TEXTURE_FETCH(0), uv.xyz, unnormalized, asuint(uv.xyz), asuint(uv.yzw)), false, 0u, "
      "0u);\n";
  // On Direct3D 12 a shader declares the shared constant buffer of the layout.
  const std::string text = "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
                           "\"\n#ifndef __spirv__\ncbuffer " + layout.shared_block_name +
                           " : register(" + layout.shared_cbuffer_register +
                           ")\n{\n\tREX_SHARED_CONSTANT_MEMBERS\n};\n#endif\n"
                           "float4 main(float4 uv : TEXCOORD0) : SV_Target0\n"
                           "{\n"
                           "\tconst uint index = 0;\n"
                           "\tbool unnormalized = uv.w > 0.5;\n"
                           "\tfloat4 result = 0.0;\n" +
                           body +
                           "\treturn result;\n"
                           "}\n";
  const std::vector<rex::u32> words =
      CompileForEveryTarget(run, layout, "host_pixel", ShaderContainerType::kPixel, text);
  const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 0}, {1, 0}, {1, 1}, {2, 0}, {3, 0}};
  const std::set<std::pair<rex::u32, rex::u32>> bindings = GetDescriptorBindings(words);
  for (const auto& [set, binding] : bindings) {
    UNSCOPED_INFO("set " << set << " binding " << binding);
  }
  CHECK(bindings == expected);
  ValidateModules(run, {run.folder.path / "host_pixel.obj"});
}

REX_TEST_CASE("Every texture function of a fast slot compiles to DXIL and SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  struct Dimension {
    std::string_view name;
    std::string_view fetch;
    std::string_view coordinate;
    std::string_view offset;
    std::string_view direction;
  };
  constexpr Dimension kDimensions[] = {
      {"1D", "", "uv.x", "1u", "float3(uv.x, 0.0, 0.0)"},
      {"2D", "", "uv.xy", "uint2(1u, 2u)", "float3(uv.xy, 0.0)"},
      {"3D", "REX_TEXTURE_FETCH(0), ", "uv.xyz", "uint3(1u, 2u, 1u)", "uv.xyz"},
      {"Cube", "", "uv.xyz", "uint3(1u, 2u, 1u)", "rexGetHostCubeDirection(uv.xyz)"}};
  std::string body;
  for (const Dimension& d : kDimensions) {
    body += std::format(
        "\tresult += tfetch{0}(index, index, {1}rexGetHostCoordinate{0}(REX_TEXTURE_FETCH(0), {2}, "
        "unnormalized, {3}));\n"
        "\tresult += tfetch{0}Bias(index, index, {1}{2}, uv.w);\n"
        "\tresult += tfetch{0}Level(index, index, {1}{2}, uv.w);\n"
        "\tresult += tfetch{0}Grad(index, index, {1}{2}, "
        "rexScaleHostGradients(rexGetHostGradients({4}), uv.w));\n",
        d.name, d.fetch, d.coordinate, d.offset, d.direction);
  }
  body +=
      "\tresult += tfetch2DPoint(index, index, uv.xy);\n"
      "\tresult += tfetch2DPointBias(index, index, uv.xy, uv.w);\n"
      "\tresult += tfetch2DPointLevel(index, index, uv.xy, uv.w);\n"
      "\tresult += tfetch2DPointGrad(index, index, uv.xy, rexGetHostGradients(uv.xyz));\n"
      "\tresult += tfetch2DLinear(index, index, uv.xy);\n"
      "\tresult += tfetch2DLinearBias(index, index, uv.xy, uv.w);\n"
      "\tresult += tfetch2DLinearLevel(index, index, uv.xy, uv.w);\n"
      "\tresult += tfetch2DLinearGrad(index, index, uv.xy, rexGetHostGradients(uv.xyz));\n";
  for (const std::string_view name : {"1D", "2D", "3D"}) {
    body += std::format(
        "\tresult += tfetch2DGrad(index, index, uv.xy, "
        "rexGetHostTexelGradients{}(REX_TEXTURE_FETCH(0), asuint(uv.xyz), asuint(uv.yzw)));\n",
        name);
  }
  // On Direct3D 12 a shader declares the shared constant buffer of the layout.
  const std::string text = "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
                           "\"\n#ifndef __spirv__\ncbuffer " + layout.shared_block_name +
                           " : register(" + layout.shared_cbuffer_register +
                           ")\n{\n\tREX_SHARED_CONSTANT_MEMBERS\n};\n#endif\n"
                           "float4 main(float4 uv : TEXCOORD0) : SV_Target0\n"
                           "{\n"
                           "\tconst uint index = 0;\n"
                           "\tbool unnormalized = uv.w > 0.5;\n"
                           "\tfloat4 result = 0.0;\n" +
                           body +
                           "\treturn result;\n"
                           "}\n";
  CompileForEveryTarget(run, layout, "fast_pixel", ShaderContainerType::kPixel, text);
  ValidateModules(run, {run.folder.path / "fast_pixel.obj"});
}

REX_TEST_CASE("A fast 2D fetch is one image sample in SPIR-V with no array heap",
              "[rexglue][shadergen][dxc]") {
  constexpr rex::u32 kSpirvOpImageSampleImplicitLod = 87;
  constexpr rex::u32 kSpirvOpImageDrefGather = 97;
  shader_test::Program program;
  shader_test::TexFetchFields fetch;
  fetch.destination = 1;
  program.AddBody(fetch);
  shader_test::ALU add;
  add.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
  add.vector_dest = 0;
  add.vector_mask = 0b1111;
  add.export_data = true;
  add.src1_register = 1;
  add.src2_register = 1;
  program.AddBody(add);
  program.Add(shader_test::Exec(0, 2, 0b0001, true));
  shader_test::Fixture fixture;
  fixture.vertex = false;
  fixture.interpolators = {{rex::xenos::ShaderUsage::kTexCoord, 0, 0}};
  fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  const std::string text = TranslateFixture(program, fixture, layout);

  DxcRun run;
  WriteHeaders(run, layout);
  const rexglue::cli::DxcOutput output = CompileForTarget(
      run, layout, "fast_fetch", ShaderContainerType::kPixel, text, ShaderTarget::kSPIRV);
  std::vector<rex::u32> words(output.object.size() / sizeof(rex::u32));
  std::memcpy(words.data(), output.object.data(), words.size() * sizeof(rex::u32));
  rex::u32 samples = 0;
  for (rex::u32 op = kSpirvOpImageSampleImplicitLod; op <= kSpirvOpImageDrefGather; ++op) {
    samples += CountInstructions(words, op);
  }
  CHECK(samples == 1);
  CHECK(CountInstructions(words, kSpirvOpImageSampleImplicitLod) == 1);
  const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 0}, {3, 0}};
  CHECK(GetDescriptorBindings(words) == expected);
  ValidateModules(run, {run.folder.path / "fast_fetch.obj"});
}

namespace {

/** Compiles a translated pixel shader with eight texture fetches, and validates a SPIR-V module. */
void CheckFetchShader(ShaderTarget target) {
  using rex::xenos::ucode::FetchOpcode;
  constexpr rex::u32 kFetchCount = 8;
  shader_test::Program program;
  for (rex::u32 i = 0; i < kFetchCount; ++i) {
    shader_test::TexFetchFields fetch;
    fetch.constant = i;
    fetch.destination = 1 + i;
    fetch.dimension = i == 7 ? 0 : 1;
    fetch.opcode = static_cast<rex::u32>(i == 6 ? FetchOpcode::kGetTextureWeights
                                                : FetchOpcode::kTextureFetch);
    fetch.register_lod = i % 2 != 0;
    fetch.register_gradients = i == 5;
    fetch.predicated = i == 4;
    program.AddBody(fetch);
  }
  for (rex::u32 i = 0; i < kFetchCount; ++i) {
    // Color 0 is the sum of the results in register 0.
    shader_test::ALU add;
    add.vector_opcode = shader_test::ALUVectorOpcode::kAdd;
    add.vector_dest = 0;
    add.vector_mask = 0b1111;
    add.export_data = i + 1 == kFetchCount;
    add.src1_register = 0;
    add.src2_register = 1 + i;
    program.AddBody(add);
  }
  program.Add(shader_test::Exec(0, 6, 0b010101010101));
  program.Add(shader_test::Exec(6, 6, 0b000000000101));
  program.Add(shader_test::Exec(12, 4, 0, true));
  shader_test::Fixture fixture;
  fixture.vertex = false;
  fixture.interpolators = {{rex::xenos::ShaderUsage::kTexCoord, 0, 0}};
  fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  const std::string text = TranslateFixture(program, fixture);
  CHECK(Mentions(text, "s7_Texture2DDescriptorIndex"));

  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  const rexglue::cli::DxcOutput output =
      CompileForTarget(run, layout, "fetch_pixel", ShaderContainerType::kPixel, text, target);
  if (target == ShaderTarget::kSPIRV) {
    std::vector<rex::u32> words(output.object.size() / sizeof(rex::u32));
    std::memcpy(words.data(), output.object.data(), words.size() * sizeof(rex::u32));
    const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 1}, {1, 2}, {1, 3}, {2, 1}};
    CHECK(GetDescriptorBindings(words) == expected);
    // The module holds the entry point and one function that every tfetch calls.
    CHECK(CountInstructions(words, kSpirvOpFunction) == 2);
    CHECK(CountInstructions(words, kSpirvOpFunctionCall) == kFetchCount - 1);
    ValidateModules(run, {run.folder.path / "fetch_pixel.obj"});
  }
}

}  // namespace

REX_TEST_CASE("A translated pixel shader with eight texture fetches compiles to DXIL",
              "[rexglue][shadergen][dxc]") {
  CheckFetchShader(ShaderTarget::kDXIL);
}

REX_TEST_CASE("A translated pixel shader with eight texture fetches compiles to valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  CheckFetchShader(ShaderTarget::kSPIRV);
}

REX_TEST_CASE(
    "A uint4 texture table compiles to a valid SPIR-V image of an unsigned sampled type and no "
    "format",
    "[rexglue][shadergen][dxc]") {
  constexpr rex::u32 kSpirvOpImageFetch = 95;
  constexpr rex::u32 kSpirvDim2D = 1;
  constexpr rex::u32 kSpirvImageFormatUnknown = 0;
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  const std::vector<rex::u32> words = CompileForEveryTarget(
      run, layout, "view_vertex", ShaderContainerType::kVertex, rex::test::kViewReadVertexShader);
  const std::vector<SpirvImageType> images = GetImageTypes(words);
  REQUIRE(images.size() == 1);
  CHECK(images[0].is_uint_sampled);
  CHECK(images[0].dim == kSpirvDim2D);
  CHECK(images[0].format == kSpirvImageFormatUnknown);
  CHECK(CountInstructions(words, kSpirvOpImageFetch) == 1);
  ValidateModules(run, {run.folder.path / "view_vertex.obj"});
}

namespace {

/**
 * Compiles a pixel shader that adds calls of the reference header to its color, and validates a
 * SPIR-V module.
 */
void CheckLevelShader(const std::string& statements, ShaderTarget target) {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  const std::string text =
      "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
      "\"\n"
      "float4 main(nointerpolation float4 a : TEXCOORD0, nointerpolation float4 b : TEXCOORD1) : "
      "SV_Target0\n"
      "{\n"
      "\tuint4 x = asuint(a);\n"
      "\tuint4 y = asuint(b);\n"
      "\trexTextureFetch fetch = rexMakeTextureFetch(x.x, x.y, x.z, x.w, y.x, y.y);\n"
      "\tuint4 gradients = rexGetGradients(x.xy, x.zw, y.xy, y.z != 0u);\n"
      "\tfloat4 color = float4(0.0, 0.0, 0.0, 0.0);\n" +
      statements +
      "\treturn color;\n"
      "}\n";
  CompileForTarget(run, layout, "level_pixel", ShaderContainerType::kPixel, text, target);
  if (target == ShaderTarget::kSPIRV) {
    ValidateModules(run, {run.folder.path / "level_pixel.obj"});
  }
}

constexpr const char* kLevelFunctions =
    "\tcolor += rexGetWeights2D(fetch, a.xy, y.x != 0u, y.w != 0u, x.zw, y, true, gradients.xz, "
    "gradients.yw, true, y.z, 0u);\n"
    "\tcolor.x += rexGetComputedLOD2D(fetch, gradients.xz, gradients.yw);\n"
    "\tcolor.y += rexGetComputedLOD3D(fetch, gradients.xzy, gradients.ywx);\n";

}  // namespace

REX_TEST_CASE("The level functions of the reference shader header compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  CheckLevelShader(kLevelFunctions, ShaderTarget::kDXIL);
  CheckLevelShader(kLevelFunctions, ShaderTarget::kSPIRV);
}

REX_TEST_CASE(
    "The quad gradients of the reference shader header compile to DXIL and valid SPIR-V with no "
    "group operation",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  const std::string text =
      "#include \"" + std::string(rex::xenos::kReferenceShaderHeaderName) +
      "\"\n"
      "float4 main(float4 iPos : SV_Position, float4 a : TEXCOORD0) : SV_Target0\n"
      "{\n"
      "\trexGradients gradients = rexGetQuadGradients(asuint(a.xyz), iPos.xy, a.w > 0.0);\n"
      "\treturn float4(asfloat(gradients.horizontal ^ gradients.vertical), 1.0);\n"
      "}\n";
  const std::vector<rex::u32> words =
      CompileForEveryTarget(run, layout, "quad_pixel", ShaderContainerType::kPixel, text);
  ValidateModules(run, {run.folder.path / "quad_pixel.obj"});

  constexpr rex::u32 kCapabilityInstruction = 17;
  constexpr rex::u32 kDerivativeControl = 51;
  constexpr rex::u32 kFirstGroupCapability = 61;
  constexpr rex::u32 kLastGroupCapability = 68;
  std::vector<rex::u32> capabilities;
  constexpr size_t kHeaderWords = 5;
  for (size_t at = kHeaderWords;
       at + 1 < words.size() && (words[at] & 0xFFFF) == kCapabilityInstruction;
       at += words[at] >> 16) {
    capabilities.push_back(words[at + 1]);
  }
  CHECK(std::ranges::find(capabilities, kDerivativeControl) != capabilities.end());
  CHECK(std::ranges::none_of(capabilities, [](rex::u32 capability) {
    return capability >= kFirstGroupCapability && capability <= kLastGroupCapability;
  }));
}

REX_TEST_CASE("Shaders with kill operations compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  WriteHeaders(run, layout);
  std::vector<fs::path> modules;
  for (const bool vertex : {true, false}) {
    shader_test::ALU vector_kill;
    vector_kill.vector_opcode = shader_test::ALUVectorOpcode::kKillGt;
    vector_kill.vector_dest = 2;
    vector_kill.vector_mask = 0b1111;
    vector_kill.src1_register = 0x80;
    vector_kill.src2_register = 1;
    shader_test::ALU scalar_kill;
    scalar_kill.scalar_opcode = shader_test::ALUScalarOpcode::kKillsOne;
    scalar_kill.scalar_dest = 3;
    scalar_kill.scalar_mask = 0b0001;
    scalar_kill.src3_register = 1;
    const std::string text = TranslateFixture(
        MakeALUProgram({vector_kill, scalar_kill, MakeOutputInstruction(vertex, 2, 3)}),
        MakeStageFixture(vertex), layout);
    CHECK(Mentions(text, "pixelKilled = true;") == !vertex);
    CHECK(Mentions(text, "discard;") == !vertex);
    const std::string name = vertex ? "kill_vertex" : "kill_pixel";
    const std::vector<rex::u32> words = CompileForEveryTarget(
        run, layout, name, vertex ? ShaderContainerType::kVertex : ShaderContainerType::kPixel,
        text);
    CHECK((CountInstructions(words, kSpirvOpKill) > 0) == !vertex);
    CHECK(CountInstructions(words, kSpirvOpDemoteToHelperInvocation) == 0);
    modules.push_back(run.folder.path / (name + ".obj"));
  }
  ValidateModules(run, modules);
}

REX_TEST_CASE("A vertex shader with 16 bit float fetches compiles to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  REQUIRE(layout.vertex_inputs.size() >= 2);
  layout.vertex_inputs[0].format = rex::xenos::VertexFormat::k_16_16_FLOAT;
  layout.vertex_inputs[0].swizzle = "xy01";
  layout.vertex_inputs[1].format = rex::xenos::VertexFormat::k_16_16_16_16_FLOAT;
  WriteHeaders(run, layout);
  shader_test::Fixture fixture;
  fixture.elements = {
      {layout.vertex_inputs[0].usage, layout.vertex_inputs[0].usage_index, 1},
      {layout.vertex_inputs[1].usage, layout.vertex_inputs[1].usage_index, 2},
  };
  shader_test::VtxFetchFields two;
  two.destination = 1;
  shader_test::VtxFetchFields four;
  four.destination = 2;
  four.exp_adjust = -3;
  shader_test::Program program;
  program.Add(shader_test::Exec(0, 3, shader_test::Sequence({true, true, false}), true));
  program.AddBody(two);
  program.AddBody(four);
  program.AddBody(MakeOutputInstruction(true, 1, 2));
  const std::string text = TranslateFixture(program, fixture, layout);
  CHECK(Mentions(text, "uint2(rexFloat16DecodeBits(input.x), rexFloat16DecodeBits(input.y))"));
  CHECK(Mentions(text, "uint4 raw = rexFloat16DecodeBits(input);"));
  CHECK_FALSE(Mentions(text, "f16tof32"));
  CompileForEveryTarget(run, layout, "half_vertex", ShaderContainerType::kVertex, text);
  ValidateModules(run, {run.folder.path / "half_vertex.obj"});
}

REX_TEST_CASE(
    "A project header that includes only the shared constants reads the fetch constant words on "
    "both targets",
    "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shared);
  rex::test::WriteText(run.folder.path / rex::xenos::kSharedConstantsShaderName, *shared);
  rex::test::WriteText(run.folder.path / "project.hlsli", R"(
#ifdef __spirv__
struct PushConstants
{
    uint64_t VertexShaderConstants;
    uint64_t PixelShaderConstants;
    uint64_t SharedConstants;
};
[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;
#endif
#include "shared_constants.hlsli"
#ifndef __spirv__
cbuffer SharedConstants : register(b2, space4)
{
    REX_SHARED_CONSTANT_MEMBERS
};
#endif
)");
  const std::string text = R"(
#include "project.hlsli"
void main(uint id : SV_VertexID, out float4 oPos : SV_Position)
{
    oPos = asfloat(uint4(REX_TEXTURE_FETCH_WORD(0, 0), REX_TEXTURE_FETCH_WORD(15, 5),
                         REX_TEXTURE_FETCH_WORD(7, 3), REX_TEXTURE_FETCH_WORD(id & 15u, 4)));
}
)";
  for (const ShaderTarget target : {ShaderTarget::kDXIL, ShaderTarget::kSPIRV}) {
    const rexglue::cli::DxcOutput output =
        run.Compile(text,
                    rexglue::cli::MakeCompileArguments(layout, target, ShaderContainerType::kVertex,
                                                       {run.folder.path}),
                    target == ShaderTarget::kDXIL ? "project_dxil" : "project_spirv");
    INFO(output.diagnostics);
    CHECK(output.ok);
    CHECK(output.object.size() > 4);
  }
}

REX_TEST_CASE("Full screen shaders of the XD3D header compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  rex::test::WriteReferenceShaderFiles(run.folder.path);
  const std::string text =
      "struct PassConstants\n"
      "{\n"
      "\tfloat4 scale;\n"
      "\tfloat depth;\n"
      "\tuint samplerIndex;\n"
      "};\n"
      "#define REX_FULLSCREEN_CONSTANTS PassConstants\n"
      "#include \"" +
      std::string(rex::xenos::kReferenceShaderXD3DName) +
      "\"\n"
      "float4 main(float2 texcoord : TEXCOORD0, float4 position : SV_Position) : SV_Target0\n"
      "{\n"
      "\tTexture2D<float4> source = g_Texture2DDescriptorHeap[g_FullscreenTextureIndexes.x];\n"
      "\tfloat4 color = source.Sample(\n"
      "\t    g_SamplerDescriptorHeap[g_FullscreenConstants.samplerIndex], texcoord);\n"
      "\tcolor.a = source.SampleCmpLevelZero(g_ComparisonSampler, texcoord, "
      "g_FullscreenConstants.depth);\n"
      "\treturn color * g_FullscreenConstants.scale;\n"
      "}\n";
  const std::vector<rex::u32> words = CompileForEveryTarget(
      run, rex::xenos::MakeXD3DLayout(), "fullscreen_pixel", ShaderContainerType::kPixel, text);
  const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 0}, {3, 0}, {4, 0}};
  CHECK(GetDescriptorBindings(words) == expected);

  const std::string vertex =
      "struct PassConstants { float4 scale; };\n"
      "#define REX_FULLSCREEN_CONSTANTS PassConstants\n"
      "#include \"" +
      std::string(rex::xenos::kReferenceShaderXD3DName) +
      "\"\n"
      "rexFullscreenOutput main(uint index : SV_VertexID)\n"
      "{\n"
      "\treturn rexFullscreenVertex(index);\n"
      "}\n";
  CompileForEveryTarget(run, rex::xenos::MakeXD3DLayout(), "fullscreen_vertex",
                        ShaderContainerType::kVertex, vertex);
  ValidateModules(
      run, {run.folder.path / "fullscreen_pixel.obj", run.folder.path / "fullscreen_vertex.obj"},
      {"--scalar-block-layout"});
}

REX_TEST_CASE("Replacement shaders of the XD3D header compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  DxcRun run;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  WriteHeaders(run, layout);
  const std::string header = "#define REX_REPLACEMENT_SHADER\n#include \"" +
                             std::string(rex::xenos::kReferenceShaderXD3DName) + "\"\n";
  const std::string pixel =
      header +
      "void main(float4 position : SV_Position, float4 texcoord : TEXCOORD0,\n"
      "          out float4 oC0 : SV_Target0)\n"
      "{\n"
      "\tTexture2D<float4> source = g_Texture2DDescriptorHeap[g_Texture2DIndexes(1)];\n"
      "\tTexture3D<float4> volume = g_Texture3DDescriptorHeap[g_Texture3DIndexes(2)];\n"
      "\tTextureCube<float4> cubeMap = g_TextureCubeDescriptorHeap[g_TextureCubeIndexes(3)];\n"
      "\tSamplerState state = g_SamplerDescriptorHeap[g_SamplerIndexes(31)];\n"
      "\tfloat4 color = source.Sample(state, texcoord.xy);\n"
      "\tcolor += volume.Sample(state, texcoord.xyz) + cubeMap.Sample(state, texcoord.xyz);\n"
      "\tuint last = BOOL_BIT(128) ? 255u : (uint)texcoord.w;\n"
      "\toC0 = color * g_PixelConstants(27) + g_PixelConstants(last) + g_VertexConstants(0);\n"
      "\trexAlphaTest(oC0.w);\n"
      "}\n";
  const std::vector<rex::u32> words =
      CompileForEveryTarget(run, layout, "replacement_pixel", ShaderContainerType::kPixel, pixel);
  const std::set<std::pair<rex::u32, rex::u32>> expected = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
  CHECK(GetDescriptorBindings(words) == expected);

  const std::string vertex =
      header +
      "struct PointSize\n"
      "{\n"
      "\t[[vk::builtin(\"PointSize\")]] float size : PSIZE;\n"
      "};\n"
      "void main([[vk::location(0)]] uint4 position : POSITION0,\n"
      "          [[vk::location(5)]] uint4 texcoord : TEXCOORD0,\n"
      "          out float4 oPos : SV_Position, out float4 oTexCoord0 : TEXCOORD0,\n"
      "          out PointSize oPointSize)\n"
      "{\n"
      "\toPos = rexDecodeVertexInput(rexVertexInputType(0), position);\n"
      "\toTexCoord0 = rexDecodeVertexInput(rexVertexInputType(5), texcoord);\n"
      "\toTexCoord0 *= g_VertexConstants(255);\n"
      "\toPointSize.size = 1.0;\n"
      "\toPos.xy = oPos.xy * g_PositionScale + g_PositionOffset * oPos.w;\n"
      "\toPos.xy += g_HalfPixelOffset * oPos.w;\n"
      "}\n";
  CompileForEveryTarget(run, layout, "replacement_vertex", ShaderContainerType::kVertex, vertex);
  ValidateModules(
      run, {run.folder.path / "replacement_pixel.obj", run.folder.path / "replacement_vertex.obj"});
}

REX_TEST_CASE("The geometry shaders of the XD3D layout compile to DXIL and valid SPIR-V",
              "[rexglue][shadergen][dxc]") {
  using rex::xenos::GeometryShaderType;
  DxcRun run;
  rex::test::WriteReferenceShaderFiles(run.folder.path);
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
  REQUIRE(shared);
  rex::test::WriteText(run.folder.path / rex::xenos::kSharedConstantsShaderName, *shared);
  std::vector<fs::path> modules;
  const std::pair<GeometryShaderType, std::string> shaders[] = {
      {GeometryShaderType::kPoint, "point"},
      {GeometryShaderType::kRectangle, "rectangle"},
      {GeometryShaderType::kClipPlane, "clip_plane"},
      {GeometryShaderType::kClipPlaneLine, "clip_plane_line"},
      {GeometryShaderType::kClipPlanePoint, "clip_plane_point"}};
  for (const auto& [type, name] : shaders) {
    const std::string text = rex::xenos::RenderGeometryShader(layout, type);
    for (const ShaderTarget target : {ShaderTarget::kDXIL, ShaderTarget::kSPIRV}) {
      const std::string file = target == ShaderTarget::kDXIL ? name + "_dxil" : name;
      const rexglue::cli::DxcOutput output =
          run.Compile(text,
                      rexglue::cli::MakeCompileArguments(
                          layout, target, ShaderContainerType::kVertex, {run.folder.path}, true),
                      file.c_str());
      INFO(file);
      INFO(output.diagnostics);
      CHECK(output.ok);
    }
    modules.push_back(run.folder.path / (name + ".obj"));
  }
  ValidateModules(run, modules, {"--scalar-block-layout"});
}
