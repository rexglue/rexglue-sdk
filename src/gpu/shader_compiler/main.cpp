/**
 * @file        gpu/shader_compiler/main.cpp
 * @brief       Compiles a shader for Vulkan to a header with the SPIR-V words.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <SPIRV/GlslangToSpv.h>
#include <StandAlone/DirStackFileIncluder.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

namespace {

constexpr char kPrologue[] =
    "#version 460\n"
    "#extension GL_GOOGLE_include_directive : require\n"
    "#extension GL_EXT_samplerless_texture_functions : require\n"
    "#define XESL_LANGUAGE_GLSL 1\n";

bool GetStage(const std::string& name, EShLanguage& stage_out) {
  if (name == "vs") {
    stage_out = EShLangVertex;
  } else if (name == "ps") {
    stage_out = EShLangFragment;
  } else if (name == "cs") {
    stage_out = EShLangCompute;
  } else {
    return false;
  }
  return true;
}

void PrintLog(const char* log) {
  if (log != nullptr && log[0] != '\0') {
    std::fprintf(stderr, "%s\n", log);
  }
}

bool Compile(EShLanguage stage, const char* path, std::vector<std::uint32_t>& words_out) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    std::fprintf(stderr, "%s: the file could not be read\n", path);
    return false;
  }
  const std::string source{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  const char* const texts[] = {kPrologue, source.c_str()};
  const char* const names[] = {"prologue", path};

  glslang::TShader shader(stage);
  shader.setStringsWithLengthsAndNames(texts, nullptr, names, 2);
  shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
  shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
  shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);

  const auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
  DirStackFileIncluder includer;
  const bool is_parsed = shader.parse(GetDefaultResources(), 110, false, messages, includer);
  PrintLog(shader.getInfoLog());
  if (!is_parsed) {
    return false;
  }

  glslang::TProgram program;
  program.addShader(&shader);
  const bool is_linked = program.link(messages) && program.mapIO();
  PrintLog(program.getInfoLog());
  if (!is_linked) {
    return false;
  }

  spv::SpvBuildLogger logger;
  glslang::SpvOptions options;
  options.disableOptimizer = true;
  glslang::GlslangToSpv(*program.getIntermediate(stage), words_out, &logger, &options);
  PrintLog(logger.getAllMessages().c_str());
  return !words_out.empty();
}

bool WriteHeader(const char* path, const char* array, const std::vector<std::uint32_t>& words) {
  std::ofstream file(path, std::ios::binary);
  file << "#include <rex/types.h>\n\nconst u32 " << array << "[] = {";
  for (std::size_t i = 0; i < words.size(); ++i) {
    char word[16];
    std::snprintf(word, sizeof(word), "0x%08X,", static_cast<unsigned>(words[i]));
    file << (i % 8 == 0 ? "\n    " : " ") << word;
  }
  file << "\n};\n";
  file.close();
  if (!file) {
    std::fprintf(stderr, "%s: the file could not be written\n", path);
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  EShLanguage stage;
  if (argc != 5 || !GetStage(argv[1], stage)) {
    std::fprintf(stderr, "usage: shader_compiler <vs|ps|cs> <source> <header> <array>\n");
    return 1;
  }
  glslang::InitializeProcess();
  std::vector<std::uint32_t> words;
  const bool is_written = Compile(stage, argv[2], words) && WriteHeader(argv[3], argv[4], words);
  glslang::FinalizeProcess();
  return is_written ? 0 : 1;
}
