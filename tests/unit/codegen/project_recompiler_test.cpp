/**
 * @file        tests/unit/codegen/project_recompiler_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "object_app.h"
#include "rex_test.h"
#include "temp_folder.h"
#include "codegen/tool_runtime.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/manifest.h"
#include "codegen/project_recompiler.h"
#include <rex/filesystem/xex.h>
#include <rex/kernel/shim.h>
#include <rex/platform/file.h>
#include <rex/logging/logger.h>
#include <rex/logging/log_category.h>

#include "base/xex_builder.h"
#include "code_image.h"
#include "gdfx_image.h"
#include "pe/pe_image.h"
#include "rexglue/log_categories.h"
#include "test_memory.h"

namespace fs = std::filesystem;

namespace {

constexpr u32 kEntryBase = 0x82000000;
constexpr u32 kDLLBase = 0x8E000000;
constexpr u32 kSecondDLLBase = 0x8F000000;
constexpr u32 kImageSize = 0x10000;
constexpr u32 kCodeOffset = 0x1000;
constexpr u32 kPDataOffset = 0x2000;
constexpr u32 kFunctionWords = 2;
constexpr u32 kLoadFirst = 0x38600111;
constexpr u32 kLoadSecond = 0x38600222;
constexpr u32 kReturn = 0x4E800020;

std::vector<u8> BuildImage(u32 base, u32 immediate_instruction) {
  std::vector<u8> image(kImageSize, 0);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
  dos->e_magic = IMAGE_DOS_SIGNATURE;
  dos->e_cblp = 0x90;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image.data() + 0x80);
  nt->Signature = IMAGE_NT_SIGNATURE;
  nt->FileHeader.Machine = IMAGE_FILE_MACHINE_POWERPCBE;
  nt->FileHeader.NumberOfSections = 2;
  nt->FileHeader.SizeOfOptionalHeader = IMAGE_SIZEOF_NT_OPTIONAL_HEADER;
  nt->FileHeader.Characteristics = IMAGE_FILE_32BIT_MACHINE;
  nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
  nt->OptionalHeader.Subsystem = IMAGE_SUBSYSTEM_XBOX;
  nt->OptionalHeader.SizeOfHeaders = kCodeOffset;
  nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress = kPDataOffset;
  nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size = 8;
  auto* section = reinterpret_cast<IMAGE_SECTION_HEADER*>(image.data() + 0x80 + 24 +
                                                          IMAGE_SIZEOF_NT_OPTIONAL_HEADER);
  std::memcpy(section->Name, ".text", 5);
  section->VirtualAddress = kCodeOffset;
  section->Misc.VirtualSize = 0x200;
  section->Characteristics = rex::filesystem::kPESectionMemoryExecute;
  auto* pdata = section + 1;
  std::memcpy(pdata->Name, ".pdata", 6);
  pdata->VirtualAddress = kPDataOffset;
  pdata->Misc.VirtualSize = 0x100;
  rex::test::PutBE32(image, kPDataOffset, base + kCodeOffset);
  rex::test::PutBE32(image, kPDataOffset + 4, (kFunctionWords << 8) | (1u << 30));
  rex::test::PutBE32(image, kCodeOffset, immediate_instruction);
  rex::test::PutBE32(image, kCodeOffset + 4, kReturn);
  rex::test::PutBE32(image, kCodeOffset + 8, immediate_instruction);
  rex::test::PutBE32(image, kCodeOffset + 12, kReturn);
  return image;
}

std::vector<u8> BuildImageFile(u32 base, u32 immediate_instruction) {
  rex::test::XEXSpec spec;
  spec.load_address = base;
  spec.entry_point = base + kCodeOffset;
  spec.page_size_4kb = false;
  spec.image = BuildImage(base, immediate_instruction);
  return rex::test::BuildXEX(spec);
}

void WriteImage(const fs::path& path, u32 base, u32 immediate_instruction) {
  const auto file = BuildImageFile(base, immediate_instruction);
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

std::string ReadTree(const fs::path& root) {
  std::string text;
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const auto extension = entry.path().extension();
    if (extension != ".cpp" && extension != ".h") {
      continue;
    }
    std::ifstream in(entry.path(), std::ios::binary);
    text.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  return text;
}

rex::Result<void> RunProject(const rex::test::TempFolder& folder, u32 entry_base, u32 first_base,
                             u32 second_base, std::string_view shared_text = {},
                             std::string_view extra_text = {},
                             std::vector<std::string> targets = {},
                             std::string_view first_module_text = {}, bool from_disc_image = false,
                             bool has_xd3d_driver = false) {
  if (from_disc_image) {
    const auto disc = rex::test::BuildGDFXImage({
        {"entry.xex", BuildImageFile(entry_base, kLoadFirst)},
        {"a.xex", BuildImageFile(first_base, kLoadFirst)},
        {"b.xex", BuildImageFile(second_base, kLoadSecond)},
    });
    REQUIRE(rex::platform::WriteHostFile(folder.path / "game.iso", disc));
  } else {
    WriteImage(folder.path / "entry.xex", entry_base, kLoadFirst);
    WriteImage(folder.path / "a.xex", first_base, kLoadFirst);
    WriteImage(folder.path / "b.xex", second_base, kLoadSecond);
  }
  const auto manifest_path = folder.path / "demo_manifest.toml";
  std::ofstream(manifest_path) << shared_text << R"(
[project]
name = "demo"
)" << (from_disc_image ? "game_root = \"game.iso\"\n" : "")
                               << R"([entrypoint]
file_path = "entry.xex"
out_directory_path = "generated/entry"
[[modules]]
file_path = "a.xex"
guest_path = "a.xex"
out_directory_path = "generated/a"
)" << first_module_text << R"(
[[modules]]
file_path = "b.xex"
guest_path = "b.xex"
out_directory_path = "generated/b"
)" << extra_text;
  const auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    return rex::Err<void>(rex::ErrorCategory::kConfig, "the manifest did not load");
  }

  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::codegen::ProjectRecompiler recompiler(*manifest);
  rex::test::TempFolder tool_root("rex_recompiler_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("recompiler_test", tool_root.path);
  rex::codegen::ProjectRecompilerOptions options;
  options.tools = &tools;
  options.force = true;
  options.targets = std::move(targets);
  options.has_xd3d_driver = has_xd3d_driver;
  auto result = recompiler.Run(options);
  logger.RemoveCategories(rexglue::kLogCategories);
  return result;
}

constexpr std::string_view kShadersSection = R"([shaders]
input = "shaders"
out_directory_path = "generated/shaders"
)";

/** A [shim] table of the entrypoint with 0 for each XD3D function but the ones left out. */
std::string XD3DShimTable(std::initializer_list<std::string_view> left_out = {}) {
  std::string text = "[entrypoint.shim]\n";
  for (const auto& entry : rex::kernel::shim::kRegistry) {
    if (entry.group == rex::kernel::shim::Group::kXD3D &&
        !std::ranges::contains(left_out, entry.name)) {
      text += std::format("{} = 0\n", entry.name);
    }
  }
  return text;
}

