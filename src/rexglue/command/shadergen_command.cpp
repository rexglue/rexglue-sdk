#include "shadergen_command.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <CLI/CLI.hpp>

#include "codegen/file_io.h"
#include "codegen/tool_runtime.h"
#include "shadergen/shadergen_layout.h"
#include "shadergen/shadergen_run.h"

namespace rexglue::cli {

namespace {

using rex::codegen::PathToGenericUTF8;

struct LayoutOptions {
  std::string output;
  bool force = false;
};

void Print(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
}

/** The options of the command line, whose paths are in the code page of the host, in UTF-8. */
ShaderRunOptions ToUTF8Options(ShaderRunOptions options) {
  const auto convert = [](std::string& text) {
    text = PathToGenericUTF8(std::filesystem::path(text));
  };
  convert(options.path);
  convert(options.output);
  convert(options.layout);
  convert(options.dxc_directory);
  convert(options.emit_hlsl);
  for (std::string& directory : options.include_directories) {
    convert(directory);
  }
  return options;
}

/** Runs a verb with the modules started, which reading a XEX needs. */
rex::Result<void> RunWithModules(rex::codegen::ToolApp& tools, ShaderRunMode mode,
                                 const ShaderRunOptions& options) {
  REX_TRY_VOID(tools.Start());
  return RunShadergen(mode, ToUTF8Options(options), Print);
}

}  // namespace

rex::Result<void> BuildShaderCache(const ShaderBuildJob& job, ShaderBuildReport& report) {
  ShaderRunOptions options;
  options.path = PathToGenericUTF8(job.input);
  options.output = PathToGenericUTF8(job.output);
  options.layout = PathToGenericUTF8(job.layout);
  options.has_xd3d_driver = job.has_xd3d_driver;
  for (const std::filesystem::path& directory : job.include_directories) {
    options.include_directories.push_back(PathToGenericUTF8(directory));
  }
  options.targets = job.targets;
  options.skip_metal = job.skip_metal;
  options.dxc_directory = PathToGenericUTF8(job.dxc_directory);
  return RunShadergen(ShaderRunMode::kBuild, options, Print, &report);
}

void RegisterShadergen(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending) {
  auto* shadergen =
      parent.add_subcommand("shadergen", "Inspect and translate compiled shaders")->fallthrough();
  shadergen->require_subcommand(1);

  auto info_options = std::make_shared<ShaderRunOptions>();
  auto* info =
      shadergen
          ->add_subcommand("info",
                           "Print what the compiled shaders in a file or a folder hold and what "
                           "their microcode uses")
          ->fallthrough();
  info->add_option(
          "path", info_options->path,
          "A file that holds compiled shaders, or a folder searched recursively for such files")
      ->required()
      ->check(CLI::ExistingPath);
  info->callback([info_options, &pending, tools = ctx.tools]() {
    pending = [info_options, tools]() {
      return RunWithModules(*tools, ShaderRunMode::kInfo, *info_options);
    };
  });

  auto disasm_options = std::make_shared<ShaderRunOptions>();
  auto* disasm = shadergen
                     ->add_subcommand("disasm",
                                      "Print the microcode disassembly of the compiled shaders in "
                                      "a file or a folder")
                     ->fallthrough();
  disasm
      ->add_option(
          "path", disasm_options->path,
          "A file that holds compiled shaders, or a folder searched recursively for such files")
      ->required()
      ->check(CLI::ExistingPath);
  disasm
      ->add_option(
          "--output", disasm_options->output,
          "Write the disassembly here. For a file with one shader it is one file. Otherwise it "
          "is a folder with one text file per shader named by hash")
      ->type_name("PATH");
  disasm->callback([disasm_options, &pending, tools = ctx.tools]() {
    pending = [disasm_options, tools]() {
      return RunWithModules(*tools, ShaderRunMode::kDisasm, *disasm_options);
    };
  });

  auto layout_options = std::make_shared<LayoutOptions>();
  auto* layout_command =
      shadergen
          ->add_subcommand("layout",
                           "Write a commented shader layout file that holds every key at its "
                           "reference value")
          ->fallthrough();
  layout_command
      ->add_option("--output", layout_options->output,
                   "The layout file to write. An existing file is an error without --force")
      ->required()
      ->type_name("FILE");
  layout_command->add_flag("--force", layout_options->force, "Overwrite the file if it exists");
  layout_command->callback([layout_options, &pending]() {
    pending = [layout_options]() {
      return WriteShaderBindingLayoutTemplate(layout_options->output, layout_options->force);
    };
  });

  auto hlsl_options = std::make_shared<ShaderRunOptions>();
  auto* hlsl =
      shadergen
          ->add_subcommand("hlsl", "Translate the compiled shaders in a file or a folder to HLSL")
          ->fallthrough();
  hlsl->add_option(
          "path", hlsl_options->path,
          "A file that holds compiled shaders, or a folder searched recursively for such files")
      ->required()
      ->check(CLI::ExistingPath);
  hlsl->add_option("--output", hlsl_options->output,
                   "The folder that receives one .hlsl file per shader named by hash, the files of "
                   "the shader header and shared_constants.hlsli")
      ->required()
      ->type_name("FOLDER");
  hlsl->add_option("--layout", hlsl_options->layout,
                   "A TOML file that names where the shader finds its inputs. Without it the "
                   "reference layout is used")
      ->check(CLI::ExistingFile)
      ->type_name("FILE");
  hlsl->callback([hlsl_options, &pending, tools = ctx.tools]() {
    pending = [hlsl_options, tools]() {
      return RunWithModules(*tools, ShaderRunMode::kHLSL, *hlsl_options);
    };
  });

  auto build_options = std::make_shared<ShaderRunOptions>();
  auto* build =
      shadergen
          ->add_subcommand("build",
                           "Translate the compiled shaders in a file or a folder to HLSL and "
                           "compile them with DXC or, for the metal target, Apple's Metal "
                           "compiler")
          ->fallthrough();
  build
      ->add_option(
          "path", build_options->path,
          "A file that holds compiled shaders, or a folder searched recursively for such files")
      ->required()
      ->check(CLI::ExistingPath);
  build
      ->add_option("--output", build_options->output,
                   "The folder that receives shader_cache.cpp, shader_cache_dxil.bin, "
                   "shader_cache_spirv.bin, shader_cache_metal.bin and shared_constants.h")
      ->required()
      ->type_name("FOLDER");
  build
      ->add_option("--emit-hlsl", build_options->emit_hlsl,
                   "Keep the .hlsl files, the files of the reference header and "
                   "shared_constants.hlsli in this folder")
      ->type_name("FOLDER");
  build
      ->add_option("--layout", build_options->layout,
                   "A TOML file that lists where the shader finds its inputs and how the "
                   "compilers are called. Without it the reference layout is used")
      ->check(CLI::ExistingFile)
      ->type_name("FILE");
  build
      ->add_option("--include-directory", build_options->include_directories,
                   "A folder the compilers search for #include files. Repeat the option for more "
                   "folders")
      ->type_name("DIR");
  build
      ->add_option("--target", build_options->targets,
                   "A target to compile for: dxil, spirv or metal. Repeat the option for more "
                   "targets. Without it dxil and spirv are built. The metal target needs macOS "
                   "with the Metal compiler of Xcode")
      ->type_name("TARGET");
  build
      ->add_option("--dxc-directory", build_options->dxc_directory,
                   "The folder searched first for the dxc executable")
      ->type_name("DIR");
  build->callback([build_options, &pending, tools = ctx.tools]() {
    pending = [build_options, tools]() {
      return RunWithModules(*tools, ShaderRunMode::kBuild, *build_options);
    };
  });
}

}  // namespace rexglue::cli
