/**
 * @file        tests/unit/ppc/variants_generated/variants_tests.cpp
 * @brief       Hooks, detours and host calls against two generated variants
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <filesystem>
#include <span>
#include <tuple>
#include <string>
#include <vector>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/logger.h>
#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/image.h>
#include <rex/ppc/recompiled_code.h>

#include "demo_addresses.h"
#include "demo_init.h"
#include "kernel/test_access.h"
#include "kernel/title_fixture.h"
#include "temp_folder.h"
#include "variant_project.h"
#include "test_memory.h"

extern "C" {
REX_FUNC(global_alpha);
REX_FUNC(asia_alpha);
REX_FUNC(__imp__global_alpha);
REX_FUNC(__imp__asia_alpha);
REX_FUNC(asia_extra);
}

REX_GUEST_GLOBAL(rex::be_u32, kCounter, kCounterAddress);

namespace {

using rex::kernel::RecompiledModule;

constexpr u32 kHookValue = 7;
constexpr u32 kMidHookValue = 42;
constexpr u32 kDetourOffset = 1000;
constexpr u32 kArgument = 100;
constexpr u32 kSecondArgument = 5;

RecompiledModule& ModuleOf(std::string_view variant) {
  for (RecompiledModule* module : GetRecompiledModules()) {
    if (module->GetImage().variant == variant) {
      return *module;
    }
  }
  FAIL("no module for the variant " << variant);
  return *GetRecompiledModules().front();
}

/** Loads one variant, binds a host thread to the runtime and runs a body on it. */
template <typename Body>
void RunOnVariant(std::string_view variant, Body&& body) {
  rex::test::TempFolder folder("rex_variants_");
  rex::test::ReleaseTestMemory();
  rex::test::KernelHost host(folder.path);
  rex::kernel::TitleRuntime runtime;
  RecompiledModule& module = ModuleOf(variant);
  REQUIRE(runtime.GetTitlePaths().entry.Set(""));
  REQUIRE(runtime.SetRecompiledImageSelector([&module](const rex::kernel::RecompiledImageQuery&)
                                                 -> rex::Result<rex::kernel::IRecompiledImage*> {
    return static_cast<rex::kernel::IRecompiledImage*>(&module);
  }));
  REQUIRE(runtime.Load());
  {
    rex::kernel::ThreadState host_state(0, 0, 0, &rex::kernel::GetAddressSpace(runtime), &runtime);
    rex::kernel::ThreadState* previous = rex::kernel::ThreadState::Get();
    rex::kernel::ThreadState::Bind(&host_state);
    PPCContext& ctx = *host_state.GetContext();
    u8* base = rex::kernel::GetAddressSpace(runtime).GetVirtualMembase();
    body(ctx, base);
    rex::kernel::ThreadState::Bind(previous);
  }
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

}  // namespace

REX_TEST_CASE("A hook in a project with two variants replaces the function in each tree", "[ppc]") {
  const auto modules = GetRecompiledModules();
  REQUIRE(modules.size() == 2);
  CHECK(modules[0]->GetName() == rex::ModuleName("demo-global"));
  CHECK(modules[1]->GetName() == rex::ModuleName("demo-asia"));

  PPCContext ctx{};
  ctx.r3.u64 = 0;
  global_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == kHookValue);
  ctx.r3.u64 = 0;
  asia_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == kHookValue);
  ctx.r3.u64 = 0;
  __imp__global_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == kMidHookValue);
  ctx.r3.u64 = 0;
  __imp__asia_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == kMidHookValue);
}

REX_TEST_CASE("A detour original calls the function of the selected variant", "[ppc]") {
  for (const auto& [variant, result] :
       {std::pair<std::string_view, u32>{"global", kArgument + kSecondArgument + kDetourOffset},
        std::pair<std::string_view, u32>{"asia", kArgument + 6 + kDetourOffset}}) {
    INFO(variant);
    RunOnVariant(variant, [&](PPCContext& ctx, u8* base) {
      ctx.r3.u64 = kArgument;
      ctx.r4.u64 = kSecondArgument;
      beta(ctx, base);
      CHECK(ctx.r3.u32 == result);
    });
  }
}

REX_TEST_CASE("The Debug check of a detour finds its function with two variants", "[ppc]") {
  for (const auto& [variant, warns] : {std::pair<std::string_view, bool>{"global", true},
                                       std::pair<std::string_view, bool>{"asia", false}}) {
    INFO(variant);
    RunOnVariant(variant, [&](PPCContext&, u8*) {
      rex::log::LogCaptureSink sink;
      auto sink_guard = REX_LOGGER().AddSink(sink);
      rex::ppc::detail::CheckBoundDetourArguments("beta", &beta, 0x01, 0);
      std::vector<rex::log::CapturedMessage> messages;
      sink.CopySince(0, messages);
      sink_guard.Reset();
      const bool found =
          std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
            return message.text.contains("REX_DETOUR beta does not declare r4");
          });
      CHECK(found == warns);
    });
  }
}