constexpr std::string_view kXD3DOffsets = R"([entrypoint.xd3d]
constants_offset = 0x480
registers_offset = 0x2880
dirty_masks_offset = 0x0
)";

rex::Result<void> RunXD3DProject(const rex::test::TempFolder& folder,
                                 const std::string& extra_text) {
  return RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, {}, extra_text, {}, {}, false,
                    true);
}

}  // namespace

REX_TEST_CASE("Codegen with the XD3D driver accepts an address or 0 for each required function",
              "[codegen][project][xd3d]") {
  rex::test::TempFolder folder;
  const auto result = RunXD3DProject(
      folder, XD3DShimTable() + std::string(kXD3DOffsets) + std::string(kShadersSection));
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
}

REX_TEST_CASE("Codegen with the XD3D driver names every missing function in one error",
              "[codegen][project][xd3d]") {
  rex::test::TempFolder folder;
  const auto result =
      RunXD3DProject(folder, XD3DShimTable({"D3DDevice_Swap", "D3DDevice_Clear"}) +
                                 std::string(kXD3DOffsets) + std::string(kShadersSection));
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("D3DDevice_Swap, D3DDevice_Clear") != std::string::npos);
}

REX_TEST_CASE("A shim table of a DLL module does not count for the XD3D driver",
              "[codegen][project][xd3d]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(
      folder, kEntryBase, kDLLBase, kSecondDLLBase, {},
      XD3DShimTable({"D3DDevice_Swap"}) + std::string(kXD3DOffsets) + std::string(kShadersSection),
      {}, "[modules.shim]\nD3DDevice_Swap = 0\n", false, true);
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("D3DDevice_Swap") != std::string::npos);
}

