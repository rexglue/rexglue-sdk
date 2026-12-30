/**
 * @file        tests/unit/filesystem/filesystem_module_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <string>

#include "rex_test.h"

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/memory/host.h>

#include "base/module_group.h"
#include "base/xex_builder.h"
#include "filesystem/memory_provider.h"
#include "fixture_dir.h"
#include <rex/kernel/types/xex.h>

REX_TEST_CASE("The file system module names its tag when it connects", "[filesystem][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexfilesystem").has_value());
  REQUIRE(group.Connect().has_value());
  CHECK(std::strcmp(rex::memory::GetTagName(rex::filesystem::kFilesystemMemoryTag), "Filesystem") ==
        0);
}

REX_TEST_CASE("The file system factory creates the container parsers", "[filesystem][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexfilesystem").has_value());
  REQUIRE(group.Connect().has_value());
  auto* files = group.Get<rex::filesystem::IFileSystemFactory>();
  REQUIRE(files != nullptr);

  auto container = files->OpenContainer(rex::test::GetFixtureFolder() / "stfs_con.bin");
  REQUIRE(container);
  CHECK((*container)->GetType() == rex::filesystem::ContainerType::kSTFS);
  CHECK((*container)->GetHeader() != nullptr);
  CHECK_FALSE(files->OpenContainer(rex::test::GetFixtureFolder() / "missing.bin"));

  auto header = files->ReadPackageHeader(rex::test::GetFixtureFolder() / "stfs_con.bin");
  CHECK(header);
  CHECK_FALSE(files->ReadPackageHeader(std::span<const rex::u8>{}));

  CHECK_FALSE(files->ParseXEX(std::span<const rex::u8>{}));
  CHECK_FALSE(files->ParsePE(std::span<const rex::u8>{}));
  CHECK_FALSE(
      files->FindXEXOptHeader(std::span<const rex::u8>{}, rex::kernel::kXEXHeaderEntryPoint));
  CHECK_FALSE(files->OpenXDBF(nullptr, 0)->IsValid());
}

namespace {

std::array<rex::u8, 0x14> DigestOf(rex::u8 first) {
  std::array<rex::u8, 0x14> digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

std::string ExecutableWith(const std::array<rex::u8, 0x14>& digest) {
  rex::test::XEXSpec spec;
  spec.image = rex::test::TestImage(0x1000);
  spec.section_digest = digest;
  const auto file = rex::test::BuildXEX(spec);
  return {file.begin(), file.end()};
}

}  // namespace

REX_TEST_CASE("ReadSectionDigest reads the digest of an executable in a game source",
              "[filesystem]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexfilesystem").has_value());
  REQUIRE(group.Connect().has_value());
  auto* files = group.Get<rex::filesystem::IFileSystemFactory>();
  REQUIRE(files != nullptr);

  rex::filesystem::test::MemoryProvider tree;
  tree.AddFile("default.xex", ExecutableWith(DigestOf(0x01)));

  auto digest = files->ReadSectionDigest(tree, "default.xex");
  REQUIRE(digest);
  CHECK(*digest == DigestOf(0x01));
}

REX_TEST_CASE("ReadSectionDigest fails for a missing or short executable", "[filesystem]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexfilesystem").has_value());
  REQUIRE(group.Connect().has_value());
  auto* files = group.Get<rex::filesystem::IFileSystemFactory>();
  REQUIRE(files != nullptr);

  rex::filesystem::test::MemoryProvider tree;
  tree.AddFile("short.xex", std::string(16, 'X'));

  CHECK_FALSE(files->ReadSectionDigest(tree, "missing.xex"));
  CHECK_FALSE(files->ReadSectionDigest(tree, "short.xex"));
}

REX_TEST_CASE("ReadSectionDigest reads through a mount table", "[filesystem]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexfilesystem").has_value());
  REQUIRE(group.Connect().has_value());
  auto* files = group.Get<rex::filesystem::IFileSystemFactory>();
  REQUIRE(files != nullptr);

  auto tree = std::make_shared<rex::filesystem::test::MemoryProvider>();
  tree->AddFile("default.xex", ExecutableWith(DigestOf(0x01)));
  auto mounts = files->Create();
  REQUIRE(mounts->ConfigureStandardMounts({.game_root = {},
                                           .provider = tree,
                                           .vfs_overlays = {},
                                           .vfs_write_overlay = {},
                                           .scratch_root = {},
                                           .update_root = {},
                                           .game_flags = rex::filesystem::MountFlags::kNone}));

  auto digest = files->ReadSectionDigest(*mounts, "game:\\default.xex");
  REQUIRE(digest);
  CHECK(*digest == DigestOf(0x01));
}