REX_TEST_CASE("Unload sets every slot back to the unbound call function", "[ppc]") {
  for (RecompiledModule* module : GetRecompiledModules()) {
    const rex::ppc::PPCImage& image = module->GetImage();
    REQUIRE(image.slot_count != 0);
    CHECK(std::ranges::all_of(std::span(image.slots, image.slot_count),
                              [&](PPCFunc* slot) { return slot == image.unbound_call; }));
    RunOnVariant(image.variant, [&](PPCContext&, u8*) {
      CHECK(std::ranges::none_of(std::span(image.slots, image.slot_count),
                                 [&](PPCFunc* slot) { return slot == image.unbound_call; }));
    });
    CHECK(std::ranges::all_of(std::span(image.slots, image.slot_count),
                              [&](PPCFunc* slot) { return slot == image.unbound_call; }));
  }
}

REX_TEST_CASE("A guest global with a named address reads the selected variant's address", "[ppc]") {
  CHECK(kCounterAddress.value == 0);
  for (const auto& [variant, expected] :
       {std::pair<std::string_view, u32>{"global", rex::test::kGlobalCounterAddress},
        std::pair<std::string_view, u32>{"asia", rex::test::kAsiaCounterAddress}}) {
    INFO(variant);
    RunOnVariant(variant, [&](PPCContext&, u8*) {
      CHECK(kCounterAddress.value == expected);
      CHECK(kCounter.GetAddress() == expected);
      CHECK(rex::ppc::AddressOf(kCounterAddress) == expected);
    });
    CHECK(kCounterAddress.value == 0);
  }
}

namespace {

/** Loads the executable of a variant from a game folder. Load selects the tree by its digest. */
template <typename Body>
void RunTitle(std::string_view variant, Body&& body) {
  rex::test::TempFolder folder("rex_variants_title_");
  const std::filesystem::path game = folder.path / "game";
  std::filesystem::create_directories(game);
  std::filesystem::copy_file(
      std::filesystem::path(REX_VARIANTS_PROJECT_DIR) / (std::string(variant) + ".xex"),
      game / "default.xex");
  rex::test::ReleaseTestMemory();
  rex::test::KernelHost host(folder.path);
  rex::kernel::TitleRuntime runtime;
  REQUIRE(runtime.GetTitlePaths().game_root.Set(game));
  REQUIRE(runtime.GetTitlePaths().entry.Set("default.xex"));
  RecompiledModule* selected = nullptr;
  REQUIRE(
      runtime.SetRecompiledImageSelector([&selected](const rex::kernel::RecompiledImageQuery& query)
                                             -> rex::Result<rex::kernel::IRecompiledImage*> {
        for (RecompiledModule* module : GetRecompiledModules()) {
          if (module->GetImage().section_digest == query.section_digest) {
            selected = module;
            return static_cast<rex::kernel::IRecompiledImage*>(module);
          }
        }
        return rex::Err<rex::kernel::IRecompiledImage*>(rex::ErrorCategory::kRuntime,
                                                        "no variant has the digest");
      }));
  const auto loaded = runtime.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  REQUIRE(selected != nullptr);
  CHECK(selected->GetImage().variant == variant);
  {
    rex::kernel::ThreadState host_state(0, 0, 0, &rex::kernel::GetAddressSpace(runtime), &runtime);
    rex::kernel::ThreadState* previous = rex::kernel::ThreadState::Get();
    rex::kernel::ThreadState::Bind(&host_state);
    body(*host_state.GetContext(), rex::kernel::GetAddressSpace(runtime));
    rex::kernel::ThreadState::Bind(previous);
  }
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

}  // namespace

REX_TEST_CASE("A title with two variants runs each image with its own tree", "[ppc]") {
  for (const auto& [variant, beta_result, counter] :
       {std::tuple<std::string_view, u32, u32>{"global",
                                               kArgument + kSecondArgument + kDetourOffset,
                                               rex::test::kGlobalCounterAddress},
        std::tuple<std::string_view, u32, u32>{"asia", kArgument + 6 + kDetourOffset,
                                               rex::test::kAsiaCounterAddress}}) {
    INFO(variant);
    RunTitle(variant, [&](PPCContext& ctx, rex::kernel::GuestAddressSpace& memory) {
      u8* base = memory.GetVirtualMembase();
      ctx.r3.u64 = 0;
      alpha(ctx, base);
      CHECK(ctx.r3.u32 == kHookValue);

      ctx.r3.u64 = 0;
      __imp__alpha(ctx, base);
      CHECK(ctx.r3.u32 == kMidHookValue);

      ctx.r3.u64 = kArgument;
      ctx.r4.u64 = kSecondArgument;
      beta(ctx, base);
      CHECK(ctx.r3.u32 == beta_result);

      CHECK(kCounter.GetAddress() == counter);
      rex::be_u32* value = kCounter.GetHost();
      CHECK(value == memory.TranslateVirtual<rex::be_u32*>(counter));

      if (variant == "asia") {
        ctx.r3.u64 = 0;
        asia_extra(ctx, base);
        CHECK(ctx.r3.u32 == 9);
      }
    });
  }
}