REX_TEST_CASE("Codegen with the XD3D driver names the missing device offsets",
              "[codegen][project][xd3d]") {
  rex::test::TempFolder folder;
  const auto result = RunXD3DProject(folder, XD3DShimTable() + std::string(kShadersSection));
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("constants_offset, registers_offset, dirty_masks_offset") !=
        std::string::npos);
}

REX_TEST_CASE("Codegen with the XD3D driver requires a shaders section",
              "[codegen][project][xd3d]") {
  rex::test::TempFolder folder;
  const auto result = RunXD3DProject(folder, XD3DShimTable() + std::string(kXD3DOffsets));
  REQUIRE_FALSE(result);
  CHECK(result.error().message == "the driver rexgpu-xd3d requires a [shaders] section");
}

REX_TEST_CASE("Code generation reads each DLL module from its own bytes at a shared base",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kDLLBase);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);

  const std::string first = ReadTree(folder.path / "generated" / "a");
  const std::string second = ReadTree(folder.path / "generated" / "b");
  CHECK(first.find("r3.s64 = 273;") != std::string::npos);
  CHECK(first.find("r3.s64 = 546;") == std::string::npos);
  CHECK(second.find("r3.s64 = 546;") != std::string::npos);
  CHECK(second.find("r3.s64 = 273;") == std::string::npos);
}

REX_TEST_CASE("Code generation reads every binary from a disc image game root",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  REQUIRE(RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, {}, {}, {}, {}, true));
  CHECK_FALSE(fs::exists(folder.path / "entry.xex"));
  CHECK(fs::exists(folder.path / "generated" / "entry"));
  CHECK(fs::exists(folder.path / "generated" / "a"));
  CHECK(fs::exists(folder.path / "generated" / "b"));
}

REX_TEST_CASE("A targeted run reads an untargeted binary from a disc image game root",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  REQUIRE(RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, {}, {}, {"a"}, {}, true));
  CHECK(fs::exists(folder.path / "generated" / "a"));
  CHECK_FALSE(fs::exists(folder.path / "generated" / "b"));
}

REX_TEST_CASE("Code generation refuses a DLL module whose image overlaps the entrypoint",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kEntryBase, kDLLBase);
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("Failed to load DLL module") != std::string::npos);
}

REX_TEST_CASE("Code generation defines a stub for an import from another user module",
              "[codegen][project]") {
  constexpr u32 kUserThunk = kEntryBase + 0x1100;
  constexpr u32 kKernelThunk = kEntryBase + 0x1110;
  rex::test::TempFolder folder;
  rex::test::XEXSpec spec;
  spec.load_address = kEntryBase;
  spec.entry_point = kEntryBase + kCodeOffset;
  spec.page_size_4kb = false;
  spec.image = BuildImage(kEntryBase, kLoadFirst);
  rex::test::PutBE32(spec.image, 0x1100, (1u << 24) | 7);
  rex::test::PutBE32(spec.image, 0x1110, (1u << 24) | 0x7FFE);
  spec.imports.push_back({"liba.dll", {kUserThunk}, 0});
  spec.imports.push_back({"xboxkrnl.exe", {kKernelThunk}, 0});
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream(folder.path / "entry.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
  const auto manifest_path = folder.path / "demo_manifest.toml";
  std::ofstream(manifest_path) << R"([project]
name = "demo"
[entrypoint]
file_path = "entry.xex"
out_directory_path = "generated/entry"
)";
  const auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }

  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::codegen::ProjectRecompiler recompiler(*manifest);
  rex::test::TempFolder tool_root("rex_recompiler_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("recompiler_test", tool_root.path);
  rex::codegen::ProjectRecompilerOptions options;
  options.tools = &tools;
  options.force = true;
  const auto result = recompiler.Run(options);
  logger.RemoveCategories(rexglue::kLogCategories);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);

  const std::string registration = ReadTree(folder.path / "generated" / "entry");
  CHECK(registration.find("DEFINE_REX_FUNC(sub_82001100)") != std::string::npos);
  CHECK(registration.find("ModuleImport target{\"liba\", 7}") != std::string::npos);
  CHECK(registration.find("SetFunction(0x82001100, sub_82001100)") != std::string::npos);
  CHECK(registration.find("DEFINE_REX_FUNC(sub_82001110)") == std::string::npos);
  CHECK(registration.find("ModuleImport target{\"xboxkrnl\"") == std::string::npos);
}

