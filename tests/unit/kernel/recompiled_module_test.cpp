/**
 * @file        tests/unit/kernel/recompiled_module_test.cpp
 * @brief       Loading, unloading and reloading user modules that have a recompiled library
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <cstring>
#include <string>
#include <filesystem>
#include <fstream>
#include <vector>

#include <rex/filesystem/xex.h>
#include <rex/kernel/types/xex.h>
#include "filesystem/xex_image.h"
#include <rex/logging/logger.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/heap.h>

#include "base/xex_builder.h"
#include "kernel/kernel_fixture.h"
#include "pe/pe_image.h"
#include "kernel/title_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kImageBase = 0x8E000000;
constexpr u32 kFunctionAddress = kImageBase + 0x100;
constexpr u32 kResultA = 0xA1;
constexpr u32 kResultB = 0xB2;
constexpr const char* kPathA = "game:\\a.xex";
constexpr const char* kPathB = "game:\\b.xex";

constexpr u32 kImageSize = 0x10000;
constexpr u32 kHeaderSize = 0x1000;
constexpr u32 kHeaderPadding = 0x400;
constexpr u32 kMarkerOffset = kHeaderSize + 0x10;
constexpr u32 kMarkerSize = 0x20;
constexpr u32 kPatchCopyOffset = kHeaderSize + 0x100;
constexpr u8 kDigestFirstA = 0x21;
constexpr u32 kSectionNameOffset = 0x80 + 24 + IMAGE_SIZEOF_NT_OPTIONAL_HEADER - 8;

std::vector<u8> BuildPEImage() {
  std::vector<u8> image(kImageSize, 0);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
  dos->e_magic = IMAGE_DOS_SIGNATURE;
  dos->e_cblp = 0x90;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image.data() + 0x80);
  nt->Signature = IMAGE_NT_SIGNATURE;
  nt->FileHeader.Machine = IMAGE_FILE_MACHINE_POWERPCBE;
  nt->FileHeader.NumberOfSections = 1;
  nt->FileHeader.SizeOfOptionalHeader = IMAGE_SIZEOF_NT_OPTIONAL_HEADER;
  nt->FileHeader.Characteristics = IMAGE_FILE_32BIT_MACHINE;
  nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
  nt->OptionalHeader.Subsystem = IMAGE_SUBSYSTEM_XBOX;
  nt->OptionalHeader.SizeOfHeaders = 0x1000;
  auto* section = reinterpret_cast<IMAGE_SECTION_HEADER*>(image.data() + 0x80 + 24 +
                                                          IMAGE_SIZEOF_NT_OPTIONAL_HEADER);
  std::memcpy(section->Name, ".text", 5);
  section->VirtualAddress = 0x1000;
  section->Misc.VirtualSize = 0x200;
  section->Characteristics = rex::filesystem::kPESectionMemoryExecute;
  std::memset(image.data() + kHeaderPadding, 0xAB, 0x40);
  std::memset(image.data() + kMarkerOffset, 0xCD, kMarkerSize);
  return image;
}

std::vector<u8> BuildImageFile() {
  rex::test::XEXSpec spec;
  spec.load_address = kImageBase;
  spec.page_size_4kb = false;
  spec.image = BuildPEImage();
  for (size_t i = 0; i < spec.section_digest.size(); ++i) {
    spec.section_digest[i] = static_cast<u8>(kDigestFirstA + i);
  }
  return rex::test::BuildXEX(spec);
}

void WritePatch(const std::filesystem::path& root, const char* name, u32 zero_at = kMarkerOffset) {
  const auto base_file = BuildImageFile();
  auto base = rex::filesystem::XEXImage::Parse(base_file);
  REQUIRE(base);
  rex::test::XEXSpec spec;
  spec.module_flags = rex::kernel::kXEXModulePatchDelta;
  spec.compression = rex::kernel::kXEXCompressionDelta;
  spec.patch_descriptor = rex::test::BuildPatchDescriptor(*base);
  spec.patch_body = rex::test::BuildPatchBody(kPatchCopyOffset, zero_at);
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream out(root / name, std::ios::binary);
  out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

void WriteImage(const std::filesystem::path& root, const char* name) {
  const auto file = BuildImageFile();
  std::ofstream out(root / name, std::ios::binary);
  out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

void PopulateImages(const std::filesystem::path& root) {
  WriteImage(root, "a.xex");
  WriteImage(root, "b.xex");
}

void PopulateOtherExecutable(const std::filesystem::path& root) {
  PopulateImages(root);
  rex::test::XEXSpec spec;
  spec.load_address = kImageBase;
  spec.page_size_4kb = false;
  spec.image = BuildPEImage();
  spec.section_digest.fill(0x77);
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream out(root / "a.xex", std::ios::binary);
  out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

void PopulatePatched(const std::filesystem::path& root) {
  PopulateImages(root);
  WritePatch(root, "a.xexp");
}

void PopulatePatchedSectionName(const std::filesystem::path& root) {
  PopulateImages(root);
  WritePatch(root, "a.xexp", kSectionNameOffset);
}

void RegisterImages(rex::kernel::TitleRuntime& runtime) {
  auto& modules = runtime.GetModuleRegistry();
  modules.RegisterRecompiledModule("a", kPathA, REX_TEST_RECOMPILED_A_NAME);
  modules.RegisterRecompiledModule("b", kPathB, REX_TEST_RECOMPILED_B_NAME);
}

u32 CallFunction(rex::kernel::TitleRuntime& runtime) {
  u64 args[1] = {0};
  return static_cast<u32>(StateOf(runtime).GetFunctionDispatcher()->Execute(
      rex::kernel::ThreadState::Get(), kFunctionAddress, args, 0));
}
}  // namespace

REX_TEST_CASE("modules: a recompiled module loads again after it was unloaded",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*first);
    auto second = modules.LoadUserModule(kPathA);
    REQUIRE(second);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*second);
  });
}

REX_TEST_CASE("A guest DLL built from another executable is refused", "[kernel]") {
  KernelFixture fixture(PopulateOtherExecutable);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    CHECK_FALSE(modules.LoadUserModule(kPathA));
    auto other = modules.LoadUserModule(kPathB);
    REQUIRE(other);
    CHECK(CallFunction(runtime) == kResultB);
    modules.UnloadUserModule(*other);
  });
}

REX_TEST_CASE("modules: a recompiled module loads at a base another one released",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*first);
    auto second = modules.LoadUserModule(kPathB);
    REQUIRE(second);
    CHECK(CallFunction(runtime) == kResultB);
    modules.UnloadUserModule(*second);
    auto third = modules.LoadUserModule(kPathA);
    REQUIRE(third);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*third);
  });
}

REX_TEST_CASE("modules: a second recompiled module at a held base is refused and the first stays",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    CHECK_FALSE(modules.LoadUserModule(kPathB));

    rex::kernel::HeapAllocation info{};
    REQUIRE(StateOf(runtime)
                .GetAddressSpace()
                ->LookupHeap(kImageBase)
                ->QueryRegionInfo(kImageBase, &info));
    CHECK(info.state != 0);
    CHECK(info.allocation_base == kImageBase);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*first);

    auto again = modules.LoadUserModule(kPathB);
    REQUIRE(again);
    CHECK(CallFunction(runtime) == kResultB);
    modules.UnloadUserModule(*again);
  });
}

REX_TEST_CASE("modules: XexUnloadImageAndExitThread unloads the module and ends the thread",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    const u32 hmodule_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("XexLoadImage", {c.AllocString(kPathA), 8, 0, hmodule_ptr}) == 0);
    const u32 hmodule = c.Load32(hmodule_ptr);
    REQUIRE(hmodule != 0);

    const u32 handle =
        c.Spawn([hmodule](Caller& o) { o.Kernel("XexUnloadImageAndExitThread", {hmodule, 7}); });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    CHECK_FALSE(modules.GetModule(kPathA));
    auto second = modules.LoadUserModule(kPathB);
    REQUIRE(second);
    CHECK(CallFunction(runtime) == kResultB);
    modules.UnloadUserModule(*second);
  });
}

REX_TEST_CASE("modules: the PE header pages read as zero once the module is loaded",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*first);
    REQUIRE(module);
    const auto& pe = module->GetXEX()->GetPE();
    CHECK(pe.header_size == kHeaderSize);
    REQUIRE(pe.sections.size() == 1);
    CHECK(std::string(pe.sections[0].name) == ".text");

    const u8* header = StateOf(runtime).GetAddressSpace()->TranslateVirtual(kImageBase);
    CHECK(std::all_of(header, header + kHeaderSize, [](u8 byte) { return byte == 0; }));
    CHECK(c.Kernel("RtlImageNtHeader", {kImageBase}) == 0);
    CHECK(CallFunction(runtime) == kResultA);
    module = {};
    modules.UnloadUserModule(*first);
  });
}

REX_TEST_CASE("modules: the PE header stays in host memory until the sections are copied",
              "[kernel][module]") {
  KernelFixture fixture(PopulateImages);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    const auto file = BuildImageFile();
    const rex::kernel::X_HANDLE created = rex::kernel::ModuleObject::CreateUserModule(runtime);
    REQUIRE(created);
    {
      auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(created);
      REQUIRE(module);
      REQUIRE(module->LoadFromMemory(runtime, file.data(), file.size()) ==
              rex::kernel::X_STATUS_PENDING);
      auto* xex = module->GetXEX();

      const auto pending = xex->GetPendingImage();
      REQUIRE(pending.size() >= kImageSize);
      CHECK(pending[0] == 'M');
      CHECK(pending[1] == 'Z');
      CHECK(pending[kHeaderPadding] == 0xAB);
      CHECK(pending[kMarkerOffset] == 0xCD);
      const u8* image = StateOf(runtime).GetAddressSpace()->TranslateVirtual(kImageBase);
      CHECK(std::all_of(image, image + kImageSize, [](u8 byte) { return byte == 0; }));

      REQUIRE(xex->LoadContinue());
      CHECK(xex->GetPendingImage().empty());
      CHECK(std::all_of(image, image + kHeaderSize, [](u8 byte) { return byte == 0; }));
      CHECK(std::all_of(image + kMarkerOffset, image + kMarkerOffset + kMarkerSize,
                        [](u8 byte) { return byte == 0xCD; }));
    }
    rex::kernel::CloseOwned(runtime.GetObjectTable(), created);
  });
}

REX_TEST_CASE("modules: a patch changes the image before the sections are copied",
              "[kernel][module]") {
  KernelFixture fixture(PopulatePatched);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    const u8* image = StateOf(runtime).GetAddressSpace()->TranslateVirtual(kImageBase);
    CHECK(std::all_of(image, image + kHeaderSize, [](u8 byte) { return byte == 0; }));
    CHECK(image[kPatchCopyOffset] == 'M');
    CHECK(image[kPatchCopyOffset + 1] == 'Z');
    CHECK(std::all_of(image + kMarkerOffset, image + kMarkerOffset + 0x10,
                      [](u8 byte) { return byte == 0; }));
    CHECK(image[kMarkerOffset + 0x10] == 0xCD);
    CHECK(CallFunction(runtime) == kResultA);
    modules.UnloadUserModule(*first);
  });
}

REX_TEST_CASE("modules: a patched module reads its section table from the patched image",
              "[kernel][module]") {
  KernelFixture fixture(PopulatePatchedSectionName);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& runtime = c.GetRuntime();
    RegisterImages(runtime);
    auto& modules = runtime.GetModuleRegistry();
    auto first = modules.LoadUserModule(kPathA);
    REQUIRE(first);
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*first);
    REQUIRE(module);
    const auto& pe = module->GetXEX()->GetPE();
    CHECK(pe.header_size == kHeaderSize);
    REQUIRE(pe.sections.size() == 1);
    CHECK(std::string(pe.sections[0].name).empty());

    const u8* image = StateOf(runtime).GetAddressSpace()->TranslateVirtual(kImageBase);
    CHECK(std::all_of(image, image + kHeaderSize, [](u8 byte) { return byte == 0; }));
    CHECK(c.Kernel("RtlImageNtHeader", {kImageBase}) == 0);
    module = {};
    modules.UnloadUserModule(*first);
  });
}

namespace {

class GateSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    std::unique_lock lock(mutex_);
    messages_.emplace_back(message.text);
    if (!gated_ && message.text.starts_with("File game:\\Mod.xex was not found")) {
      gated_ = true;
      inside_ = true;
      changed_.notify_all();
      changed_.wait_for(lock, std::chrono::seconds(20), [this] { return released_; });
    }
  }

  void Flush() override {}

  bool WaitInside() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [this] { return inside_; });
  }

  void Release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

  size_t Count(std::string_view prefix) {
    std::lock_guard lock(mutex_);
    return static_cast<size_t>(std::ranges::count_if(
        messages_, [&](const std::string& text) { return text.starts_with(prefix); }));
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::string> messages_;
  bool gated_ = false;
  bool inside_ = false;
  bool released_ = false;
};

}  // namespace

REX_TEST_CASE("registry: a load of a case variant of a path being loaded is refused",
              "[kernel][module][case]") {
  using namespace std::chrono_literals;
  KernelFixture fixture;
  rex::Logger* logger = &REX_LOGGER();
  REQUIRE(logger);
  GateSink sink;
  auto sink_guard = logger->AddSink(sink);
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& modules = c.GetRuntime().GetModuleRegistry();
    auto first_done = std::make_shared<std::promise<bool>>();
    auto second_done = std::make_shared<std::promise<bool>>();
    auto first_future = first_done->get_future();
    auto second_future = second_done->get_future();
    const u32 first = c.Spawn([&](Caller&) {
      first_done->set_value(static_cast<bool>(modules.LoadUserModule("game:\\Mod.xex")));
    });
    const bool inside = sink.WaitInside();
    std::atomic<bool> second_running{false};
    const u32 second = c.Spawn([&](Caller&) {
      second_running = true;
      second_done->set_value(static_cast<bool>(modules.LoadUserModule("game:\\MOD.XEX")));
    });
    const auto running_by = std::chrono::steady_clock::now() + 5s;
    while (!second_running && std::chrono::steady_clock::now() < running_by) {
      std::this_thread::yield();
    }
    CHECK(second_running);
    std::this_thread::sleep_for(500ms);
    sink.Release();
    CHECK(first_future.wait_for(10s) == std::future_status::ready);
    CHECK(second_future.wait_for(10s) == std::future_status::ready);
    CHECK(inside);
    c.Kernel("NtClose", {first});
    c.Kernel("NtClose", {second});
  });
  sink_guard.Reset();
  CHECK(sink.Count("LoadUserModule: 'game:\\MOD.XEX' already being loaded") == 1);
  CHECK(sink.Count("File game:\\Mod.xex was not found") == 1);
}
