/**
 * @file        tests/unit/codegen/codegen_writer_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"
#include "file_text.h"

#include <format>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/codegen_writer.h"
#include "codegen/module_stub.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::ReadText;

constexpr u32 kBaseAddress = 0x82000000;
constexpr u32 kFunctionCount = 4;

// One `blr` (0x4E800020) per function.
std::vector<u8> BuildBlrBinary(u32 function_count) {
  std::vector<u8> data;
  data.reserve(size_t{function_count} * 4);
  for (u32 i = 0; i < function_count; ++i) {
    data.insert(data.end(), {0x4E, 0x80, 0x00, 0x20});
  }
  return data;
}

struct WriterFixture {
  rex::test::TempFolder folder;
  fs::path root;
  std::vector<u8> data;
  StubModule module;
  std::unique_ptr<CodegenContext> ctx;

  explicit WriterFixture(std::string_view name, u32 function_count = kFunctionCount,
                         const std::array<u8, 0x14>& section_digest = {})
      : folder(std::string("rexglue_writer_") + std::string(name) + "_"),
        root(folder.path),
        data(BuildBlrBinary(function_count)) {
    module.Load(kBaseAddress, data.data(), data.size());
    module.SetSectionDigest(section_digest);

    RecompilerConfig config;
    config.project_name = "testproj";
    config.out_directory_path = "generated";

    ctx = std::make_unique<CodegenContext>(
        CodegenContext::Create(BinaryView::FromModule(module), std::move(config)));
    ctx->SetConfigDir(root);
    ctx->GetAnalysisState().format = "xex";
    ctx->GetAnalysisState().load_address = kBaseAddress;
    ctx->GetAnalysisState().entry_point = kBaseAddress;
    ctx->GetAnalysisState().image_size = static_cast<u32>(data.size());

    for (u32 i = 0; i < function_count; ++i) {
      u32 addr = kBaseAddress + i * 4;
      auto* node = ctx->graph.AddFunction(addr, 4, FunctionAuthority::kDiscovered, true);
      REQUIRE(node != nullptr);
      node->Discover({{addr, 4}}, {}, {});
      node->Seal();
    }
  }

  fs::path GetOutputDir() const { return root / "generated"; }
};

std::map<std::string, std::string> WriteCallChain(u32 threads) {
  constexpr u32 kChainLength = 64;
  constexpr u32 kFunctionSize = 8;
  std::vector<u8> data;
  data.reserve(size_t{kChainLength} * kFunctionSize);
  for (u32 i = 0; i < kChainLength; ++i) {
    const u32 offset = (((i + 1) % kChainLength) * kFunctionSize) - (i * kFunctionSize);
    const u32 call = 0x48000001u | (offset & 0x03FFFFFCu);
    for (const u32 word : {call, 0x4E800020u}) {
      data.insert(data.end(), {static_cast<u8>(word >> 24), static_cast<u8>(word >> 16),
                               static_cast<u8>(word >> 8), static_cast<u8>(word)});
    }
  }

  rex::test::TempFolder folder("rexglue_writer_threads_");
  StubModule module;
  module.Load(kBaseAddress, data.data(), data.size());
  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  auto ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(folder.path);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBaseAddress;
  ctx.GetAnalysisState().entry_point = kBaseAddress;
  ctx.GetAnalysisState().image_size = static_cast<u32>(data.size());
  for (u32 i = 0; i < kChainLength; ++i) {
    const u32 addr = kBaseAddress + (i * kFunctionSize);
    auto* node = ctx.graph.AddFunction(addr, kFunctionSize, FunctionAuthority::kDiscovered, true);
    REQUIRE(node != nullptr);
    node->Discover({{addr, kFunctionSize}}, {}, {});
    node->Seal();
  }

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false, threads));
  std::map<std::string, std::string> files;
  for (const auto& entry : fs::directory_iterator(folder.path / "generated")) {
    files.emplace(entry.path().filename().string(), ReadText(entry.path()));
  }
  return files;
}

}  // namespace

REX_TEST_CASE("Code generation on several threads writes the files of one thread",
              "[codegen][codegen_writer]") {
  const auto one = WriteCallChain(1);
  REQUIRE(one.size() > 1);
  CHECK(WriteCallChain(4) == one);
}

REX_TEST_CASE("Second write with unchanged inputs writes nothing", "[codegen][codegen_writer]") {
  WriterFixture fx("unchanged");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));
  REQUIRE_FALSE(first.GetWrittenFiles().empty());

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  CHECK(second.GetWrittenFiles().empty());
  CHECK(second.GetUnchangedFiles().size() == first.GetWrittenFiles().size());
  CHECK(second.GetDeletedFiles().empty());
}

REX_TEST_CASE("The init file holds the section digest of the binary", "[codegen]") {
  std::array<u8, 0x14> digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<u8>(i + 1);
  }
  WriterFixture with("digest", kFunctionCount, digest);
  CodegenWriter with_writer(*with.ctx);
  REQUIRE(with_writer.Write(false));
  const auto with_init = ReadText(with.GetOutputDir() / "testproj_init.cpp");
  CHECK(with_init.find(".section_digest = {0x01, 0x02,") != std::string::npos);
  CHECK(with_init.find("0x13, 0x14},") != std::string::npos);

  WriterFixture without("no_digest");
  CodegenWriter without_writer(*without.ctx);
  REQUIRE(without_writer.Write(false));
  const auto without_init = ReadText(without.GetOutputDir() / "testproj_init.cpp");
  CHECK(without_init.find(".section_digest = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, "
                          "0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, "
                          "0x00},") != std::string::npos);
}

REX_TEST_CASE("The entrypoint init header declares GetRecompiledModule and a DLL tree's does not",
              "[codegen]") {
  WriterFixture entry("entry_module");
  CodegenWriter entry_writer(*entry.ctx);
  REQUIRE(entry_writer.Write(false));
  const auto entry_header = ReadText(entry.GetOutputDir() / "testproj_init.h");
  const auto entry_init = ReadText(entry.GetOutputDir() / "testproj_init.cpp");
  CHECK(entry_header.find("#include <rex/kernel/recompiled_module.h>") != std::string::npos);
  CHECK(entry_header.find("rex::kernel::RecompiledModule& GetRecompiledModule();") !=
        std::string::npos);
  CHECK(entry_init.find("rex::kernel::RecompiledModule module(\"testproj\", kPPCImageConfig);") !=
        std::string::npos);

  WriterFixture dll("dll_module");
  dll.ctx->SetDLLModule(true);
  CodegenWriter dll_writer(*dll.ctx);
  REQUIRE(dll_writer.Write(false));
  const auto dll_header = ReadText(dll.GetOutputDir() / "testproj_init.h");
  const auto dll_init = ReadText(dll.GetOutputDir() / "testproj_init.cpp");
  CHECK(dll_header.find("GetRecompiledModule") == std::string::npos);
  CHECK(dll_header.find("recompiled_module.h") == std::string::npos);
  CHECK(dll_init.find("GetRecompiledModule") == std::string::npos);
}

REX_TEST_CASE("Unchanged files keep their modification time", "[codegen][codegen_writer]") {
  WriterFixture fx("mtime");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  auto init_header = fx.GetOutputDir() / "testproj_init.h";
  REQUIRE(fs::exists(init_header));
  auto before = fs::last_write_time(init_header);

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  const bool unchanged = fs::last_write_time(init_header) == before;
  CHECK(unchanged);
}

REX_TEST_CASE("Stale generated files are swept after the write", "[codegen][codegen_writer]") {
  WriterFixture fx("stale");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  auto orphan = fx.GetOutputDir() / "testproj_recomp.99.cpp";
  { std::ofstream(orphan) << "// leftover\n"; }
  REQUIRE(fs::exists(orphan));

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  CHECK_FALSE(fs::exists(orphan));
  CHECK(std::find(second.GetDeletedFiles().begin(), second.GetDeletedFiles().end(),
                  std::string("testproj_recomp.99.cpp")) != second.GetDeletedFiles().end());
}

REX_TEST_CASE("Files left by an earlier project prefix are swept", "[codegen][codegen_writer]") {
  WriterFixture fx("old_prefix");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  const std::vector<std::string> old_names = {
      "oldname_pch.h",        "oldname_funcs.h",   "oldname_init.h",       "oldname_init.cpp",
      "oldname_register.cpp", "oldname_funcs.0.h", "oldname_recomp.12.cpp"};
  for (const auto& name : old_names) {
    std::ofstream(fx.GetOutputDir() / name) << "// leftover\n";
  }
  std::ofstream(fx.GetOutputDir() / "oldname_notes.txt") << "keep me\n";
  std::ofstream(fx.GetOutputDir() / "oldname_helper.cpp") << "// hand written\n";

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  for (const auto& name : old_names) {
    CHECK_FALSE(fs::exists(fx.GetOutputDir() / name));
  }
  CHECK(fs::exists(fx.GetOutputDir() / "oldname_notes.txt"));
  CHECK(fs::exists(fx.GetOutputDir() / "oldname_helper.cpp"));
}

REX_TEST_CASE("sources.cmake names the prefix of the generated files",
              "[codegen][codegen_writer]") {
  WriterFixture fx("prefix_var");

  CodegenWriter writer(*fx.ctx);
  REQUIRE(writer.Write(false));

  const std::string text = ReadText(fx.GetOutputDir() / "sources.cmake");
  CHECK(text.find("set(GENERATED_PREFIX " + std::string(1, '"') + "testproj" + std::string(1, '"') +
                  ")") != std::string::npos);
}

REX_TEST_CASE("Unrelated files in the output directory survive the sweep",
              "[codegen][codegen_writer]") {
  WriterFixture fx("bystander");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  auto bystander = fx.GetOutputDir() / "notes.txt";
  { std::ofstream(bystander) << "keep me\n"; }

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  CHECK(fs::exists(bystander));
}

REX_TEST_CASE("The stamp is owned by the recompiler and survives the sweep",
              "[codegen][codegen_writer]") {
  WriterFixture fx("stamp");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  auto stamp = fx.GetOutputDir() / "codegen.stamp";
  { std::ofstream(stamp) << "{}\n"; }

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  CHECK(fs::exists(stamp));
  CHECK(second.GetDeletedFiles().empty());
}

REX_TEST_CASE("A changed function rewrites only the files that differ",
              "[codegen][codegen_writer]") {
  WriterFixture fx("changed");

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));
  auto initial_count = first.GetWrittenFiles().size();
  REQUIRE(initial_count > 1);

  // Touches init.h, init.cpp, register.cpp and one recomp file, not sources.cmake.
  fx.ctx->graph.SetFunctionName(kBaseAddress + 4, "renamed_function");

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  CHECK_FALSE(second.GetWrittenFiles().empty());
  CHECK(second.GetWrittenFiles().size() < initial_count);
  CHECK(std::find(second.GetWrittenFiles().begin(), second.GetWrittenFiles().end(),
                  std::string("sources.cmake")) == second.GetWrittenFiles().end());
}

REX_TEST_CASE("Recomp files are stable when one function name gets longer",
              "[codegen][codegen_writer]") {
  WriterFixture fx("partition", 8);

  CodegenWriter first(*fx.ctx);
  REQUIRE(first.Write(false));

  fx.ctx->graph.SetFunctionName(kBaseAddress, "a_considerably_longer_function_name");

  CodegenWriter second(*fx.ctx);
  REQUIRE(second.Write(false));

  size_t rewritten_recomp_files = 0;
  for (const auto& name : second.GetWrittenFiles()) {
    if (name.find("_recomp.") != std::string::npos)
      ++rewritten_recomp_files;
  }
  CHECK(rewritten_recomp_files <= 1);
  CHECK(fs::exists(fx.GetOutputDir() / "codegen.partition.json"));
}

REX_TEST_CASE("Every name a recomp file calls is declared in its header",
              "[codegen][codegen_writer]") {
  WriterFixture fx("declarations", 8);

  CodegenWriter writer(*fx.ctx);
  REQUIRE(writer.Write(false));

  static const std::regex kCallRe(R"(\b([A-Za-z_][A-Za-z0-9_]*)\(ctx, base\))");
  static const std::regex kDeclRe(R"(DECLARE_REX_FUNC\(([A-Za-z_][A-Za-z0-9_]*)\))");

  for (const auto& entry : fs::directory_iterator(fx.GetOutputDir())) {
    auto name = entry.path().filename().string();
    if (name.find("_recomp.") == std::string::npos)
      continue;

    auto index = name.substr(name.find("_recomp.") + 8);
    index = index.substr(0, index.find('.'));
    auto header = fx.GetOutputDir() / std::format("testproj_funcs.{}.h", index);
    REQUIRE(fs::exists(header));

    std::string body = ReadText(entry.path());
    std::string decls = ReadText(header);

    std::set<std::string> declared;
    for (std::sregex_iterator it(decls.begin(), decls.end(), kDeclRe), end; it != end; ++it) {
      declared.insert((*it)[1].str());
    }

    // A call may precede its definition, so only a declaration makes it valid.
    for (std::sregex_iterator it(body.begin(), body.end(), kCallRe), end; it != end; ++it) {
      auto called = (*it)[1].str();
      INFO("file " << name << " calls " << called << " with no declaration");
      CHECK(declared.contains(called));
    }
  }
}

REX_TEST_CASE("An emit worker's error reaches the caller of Write as its text",
              "[codegen][codegen_writer]") {
  // A call to an import named with a non numeric ordinal makes std::stoul throw in the worker.
  const std::vector<u8> data = {0x48, 0x00, 0x00, 0x09, 0x4E, 0x80,
                                0x00, 0x20, 0x4E, 0x80, 0x00, 0x20};
  rex::test::TempFolder folder("rexglue_writer_failure_");
  StubModule module;
  module.Load(kBaseAddress, data.data(), data.size());
  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  auto ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(folder.path);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBaseAddress;
  ctx.GetAnalysisState().entry_point = kBaseAddress;
  ctx.GetAnalysisState().image_size = static_cast<u32>(data.size());
  constexpr u32 kImportAddress = kBaseAddress + 8;
  auto* import = ctx.graph.AddImportFunction(kImportAddress, "xboxkrnl.exe@ordinal");
  REQUIRE(import != nullptr);
  import->DiscoverAsImport();
  import->Seal();
  auto* caller = ctx.graph.AddFunction(kBaseAddress, 8, FunctionAuthority::kDiscovered, true);
  REQUIRE(caller != nullptr);
  caller->Discover({{kBaseAddress, 8}}, {}, {});
  ctx.graph.AddCallToFunction(kBaseAddress, kBaseAddress,
                              CallTarget::MakeImport(kImportAddress, "xboxkrnl.exe@ordinal"));
  caller->Seal();

  CodegenWriter writer(ctx);
  std::string text;
  try {
    (void)writer.Write(false, 4);
  } catch (const std::runtime_error& error) {
    text = error.what();
  }
  CHECK(text.find("stoul") != std::string::npos);
}

REX_TEST_CASE("Code generation fails for a project and variant no module name can hold",
              "[codegen]") {
  WriterFixture fixture("long_module_name");
  fixture.ctx->GetConfig().project_name = std::string(60, 'p');
  fixture.ctx->GetConfig().variant = "asia";
  CodegenWriter writer(*fixture.ctx);
  CHECK_FALSE(writer.Write(false));
}

REX_TEST_CASE("An XD3D shim keeps the body and writes the shim tables",
              "[codegen][codegen_writer]") {
  WriterFixture fx("kept_body");
  auto& shims = fx.ctx->GetConfig().shim_functions;
  shims["D3DDevice_Swap"] = kBaseAddress + 4;
  shims["D3DDevice_SetViewport"] = 0;
  fx.ctx->SetXD3DLibraryBuild(2732);
  fx.ctx->SetHasShaderCache(true);
  fx.ctx->GetConfig().xd3d.ring_buffer_offset = 0x40;
  CodegenWriter writer(*fx.ctx);
  REQUIRE(writer.Write(false));

  const auto body = ReadText(fx.GetOutputDir() / "testproj_recomp.0.cpp");
  CHECK(body.find("DEFINE_REX_SHIMMED_FUNC(D3DDevice_Swap, rexshim_D3DDevice_Swap) {") !=
        std::string::npos);
  CHECK(body.find("DEFINE_REX_FUNC(sub_82000008) {") != std::string::npos);
  const auto declarations = ReadText(fx.GetOutputDir() / "testproj_funcs.h");
  CHECK(declarations.find("DECLARE_REX_FUNC(D3DDevice_Swap);") != std::string::npos);

  const auto init = ReadText(fx.GetOutputDir() / "testproj_init.cpp");
  CHECK(init.find("{ 0x82000004, D3DDevice_Swap },") != std::string::npos);
  CHECK(init.find("{ \"D3DDevice_Swap\", __imp__D3DDevice_Swap },") != std::string::npos);
  CHECK(init.find(".shim_originals = kPPCShimOriginals,") != std::string::npos);
  CHECK(init.find(".shim_values = kPPCShimValues,") != std::string::npos);
  CHECK(init.find(".shader_cache = &rex::xenos::GetShaderCache,") != std::string::npos);
  size_t at = 0;
  for (const char* row :
       {"{ \"xd3d.library_build\", 2732 },", "{ \"xd3d.constants_offset\", 0x400 },",
        "{ \"xd3d.registers_offset\", 0x2800 },", "{ \"xd3d.dirty_masks_offset\", 0x0 },",
        "{ \"xd3d.ring_buffer_offset\", 0x40 },",
        "{ \"xd3d.absent.D3DDevice_SetViewport\", 1 },"}) {
    INFO(row);
    const size_t found = init.find(row, at);
    REQUIRE(found != std::string::npos);
    at = found;
  }
}

REX_TEST_CASE("A variant prefixes the table of originals", "[codegen][codegen_writer]") {
  WriterFixture fx("kept_body_variant");
  fx.ctx->GetConfig().variant = "asia";
  fx.ctx->GetConfig().shim_functions["D3DDevice_Swap"] = kBaseAddress + 4;
  CodegenWriter writer(*fx.ctx);
  REQUIRE(writer.Write(false));

  const auto init = ReadText(fx.GetOutputDir() / "testproj_init.cpp");
  CHECK(init.find("{ \"D3DDevice_Swap\", __imp__asia_D3DDevice_Swap },") != std::string::npos);
  CHECK(init.find(".shim_originals = asia_kPPCShimOriginals,") != std::string::npos);
}

REX_TEST_CASE("A binary with no shimmed Direct3D function has no shim tables",
              "[codegen][codegen_writer]") {
  WriterFixture fx("no_shim_tables");
  fx.ctx->GetConfig().shim_functions["memcpy"] = kBaseAddress + 4;
  CodegenWriter writer(*fx.ctx);
  REQUIRE(writer.Write(false));
  const auto init = ReadText(fx.GetOutputDir() / "testproj_init.cpp");
  CHECK(init.find("kPPCShimOriginals") == std::string::npos);
  CHECK(init.find(".shader_cache") == std::string::npos);
}

REX_TEST_CASE("An XD3D shim in a DLL fails the write", "[codegen][codegen_writer]") {
  WriterFixture fx("dll_shim");
  fx.ctx->SetDLLModule(true);
  fx.ctx->GetConfig().shim_functions["D3DDevice_Swap"] = kBaseAddress + 4;
  CodegenWriter writer(*fx.ctx);
  CHECK_FALSE(writer.Write(false));
}