REX_TEST_CASE("A top level mid function hook reaches the entrypoint", "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([[midasm_hook]]
address = 0x82001000
name = "shared_hook"
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("shared_hook") != std::string::npos);
}

REX_TEST_CASE("A shared address goes to the binary whose image contains it", "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([[midasm_hook]]
address = 0x8F001000
name = "second_hook"
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "b").find("second_hook") != std::string::npos);
  CHECK(ReadTree(folder.path / "generated" / "a").find("second_hook") == std::string::npos);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("second_hook") == std::string::npos);
}

REX_TEST_CASE("A binary's own value overrides the shared one", "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([[midasm_hook]]
address = 0x82001000
name = "shared_hook"
)",
                                 R"([[entrypoint.midasm_hook]]
address = 0x82001000
name = "own_hook"
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const std::string tree = ReadTree(folder.path / "generated" / "entry");
  CHECK(tree.find("own_hook") != std::string::npos);
  CHECK(tree.find("shared_hook") == std::string::npos);
}

REX_TEST_CASE("A shared address inside no image fails and names the address",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([[midasm_hook]]
address = 0x90001000
name = "lost_hook"
)");
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("0x90001000") != std::string::npos);
  CHECK(result.error().message.find("[[midasm_hook]]") != std::string::npos);
}

REX_TEST_CASE("A top level includes file loads into the shared layer", "[codegen][project]") {
  rex::test::TempFolder folder;
  std::ofstream(folder.path / "shared.toml") << R"([[midasm_hook]]
address = 0x82001000
name = "included_hook"
)";
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"(includes = ["shared.toml"]
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("included_hook") != std::string::npos);
}

REX_TEST_CASE("A per binary mid function hook works without a shared layer", "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, {},
                                 R"([[entrypoint.midasm_hook]]
address = 0x82001000
name = "own_hook"
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("own_hook") != std::string::npos);
}

REX_TEST_CASE("A top level functions table reaches only the binary that contains the address",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([functions]
0x8F001008 = { name = "second_fn", size = 8 }
)");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "b").find("DEFINE_REX_FUNC(second_fn)") !=
        std::string::npos);
  CHECK(ReadTree(folder.path / "generated" / "a").find("second_fn") == std::string::npos);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("second_fn") == std::string::npos);
}

REX_TEST_CASE("A targeted run rejects a shared address inside no image", "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([functions]
0x90001008 = { name = "lost_fn", size = 8 }
)",
                                 {}, {"a"});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("0x90001008") != std::string::npos);
}

REX_TEST_CASE("A targeted run accepts a shared address inside an untargeted binary",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 R"([functions]
0x8F001008 = { name = "second_fn", size = 8 }
)",
                                 {}, {"a"});
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK_FALSE(fs::exists(folder.path / "generated" / "b"));
}

