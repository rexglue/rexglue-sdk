/**
 * @file        tests/unit/kernel/title_fixture.h
 * @brief       TitleRuntime fixtures with the runtime settings registered
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"
#include "object_app.h"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>

#include <rex/cli.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>

#include "codegen/tool_runtime.h"
#include "kernel/settings_access.h"
#include "kernel/title_image.h"
#include "temp_folder.h"
#include "test_memory.h"

namespace rex::test {

/** Runs rex::Init with the default modules, so a TitleRuntime finds the kernel module running. */
struct KernelHostApp final : rex::test::ObjectApp<codegen::ToolApp> {
  using ObjectApp::ObjectApp;

  IInterfaceFactory& GetPrivateFactory() { return GetPrivateInterfaceFactory(); }
};

struct KernelHost {
  explicit KernelHost(const std::filesystem::path& root) : app("kernel_host", root) {
    REQUIRE(app.Init(CLIArgList::Parse(std::span<const std::string>{})));
  }

  ~KernelHost() { app.Shutdown(); }

  KernelHostApp app;
};

/** Returns every setting of an owner to its default. */
inline void ResetOwnedSettings(SettingOwner& owner) {
  for (SettingBase* setting : owner.GetOwnedSettings()) {
    INFO(setting->GetName());
    CHECK(setting->Reset());
  }
}

/**
 * Returns every title path to its default. The kernel module owns the paths and keeps their values
 * when an app ends, so a path an app set in OnConfigure is still set for the next test.
 */
inline void ResetTitlePaths() {
  ResetOwnedSettings(kernel::GetTitlePaths());
}

/** Returns the title paths and runtime settings to their defaults, where a title test starts. */
inline void ResetTitleSettings() {
  ResetTitlePaths();
  ResetOwnedSettings(kernel::GetRuntimeSettings());
}

/** Runs the kernel module and restores the runtime settings when it ends. */
struct TitleBoot {
  /**
   * @param title_on_disk True writes a title the image loads, false loads no title file.
   * @param adjust Sets settings before the first Load.
   */
  explicit TitleBoot(bool title_on_disk = false, const std::function<void()>& adjust = nullptr)
      : folder("rex_title_boot_") {
    ReleaseTestMemory();
    ResetTitleSettings();
    if (title_on_disk) {
      WriteTitle(folder.path / "game");
      REQUIRE(kernel::GetTitlePaths().game_root.Set(folder.path / "game"));
    } else {
      REQUIRE(kernel::GetTitlePaths().entry.Set(""));
    }
    if (adjust) {
      adjust();
    }
  }

  ~TitleBoot() {
    try {
      ResetTitleSettings();
    } catch (const std::exception& error) {
      std::fprintf(stderr, "title settings reset failed, %s\n", error.what());
    }
  }

  TempFolder folder;
  KernelHost host{folder.path};
};

/** A loaded runtime over an image, tool mode when there is no image. */
struct LoadedTitle : TitleBoot {
  explicit LoadedTitle(const ppc::PPCImage* image = nullptr, bool title_on_disk = false,
                       const std::function<void()>& adjust = nullptr)
      : TitleBoot(title_on_disk, adjust) {
    if (image) {
      code.emplace("test_code", *image);
      UseImage(runtime, *code);
    }
    const auto loaded = runtime.Load();
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded);
  }

  ~LoadedTitle() { runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit); }

  std::optional<rex::kernel::RecompiledModule> code;
  rex::kernel::TitleRuntime runtime;
};

}  // namespace rex::test
