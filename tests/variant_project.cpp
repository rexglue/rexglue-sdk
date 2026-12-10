#include "variant_project.h"

#include "object_app.h"
#include "rex_test.h"
#include "codegen/tool_runtime.h"

#include <array>
#include <format>
#include <fstream>
#include <vector>

#include "codegen/manifest.h"
#include "codegen/project_recompiler.h"
#include <rex/filesystem/xex.h>
#include <rex/logging/logger.h>

#include "base/xex_builder.h"
#include "code_image.h"
#include "rexglue/log_categories.h"
#include "temp_folder.h"
#include "test_memory.h"

namespace rex::test {

namespace {

constexpr u32 kBlr = 0x4E800020;

constexpr u32 LoadR3(u32 value) {
  return 0x38600000 | value;
}

constexpr u32 kAddR3R3R4 = 0x7C632214;

constexpr u32 AddImmediateR3(u32 value) {
  return 0x38630000 | value;
}

void WriteImage(const std::filesystem::path& path, u32 base, u8 digest_byte,
                const std::vector<u32>& words) {
  std::vector<PDataEntry> pdata;
  for (u32 index = 0; index < words.size(); index += 2) {
    pdata.push_back({base + kCodeImageCodeOffset + index * 4, 2});
  }
  XEXSpec spec;
  spec.load_address = base;
  spec.entry_point = base + kCodeImageCodeOffset;
  spec.page_size_4kb = false;
  spec.image = BuildCodeImage(words, pdata, {}, base);
  spec.section_digest.fill(digest_byte);
  const auto file = BuildXEX(spec);
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

}  // namespace

Result<void> GenerateVariantProject(const std::filesystem::path& folder,
                                    std::string_view global_toml, std::string_view asia_toml,
                                    std::string_view project_toml, bool with_asia) {
  std::filesystem::create_directories(folder);
  WriteImage(folder / "global.xex", kGlobalImageBase, kGlobalDigestByte,
             {LoadR3(0), kBlr, LoadR3(1), kBlr, kAddR3R3R4, kBlr});
  WriteImage(folder / "asia.xex", kAsiaImageBase, kAsiaDigestByte,
             {LoadR3(0), kBlr, LoadR3(9), kBlr, LoadR3(1), kBlr, AddImmediateR3(6), kBlr});
  const auto name_function = [](u32 address, std::string_view name) {
    return std::format("[functions.0x{:08X}]\nname = \"{}\"\n", address, name);
  };
  std::ofstream(folder / "global.toml")
      << name_function(GlobalAddress(2), "alpha") << name_function(GlobalAddress(4), "beta")
      << std::format("[addresses]\nkCounterAddress = 0x{:08X}\nkStepAddress = 0x{:08X}\n",
                     kGlobalCounterAddress, GlobalAddress(3))
      << global_toml;
  std::ofstream(folder / "asia.toml")
      << name_function(AsiaAddress(2), "extra") << name_function(AsiaAddress(4), "alpha")
      << name_function(AsiaAddress(6), "beta")
      << std::format("[addresses]\nkCounterAddress = 0x{:08X}\nkStepAddress = 0x{:08X}\n",
                     kAsiaCounterAddress, AsiaAddress(5))
      << asia_toml;
  const auto manifest_path = folder / "demo_manifest.toml";
  std::ofstream(manifest_path) << "out_directory_path = \"generated\"\n[project]\nname = \"demo\"\n"
                               << project_toml << R"([variant.global.entrypoint]
file_path = "global.xex"
includes = ["global.toml"]
)"
                               << (with_asia ? R"([variant.asia.entrypoint]
file_path = "asia.xex"
includes = ["asia.toml"]
)"
                                             : "");
  const auto manifest = codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    return Err<void>(ErrorCategory::kConfig, "the manifest did not load");
  }

  ReleaseTestMemory();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  codegen::ProjectRecompiler recompiler(*manifest);
  TempFolder tool_root("rex_recompiler_tool_");
  ObjectApp<codegen::ToolApp> tools("recompiler_test", tool_root.path);
  codegen::ProjectRecompilerOptions options;
  options.tools = &tools;
  options.force = true;
  auto result = recompiler.Run(options);
  logger.RemoveCategories(rexglue::kLogCategories);
  return result;
}

}  // namespace rex::test