REX_TEST_CASE("Code generation resolves a DLL import against a module in another directory",
              "[codegen][project]") {
  constexpr u32 kExportTable = 0x3000;
  constexpr u32 kThunk = 0x1100;
  rex::test::TempFolder folder;
  WriteImage(folder.path / "entry.xex", kEntryBase, kLoadFirst);

  rex::test::XEXSpec exporter;
  exporter.load_address = kDLLBase;
  exporter.entry_point = kDLLBase + kCodeOffset;
  exporter.page_size_4kb = false;
  exporter.image = BuildImage(kDLLBase, kLoadFirst);
  exporter.export_table = kDLLBase + kExportTable;
  rex::test::PutBE32(exporter.image, kExportTable + 32, kDLLBase >> 16);
  rex::test::PutBE32(exporter.image, kExportTable + 36, 1);
  rex::test::PutBE32(exporter.image, kExportTable + 40, 1);
  rex::test::PutBE32(exporter.image, kExportTable + 44, kCodeOffset);
  const auto exporter_file = rex::test::BuildXEX(exporter);
  std::ofstream(folder.path / "Exporter.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(exporter_file.data()),
             static_cast<std::streamsize>(exporter_file.size()));

  rex::test::XEXSpec importer;
  importer.load_address = kSecondDLLBase;
  importer.entry_point = kSecondDLLBase + kCodeOffset;
  importer.page_size_4kb = false;
  importer.image = BuildImage(kSecondDLLBase, kLoadSecond);
  rex::test::PutBE32(importer.image, kThunk, (1u << 24) | 1);
  importer.imports.push_back({"exporter.xex", {kSecondDLLBase + kThunk}, 0});
  const auto importer_file = rex::test::BuildXEX(importer);
  fs::create_directories(folder.path / "sub");
  std::ofstream(folder.path / "sub" / "importer.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(importer_file.data()),
             static_cast<std::streamsize>(importer_file.size()));

  const auto manifest_path = folder.path / "demo_manifest.toml";
  std::ofstream(manifest_path) << R"([project]
name = "demo"
[entrypoint]
file_path = "entry.xex"
out_directory_path = "generated/entry"
[[modules]]
file_path = "sub/importer.xex"
guest_path = "sub/importer.xex"
out_directory_path = "generated/importer"
[[modules]]
file_path = "Exporter.xex"
guest_path = "Exporter.xex"
out_directory_path = "generated/exporter"
)";
  const auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }

  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::codegen::ProjectRecompiler recompiler(*manifest);
  rex::test::TempFolder tool_root("rex_recompiler_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("recompiler_test", tool_root.path);
  rex::codegen::ProjectRecompilerOptions options;
  options.tools = &tools;
  options.force = true;
  const auto result = recompiler.Run(options);
  logger.RemoveCategories(rexglue::kLogCategories);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
}

REX_TEST_CASE("A DLL module with its own project name includes its own precompiled header",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  REQUIRE(RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, {}, {}, {},
                     "project_name = \"alpha\"\n"));
  std::ifstream in(folder.path / "generated" / "entry" / "dll_targets.cmake");
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(text.find("/generated/a/alpha_pch.h") != std::string::npos);
  CHECK(text.find("/generated/b/demo_pch.h") != std::string::npos);
  CHECK(text.find("/generated/a/demo_pch.h") == std::string::npos);
}

REX_TEST_CASE("A relative template_dir resolves against the manifest folder",
              "[codegen][project]") {
  rex::test::TempFolder folder;
  fs::create_directories(folder.path / "tpl" / "codegen");
  std::ofstream(folder.path / "tpl" / "codegen" / "pch_h.inja") << "// override marker\n";
  rex::test::TempFolder elsewhere;
  const fs::path previous = fs::current_path();
  fs::current_path(elsewhere.path);
  const auto result =
      RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, "template_dir = \"tpl\"\n");
  fs::current_path(previous);
  REQUIRE(result);
  CHECK(ReadTree(folder.path / "generated" / "entry").find("override marker") != std::string::npos);
}

