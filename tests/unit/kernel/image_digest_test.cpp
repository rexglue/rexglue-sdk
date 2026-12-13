/**
 * @file        tests/unit/kernel/image_digest_test.cpp
 * @brief       Load compares the section digest of the game executable with the recompiled code
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>

#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "temp_folder.h"
#include "test_memory.h"

namespace {

using Digest = std::array<rex::u8, 0x14>;

Digest DigestFrom(rex::u8 first) {
  Digest digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

std::string HexOf(const Digest& digest) {
  std::string text;
  for (const rex::u8 byte : digest) {
    text += std::format("{:02X}", byte);
  }
  return text;
}

struct DigestTitle {
  rex::test::TempFolder folder{"rex_image_digest_"};
  rex::test::KernelHost host{folder.path};

  DigestTitle() {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitleSettings();
    std::filesystem::create_directories(folder.path / "game");
    REQUIRE(rex::kernel::GetTitlePaths().game_root.Set(folder.path / "game"));
  }
  ~DigestTitle() {
    try {
      rex::test::ResetTitleSettings();
    } catch (const std::exception& error) {
      std::fprintf(stderr, "title settings reset failed, %s\n", error.what());
    }
  }

  void WriteImage(const Digest& digest) const {
    rex::test::WriteTitle(folder.path / "game", digest);
  }
};

}  // namespace

REX_TEST_CASE_METHOD(DigestTitle, "Load refuses a game executable whose section digest differs",
                     "[kernel]") {
  const Digest file = DigestFrom(0x01);
  const Digest built = DigestFrom(0x41);
  WriteImage(file);
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage(nullptr, built));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find(HexOf(file)) != std::string::npos);
  CHECK(loaded.error().message.find(HexOf(built)) != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "Load accepts a game executable with the section digest of the code",
                     "[kernel]") {
  const Digest digest = DigestFrom(0x01);
  WriteImage(digest);
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage(nullptr, digest));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle, "Load compares nothing for code with no section digest",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage());
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle, "Load reports a missing executable before the digest",
                     "[kernel]") {
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x01)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("Entrypoint XEX game:\\default.xex was not found") !=
        std::string::npos);
}

REX_TEST_CASE_METHOD(
    DigestTitle, "Load fails when the game executable cannot be read and the code holds a digest",
    "[kernel]") {
  {
    std::ofstream file(folder.path / "game" / "default.xex", std::ios::binary);
    file << "0123456789abcdef";
  }
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x01)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("cannot be read") != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}
