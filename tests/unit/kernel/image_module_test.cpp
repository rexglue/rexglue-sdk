/**
 * @file        tests/unit/kernel/image_module_test.cpp
 * @brief       RecompiledModule and the image selection of TitleRuntime::Load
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
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>

#include "base/module_group.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "temp_folder.h"
#include "test_memory.h"

REX_TEST_CASE("RecompiledModule serves IRecompiledImage with its image", "[kernel]") {
  rex::kernel::RecompiledModule module("demo", rex::test::MakeTitleImage());
  CHECK(module.GetName() == rex::ModuleName("demo"));
  auto* served = static_cast<rex::kernel::IRecompiledImage*>(
      module.QueryInterface(rex::kernel::IRecompiledImage::kInterface.name,
                            rex::kernel::IRecompiledImage::kInterface.version));
  REQUIRE(served != nullptr);
  CHECK(served->GetImage().code_base == rex::test::kTitleEntry);
  CHECK(served->GetImage().image_base == rex::test::kTitleImageBase);
  CHECK(module.QueryInterface("rex.kernel.IUnknownExample", 1) == nullptr);
}

REX_TEST_CASE("RecompiledModule joins a module group and the group finds IRecompiledImage",
              "[kernel]") {
  rex::kernel::RecompiledModule module("demo", rex::test::MakeTitleImage());
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  auto* found = group.Get<rex::kernel::IRecompiledImage>();
  REQUIRE(found != nullptr);
  CHECK(found == static_cast<rex::kernel::IRecompiledImage*>(&module));
  CHECK(found->GetImage().code_base == rex::test::kTitleEntry);
}

namespace {

using Digest = std::array<rex::u8, 0x14>;

Digest DigestFrom(rex::u8 first) {
  Digest digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

struct ImageTitle {
  rex::test::TempFolder folder{"rex_image_module_"};
  rex::test::KernelHost host{folder.path};

  ImageTitle() {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitleSettings();
    std::filesystem::create_directories(folder.path / "game");
    REQUIRE(rex::kernel::GetTitlePaths().game_root.Set(folder.path / "game"));
  }
  ~ImageTitle() {
    try {
      rex::test::ResetTitleSettings();
    } catch (const std::exception& error) {
      std::fprintf(stderr, "title settings reset failed, %s\n", error.what());
    }
  }
};

class CountingCode final : public rex::kernel::RecompiledModule {
 public:
  explicit CountingCode(const rex::ppc::PPCImage& image)
      : RecompiledModule("counting_code", image) {}

  rex::Result<void> AttachTitle(rex::kernel::TitleRuntime& title) override {
    events.push_back("attach");
    attached_loaded = title.IsLoaded();
    if (fail_attach) {
      return rex::Err(rex::ErrorCategory::kRuntime, "attach refused");
    }
    return rex::Ok();
  }

  void DetachTitle(rex::kernel::TitleRuntime& title) override {
    events.push_back("detach");
    detached_loaded = title.IsLoaded();
    detached_process_runtime = REX_RUNTIME();
    detached_guest_memory = REX_GUEST_MEMORY();
  }

  std::vector<std::string> events;
  bool fail_attach = false;
  bool attached_loaded = false;
  bool detached_loaded = false;
  rex::kernel::TitleRuntime* detached_process_runtime = nullptr;
  rex::kernel::GuestMemory* detached_guest_memory = nullptr;
};

constexpr size_t kElfHeaderSize = 52;
constexpr size_t kElfProgramHeaderSize = 32;

void PutBE16(std::vector<rex::u8>& bytes, size_t offset, rex::u16 value) {
  bytes[offset] = static_cast<rex::u8>(value >> 8);
  bytes[offset + 1] = static_cast<rex::u8>(value);
}

void PutBE32(std::vector<rex::u8>& bytes, size_t offset, rex::u32 value) {
  PutBE16(bytes, offset, static_cast<rex::u16>(value >> 16));
  PutBE16(bytes, offset + 2, static_cast<rex::u16>(value));
}

std::vector<rex::u8> MakeElf() {
  std::vector<rex::u8> bytes(kElfHeaderSize + kElfProgramHeaderSize + 16);
  const rex::u8 ident[] = {0x7F, 'E', 'L', 'F', 1, 2, 1};
  std::memcpy(bytes.data(), ident, sizeof(ident));
  PutBE16(bytes, 16, 2);
  PutBE16(bytes, 18, 20);
  PutBE32(bytes, 24, 0x82000000);
  PutBE32(bytes, 28, kElfHeaderSize);
  PutBE16(bytes, 40, kElfHeaderSize);
  PutBE16(bytes, 42, kElfProgramHeaderSize);
  PutBE16(bytes, 44, 1);
  PutBE32(bytes, kElfHeaderSize, 4);
  PutBE32(bytes, kElfHeaderSize + 8, 0x9F000000);
  return bytes;
}

}  // namespace

REX_TEST_CASE_METHOD(ImageTitle,
                     "Load passes the section digest of the game executable to the image selector",
                     "[kernel]") {
  const Digest digest = DigestFrom(0x01);
  rex::test::WriteTitle(folder.path / "game", digest);
  rex::kernel::RecompiledModule code("test_code", rex::test::MakeTitleImage(nullptr, digest));
  rex::kernel::TitleRuntime title;
  Digest seen{};
  int calls = 0;
  REQUIRE(title.SetRecompiledImageSelector([&](const rex::kernel::RecompiledImageQuery& query)
                                               -> rex::Result<rex::kernel::IRecompiledImage*> {
    seen = query.section_digest;
    ++calls;
    return static_cast<rex::kernel::IRecompiledImage*>(&code);
  }));
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(calls == 1);
  CHECK(seen == digest);
}

REX_TEST_CASE("A runtime with no image selector loads in tool mode", "[kernel]") {
  rex::test::LoadedTitle loaded(nullptr, true);
  CHECK(loaded.runtime.IsLoaded());
  CHECK_FALSE(loaded.runtime.FindFunction(rex::test::kTitleEntry).has_value());
}

REX_TEST_CASE_METHOD(ImageTitle, "An image selector error fails Load with its message",
                     "[kernel]") {
  rex::test::WriteTitle(folder.path / "game");
  rex::kernel::TitleRuntime title;
  REQUIRE(title.SetRecompiledImageSelector(
      [](const rex::kernel::RecompiledImageQuery&) -> rex::Result<rex::kernel::IRecompiledImage*> {
        return rex::Err<rex::kernel::IRecompiledImage*>(rex::ErrorCategory::kRuntime,
                                                        "no code for this game");
      }));
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find(
            "selecting the recompiled code failed, no code for this game") != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}

REX_TEST_CASE_METHOD(ImageTitle, "An image selector that returns null fails Load", "[kernel]") {
  rex::test::WriteTitle(folder.path / "game");
  rex::kernel::TitleRuntime title;
  REQUIRE(title.SetRecompiledImageSelector(
      [](const rex::kernel::RecompiledImageQuery&) -> rex::Result<rex::kernel::IRecompiledImage*> {
        return static_cast<rex::kernel::IRecompiledImage*>(nullptr);
      }));
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("the image selector returned no recompiled code") !=
        std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}

REX_TEST_CASE_METHOD(
    ImageTitle, "AttachTitle runs at the end of Load and DetachTitle after the guest threads stop",
    "[kernel]") {
  rex::test::WriteTitle(folder.path / "game");
  CountingCode code(rex::test::MakeTitleImage());
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, code);
  rex::kernel::TitleRuntime* stopped_runtime = nullptr;
  rex::kernel::GuestMemory* stopped_memory = nullptr;
  auto stopped = title.OnTitleStopped([&] {
    code.events.push_back("stopped");
    stopped_runtime = REX_RUNTIME();
    stopped_memory = REX_GUEST_MEMORY();
  });
  REQUIRE(title.Load());
  rex::kernel::GuestMemory* loaded_memory = &title.GetGuestMemory();
  CHECK(code.events == std::vector<std::string>{"attach"});
  CHECK(code.attached_loaded);
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(code.events == std::vector<std::string>{"attach", "stopped", "detach"});
  CHECK(code.detached_loaded);
  CHECK(code.detached_process_runtime == nullptr);
  CHECK(code.detached_guest_memory == nullptr);
  CHECK(stopped_runtime == &title);
  CHECK(stopped_memory == loaded_memory);
}

REX_TEST_CASE_METHOD(ImageTitle, "A failed AttachTitle fails Load and DetachTitle does not run",
                     "[kernel]") {
  rex::test::WriteTitle(folder.path / "game");
  CountingCode code(rex::test::MakeTitleImage());
  code.fail_attach = true;
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("AttachTitle failed, attach refused") != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(code.events == std::vector<std::string>{"attach"});
}

REX_TEST_CASE_METHOD(ImageTitle, "A non XEX entry loads with code that holds no section digest",
                     "[kernel]") {
  const std::vector<rex::u8> elf = MakeElf();
  std::ofstream(folder.path / "game" / "test.elf", std::ios::binary)
      .write(reinterpret_cast<const char*>(elf.data()), static_cast<std::streamsize>(elf.size()));
  REQUIRE(rex::kernel::GetTitlePaths().entry.Set("test.elf"));
  rex::kernel::RecompiledModule code("test_code", rex::test::MakeTitleImage());
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
}

REX_TEST_CASE_METHOD(ImageTitle,
                     "Selected code with no recompiled functions loads without a function table",
                     "[kernel]") {
  rex::test::WriteTitle(folder.path / "game");
  rex::ppc::PPCImage image = rex::test::MakeTitleImage(nullptr, DigestFrom(0x01));
  image.code_size = 0;
  rex::kernel::RecompiledModule code("test_code", image);
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
  CHECK_FALSE(title.FindFunction(rex::test::kTitleEntry).has_value());
}