namespace {

constexpr u32 kBlr = 0x4E800020;
constexpr u32 kMflrR0 = 0x7C0802A6;
constexpr u32 kLiR3One = 0x38600001;
constexpr u32 kLiR3Zero = 0x38600000;
constexpr u32 kMtctrR11 = 0x7D6903A6;
constexpr u32 kBctr = 0x4E800420;
constexpr u32 kImportFunctionRecord = 1u << 24;
constexpr u32 kKeDelayExecutionThread = 0x5A;
constexpr u32 kOwnerWords = 4;
constexpr u32 kImportCallIndex = 1;
constexpr u32 kGuestCallIndex = 2;
constexpr u32 kCalleeIndex = 4;
constexpr u32 kThunkIndex = 6;

constexpr u32 Address(u32 index) {
  return rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset + index * 4;
}

constexpr u32 BranchLink(u32 from_index, u32 to_index) {
  return 0x48000001 |
         ((static_cast<rex::i32>(to_index) - static_cast<rex::i32>(from_index)) * 4 & 0x03FFFFFC);
}

/** Writes an executable with a kernel import and a callee, whose section digest is all digest. */
void WriteVariantImage(const fs::path& path, u8 digest) {
  const std::vector<u32> words = {kMflrR0,
                                  BranchLink(kImportCallIndex, kThunkIndex),
                                  BranchLink(kGuestCallIndex, kCalleeIndex),
                                  kBlr,
                                  kLiR3One,
                                  kBlr,
                                  kImportFunctionRecord | kKeDelayExecutionThread,
                                  kLiR3Zero,
                                  kMtctrR11,
                                  kBctr};
  const rex::test::PDataEntry pdata[] = {{Address(0), kOwnerWords}, {Address(kCalleeIndex), 2}};
  rex::test::XEXSpec spec;
  spec.load_address = rex::test::kCodeImageBase;
  spec.entry_point = Address(0);
  spec.page_size_4kb = false;
  spec.image = rex::test::BuildCodeImage(words, pdata);
  spec.imports = {rex::test::XEXImportSpec{"xboxkrnl.exe", {Address(kThunkIndex)}, 0}};
  spec.section_digest.fill(digest);
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

/** Writes two variants and the manifest, and returns the result of the run. */
rex::Result<void> RunVariantProject(const rex::test::TempFolder& folder, u8 global_digest,
                                    u8 asia_digest, std::string_view global_include,
                                    std::string_view asia_include) {
  WriteVariantImage(folder.path / "global.xex", global_digest);
  WriteVariantImage(folder.path / "asia.xex", asia_digest);
  std::ofstream(folder.path / "global.toml") << global_include;
  std::ofstream(folder.path / "asia.toml") << asia_include;
  const auto manifest_path = folder.path / "demo_manifest.toml";
  std::ofstream(manifest_path) << R"(out_directory_path = "generated"
[project]
name = "demo"
[variant.global.entrypoint]
file_path = "global.xex"
includes = ["global.toml"]
[variant.asia.entrypoint]
file_path = "asia.xex"
includes = ["asia.toml"]
)";
  const auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    return rex::Err<void>(rex::ErrorCategory::kConfig, "the manifest did not load");
  }

  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::codegen::ProjectRecompiler recompiler(*manifest);
  rex::test::TempFolder tool_root("rex_recompiler_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("recompiler_test", tool_root.path);
  rex::codegen::ProjectRecompilerOptions options;
  options.tools = &tools;
  options.force = true;
  auto result = recompiler.Run(options);
  logger.RemoveCategories(rexglue::kLogCategories);
  return result;
}

std::string ReadFileText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

REX_TEST_CASE(
    "A manifest with two variants writes a tree per variant with the variant in every defined name",
    "[codegen]") {
  rex::test::TempFolder folder;
  const std::string named = std::format("[functions.0x{:08X}]\nname = \"alpha\"\n", Address(4));
  const auto result = RunVariantProject(folder, 0x11, 0x22, named, named);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const fs::path out = folder.path / "generated";
  for (const char* variant : {"global", "asia"}) {
    const std::string tree = ReadTree(out / variant);
    CHECK(tree.find(std::format("DEFINE_REX_FUNC({}_xstart)", variant)) != std::string::npos);
    CHECK(tree.find(std::format("DEFINE_REX_FUNC({}_alpha)", variant)) != std::string::npos);
    CHECK(tree.find("DEFINE_REX_FUNC(xstart)") == std::string::npos);
    CHECK(tree.find("DEFINE_REX_FUNC(alpha)") == std::string::npos);
    CHECK(tree.find(std::format("const rex::ppc::PPCImage {}_kPPCImageConfig = {{", variant)) !=
          std::string::npos);
    CHECK(tree.find(std::format("{}_kPPCFuncMappings[] = {{", variant)) != std::string::npos);
    CHECK(tree.find(std::format("{}_kPPCCallUsage[] = {{", variant)) != std::string::npos);
    CHECK(tree.find(std::format("RecompiledModule& {}_GetRecompiledModule()", variant)) !=
          std::string::npos);
    CHECK(tree.find(std::format("RecompiledModule module(\"demo-{}\", {}_kPPCImageConfig)", variant,
                                variant)) != std::string::npos);
    CHECK(tree.find(std::format(".variant = \"{}\",", variant)) != std::string::npos);
    CHECK(tree.find(std::format("void demo_{}_RegisterFunctions(", variant)) != std::string::npos);
    CHECK(tree.find("#define REX_IMAGE_BASE 0x82000000ull") != std::string::npos);
    CHECK(fs::exists(out / variant / "demo_image.h"));
    CHECK(fs::exists(out / variant / "demo_recomp.0.cpp"));
  }
  CHECK_FALSE(fs::exists(out / "demo_recomp.0.cpp"));
  const std::string pch = ReadFileText(out / "demo_pch.h");
  CHECK(pch.find("REX_IMAGE_BASE") == std::string::npos);
  CHECK(pch.find("kPPCImageConfig") == std::string::npos);
  CHECK(ReadFileText(out / "rex_variants.h").find("#define REX_VARIANT_COUNT 2") !=
        std::string::npos);
  CHECK(ReadFileText(out / "rex_variants.h").find("#define REX_VARIANTS(X) X(global) X(asia)") !=
        std::string::npos);
  const std::string init = ReadFileText(out / "demo_init.h");
  CHECK(init.find("std::span<rex::kernel::RecompiledModule* const> GetRecompiledModules();") !=
        std::string::npos);
  CHECK(init.find("REX_IMAGE_BASE") == std::string::npos);
  const std::string variants = ReadFileText(out / "demo_variants.cpp");
  CHECK(variants.find("&global_GetRecompiledModule(),") != std::string::npos);
  CHECK(variants.find("&asia_GetRecompiledModule(),") != std::string::npos);
  CHECK(variants.find("&global_GetRecompiledModule(),") <
        variants.find("&asia_GetRecompiledModule(),"));
  const std::string sources = ReadFileText(out / "sources.cmake");
  CHECK(sources.find("/demo_variants.cpp") != std::string::npos);
  CHECK(sources.find("/global/demo_init.cpp") != std::string::npos);
  CHECK(sources.find("/asia/demo_recomp.0.cpp") != std::string::npos);
  CHECK(fs::exists(out / "codegen.build.stamp"));
}

REX_TEST_CASE(
    "A tree of a variant keeps the names of kernel exports, shims and mid function hook bodies",
    "[codegen]") {
  rex::test::TempFolder folder;
  const std::string hooked = std::format(
      "[functions.0x{:08X}]\nname = \"alpha\"\n[[midasm_hook]]\naddress = 0x{:08X}\nname = "
      "\"keep_hook\"\n",
      Address(4), Address(1));
  const std::string shimmed = std::format("[shim]\nmemcpy = 0x{:08X}\n", Address(4));
  const auto result = RunVariantProject(folder, 0x11, 0x22, hooked, shimmed);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const fs::path out = folder.path / "generated";
  const std::string global = ReadTree(out / "global");
  CHECK(global.find("__imp__KeDelayExecutionThread(ctx, base);") != std::string::npos);
  CHECK(global.find("global___imp__") == std::string::npos);
  CHECK(global.find("keep_hook(") != std::string::npos);
  CHECK(global.find("global_keep_hook") == std::string::npos);
  CHECK(global.find("global_alpha(ctx, base);") != std::string::npos);
  const std::string asia = ReadTree(out / "asia");
  CHECK(asia.find("__imp__KeDelayExecutionThread(ctx, base);") != std::string::npos);
  CHECK(asia.find("rexshim_memcpy(ctx, base);") != std::string::npos);
  CHECK(asia.find("asia_rexshim") == std::string::npos);
  CHECK(asia.find("DEFINE_REX_FUNC(asia_alpha)") == std::string::npos);
}

REX_TEST_CASE("Codegen refuses two variants with one section digest", "[codegen]") {
  rex::test::TempFolder folder;
  const auto result = RunVariantProject(folder, 0x33, 0x33, {}, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("'global' and 'asia'") != std::string::npos);
  CHECK(result.error().message.find("3333333333333333333333333333333333333333") !=
        std::string::npos);
}

REX_TEST_CASE("Codegen refuses a variant whose image has no section digest", "[codegen]") {
  rex::test::TempFolder folder;
  const auto result = RunVariantProject(folder, 0x11, 0x00, {}, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("variant 'asia' has no section digest") != std::string::npos);
}

REX_TEST_CASE("A manifest without variants writes the same files as before", "[codegen]") {
  rex::test::TempFolder folder;
  const std::vector<u32> words = {kLiR3One, kBlr};
  const rex::test::PDataEntry pdata[] = {{Address(0), 2}};
  const auto result = rex::test::GenerateFromImage(folder, rex::test::BuildCodeImage(words, pdata));
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const fs::path out = folder.path / "generated" / "entry";
  for (const auto& entry : fs::directory_iterator(out)) {
    CHECK(entry.is_regular_file());
  }
  for (const char* name :
       {"demo_pch.h", "demo_funcs.h", "demo_init.h", "demo_init.cpp", "demo_register.cpp",
        "demo_funcs.0.h", "demo_recomp.0.cpp", "sources.cmake", "rex_variants.h"}) {
    INFO(name);
    CHECK(fs::exists(out / name));
  }
  CHECK_FALSE(fs::exists(out / "demo_image.h"));
  CHECK_FALSE(fs::exists(out / "demo_variants.cpp"));
  CHECK_FALSE(fs::exists(out / "variant_info.json"));
  const std::string pch = ReadFileText(out / "demo_pch.h");
  CHECK(pch.find("#define REX_IMAGE_BASE 0x82000000ull") != std::string::npos);
  CHECK(pch.find("extern const rex::ppc::PPCImage kPPCImageConfig;") != std::string::npos);
  const std::string init = ReadFileText(out / "demo_init.cpp");
  CHECK(init.find("RecompiledModule module(\"demo\", kPPCImageConfig)") != std::string::npos);
  CHECK(init.find(".variant") == std::string::npos);
  CHECK(ReadFileText(out / "demo_init.h")
            .find("rex::kernel::RecompiledModule& GetRecompiledModule();") != std::string::npos);
  CHECK(ReadFileText(out / "demo_recomp.0.cpp").find("DEFINE_REX_FUNC(xstart)") !=
        std::string::npos);
  const std::string variants = ReadFileText(out / "rex_variants.h");
  CHECK(variants.find("#define REX_VARIANT_COUNT 1") != std::string::npos);
  CHECK(variants.find("REX_VARIANTS") == std::string::npos);
}

REX_TEST_CASE("A top level addresses table of a manifest without variants is written as constants",
              "[codegen]") {
  rex::test::TempFolder folder;
  const auto result = RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase,
                                 "[addresses]\nkCounter = 0x82000400\n");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const std::string text = ReadFileText(folder.path / "generated" / "entry" / "demo_addresses.h");
  CHECK(text.contains("inline constexpr rex::u32 kCounter = 0x82000400;"));
  CHECK_FALSE(text.contains("NamedAddress"));
}

REX_TEST_CASE("A top level addresses table with a bad value fails codegen", "[codegen]") {
  rex::test::TempFolder folder;
  const auto result =
      RunProject(folder, kEntryBase, kDLLBase, kSecondDLLBase, "[addresses]\nkCounter = 0\n");
  REQUIRE_FALSE(result);
  CHECK(result.error().message.contains("kCounter"));
}
