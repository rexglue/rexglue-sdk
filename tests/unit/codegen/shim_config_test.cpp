/**
 * @file        tests/unit/codegen/shim_config_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "rex_test.h"
#include "temp_folder.h"
#include "base/xex_builder.h"
#include "validation_errors.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/generators/catch_generators.hpp>

#include <rex/logging/logger.h>

#include "codegen/config.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::HasError;

struct Scratch {
  rex::test::TempFolder folder;
  fs::path root;

  explicit Scratch(std::string_view name)
      : folder(std::string("rexglue_shim_config_") + std::string(name) + "_"), root(folder.path) {}

  std::string Write(std::string_view body) const {
    auto path = root / "game.toml";
    std::ofstream(path, std::ios::binary)
        << "file_path = \"game.xex\"\nout_directory_path = \"out\"\n"
        << body;
    return path.string();
  }
};

}  // namespace

REX_TEST_CASE("Shim table loads registered names and addresses", "[codegen][shim]") {
  Scratch scratch("loads");
  RecompilerConfig config;
  REQUIRE(config.Load(scratch.Write("[shim]\nmemcpy = 0x82000000\nwcslen = 0x82000010\n")));
  CHECK(config.shim_functions.size() == 2);
  CHECK(config.shim_functions.at("memcpy") == 0x82000000u);
  CHECK(config.shim_functions.at("wcslen") == 0x82000010u);
  CHECK_FALSE(config.UsesShimHeap());
}

REX_TEST_CASE("A complete heap group turns the shim heap on", "[codegen][shim]") {
  Scratch scratch("heap");
  RecompilerConfig config;
  REQUIRE(
      config.Load(scratch.Write("[shim]\nRtlAllocateHeap = 0x82000000\n"
                                "RtlFreeHeap = 0x82000010\nRtlSizeHeap = 0x82000020\n"
                                "RtlReAllocateHeap = 0x82000030\n")));
  CHECK(config.UsesShimHeap());
}

REX_TEST_CASE("A partial heap group is rejected", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["RtlAllocateHeap"] = 0x82000000;
  config.shim_functions["RtlFreeHeap"] = 0x82000010;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "heap group is incomplete (2/4 specified)"));
  CHECK(HasError(result, "RtlSizeHeap"));
}

REX_TEST_CASE("An unknown shim name is rejected with the nearest name", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["memcopy"] = 0x82000000;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "did you mean 'memcpy'"));
}

REX_TEST_CASE("An unknown shim name with no near match gets no suggestion", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["CompletelyUnrelatedName"] = 0x82000000;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "is not in the shim registry"));
  CHECK_FALSE(HasError(result, "did you mean"));
}

REX_TEST_CASE("A misaligned shim address is rejected", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["memcpy"] = 0x82000002;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "not 4-byte aligned"));
}

REX_TEST_CASE("The retired table is rejected and leaves the shim map empty", "[codegen][shim]") {
  Scratch scratch("retired");
  RecompilerConfig config;
  CHECK_FALSE(config.Load(scratch.Write("[rexcrt]\nmemcpy = 0x82000000\n")));
  CHECK(config.shim_functions.empty());
}

REX_TEST_CASE("A shim at an address with no function warns and the run succeeds",
              "[codegen][shim]") {
  constexpr rex::u32 kBlr = 0x4E800020;
  constexpr rex::u32 kEntry = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  const std::vector<rex::u32> words{kBlr, kBlr};
  const std::vector<rex::test::PDataEntry> pdata{{kEntry, 1}};
  rex::log::LogCaptureSink sink;
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata),
      std::format("[shim]\nmemcpy = 0x{:08X}\n", kEntry + 0x800), true, {}, &sink);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(0, messages);
  CHECK(std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
    return message.text.contains("[shim] memcpy at 0x82001800 has no function");
  }));
}

REX_TEST_CASE("A shim set with a function left out is rejected", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["D3DDevice_SetViewport"] = 0x82000000;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "[shim] set 'Viewport' is incomplete, missing D3DDevice_GetViewport"));
}

REX_TEST_CASE("The address 0 completes a shim set", "[codegen][shim]") {
  RecompilerConfig config;
  config.file_path = "game.xex";
  config.out_directory_path = "out";
  config.shim_functions["D3DDevice_SetViewport"] = 0x82000000;
  config.shim_functions["D3DDevice_GetViewport"] = 0;
  CHECK(config.Validate().valid);
  config.shim_functions["D3DDevice_SetViewport"] = 0;
  CHECK(config.Validate().valid);
}

REX_TEST_CASE("The shared address 0 reaches an image that holds a function of its group",
              "[codegen][shim]") {
  RecompilerConfig shared;
  shared.shim_functions["D3DDevice_SetViewport"] = 0x82000000;
  shared.shim_functions["D3DDevice_GetViewport"] = 0;
  RecompilerConfig title;
  title.MergeSharedEntriesIn(shared, 0x82000000, 0x1000);
  CHECK(title.shim_functions.size() == 2);
  RecompilerConfig library;
  library.MergeSharedEntriesIn(shared, 0x90000000, 0x1000);
  CHECK(library.shim_functions.empty());
}

REX_TEST_CASE("The xd3d table loads and refuses a misaligned value", "[codegen][shim]") {
  Scratch scratch("xd3d");
  RecompilerConfig config;
  REQUIRE(
      config.Load(scratch.Write("[xd3d]\nconstants_offset = 0x480\nring_buffer_offset = 0x30\n")));
  CHECK(config.xd3d.constants_offset == 0x480u);
  CHECK(config.xd3d.ring_buffer_offset == 0x30u);
  CHECK_FALSE(config.xd3d.registers_offset);
  CHECK(config.load_warnings.empty());
  config.xd3d.dirty_masks_offset = 0x12;
  auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(HasError(result, "[xd3d] dirty_masks_offset 0x12 is not 4-byte aligned"));
}

REX_TEST_CASE("Two shim names at one address are an error for a Direct3D function",
              "[codegen][shim]") {
  constexpr rex::u32 kBlr = 0x4E800020;
  constexpr rex::u32 kEntry = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  const std::vector<rex::u32> words{kBlr, kBlr};
  const std::vector<rex::test::PDataEntry> pdata{{kEntry, 1}};
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata),
      std::format("[shim]\nD3DDevice_Swap = 0x{0:08X}\nmemcpy = 0x{0:08X}\n", kEntry), true);
  CHECK_FALSE(result);
}

REX_TEST_CASE("The address of a Direct3D shim starts a function", "[codegen][shim]") {
  constexpr rex::u32 kNop = 0x60000000;
  constexpr rex::u32 kBlr = 0x4E800020;
  constexpr rex::u32 kEntry = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  const std::vector<rex::u32> words{kBlr, kNop, kBlr};
  const std::vector<rex::test::PDataEntry> pdata{{kEntry, 1}};
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata),
      std::format("[shim]\nD3DDevice_Swap = 0x{:08X}\n", kEntry + 8), true);
  INFO((result ? std::string() : result.error().message));
  CHECK(result);
}

REX_TEST_CASE("A Direct3D function that reads more than its shim takes warns", "[codegen][shim]") {
  constexpr rex::u32 kMoveR6ToR3 = 0x7CC33378;
  constexpr rex::u32 kBlr = 0x4E800020;
  constexpr rex::u32 kEntry = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  const std::vector<rex::u32> words{kMoveR6ToR3, kBlr};
  const std::vector<rex::test::PDataEntry> pdata{{kEntry, 2}};
  rex::log::LogCaptureSink sink;
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata),
      std::format("[shim]\nD3DDevice_Swap = 0x{:08X}\n", kEntry), true, {}, &sink);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(0, messages);
  CHECK(std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
    return message.text.contains("[shim] D3DDevice_Swap at 0x82001000 reads r6");
  }));
}

REX_TEST_CASE("A Direct3D function that reads the register a float argument skips warns",
              "[codegen][shim]") {
  constexpr rex::u32 kOrR7R8 = 0x7CE34378;
  constexpr rex::u32 kOrR8R9 = 0x7D034B78;
  constexpr rex::u32 kOrR8R10 = 0x7D035378;
  constexpr rex::u32 kBlr = 0x4E800020;
  constexpr rex::u32 kEntry = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  struct Case {
    std::string_view name;
    std::string_view rest_of_set;
    rex::u32 read;
    std::string_view skipped;
  };
  const Case c = GENERATE(
      Case{"D3DDevice_Clear", "", kOrR8R9, "r8"}, Case{"D3DDevice_ClearF", "", kOrR7R8, "r7"},
      Case{"D3DDevice_BeginTiling", "D3DDevice_EndTiling = 0\n", kOrR8R9, "r8"},
      Case{"D3DDevice_EndTiling", "D3DDevice_BeginTiling = 0\n", kOrR8R10, "r8"});
  const std::vector<rex::u32> words{c.read, kBlr};
  const std::vector<rex::test::PDataEntry> pdata{{kEntry, 2}};
  rex::log::LogCaptureSink sink;
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata),
      std::format("[shim]\n{} = 0x{:08X}\n{}", c.name, kEntry, c.rest_of_set), true, {}, &sink);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(0, messages);
  const std::string warning =
      std::format("[shim] {} at 0x{:08X} reads {}, which", c.name, kEntry, c.skipped);
  INFO(warning);
  CHECK(std::ranges::any_of(messages, [&](const rex::log::CapturedMessage& message) {
    return message.text.contains(warning);
  }));
}
