/**
 * @file        tests/unit/gpu/xenos_provider_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rex/app/app.h>
#include <rex/app_info.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/platform.h>
#include <rex/platform/native_window.h>

#include "base/module_group.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/immediate_drawer.h"
#include "gpu/xenos/host/presenter.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"

namespace {

class FakeAppInfo final : public rex::IAppInfo {
 public:
  const rex::AppSysRequirements& GetRequirements() const override { return needs; }
  std::string_view GetAppName() const override { return "xenos_provider_test"; }

  rex::AppSysRequirements needs;
};

struct GraphicsGroup {
  FakeAppInfo info;
  rex::ModuleGroup group;

  GraphicsGroup() {
    group.Serve(static_cast<rex::IAppInfo&>(info), rex::IAppInfo::kInterface);
    REQUIRE(group.Load("rexgpu").has_value());
  }
};

/** A host device that builds no presenter. */
class NoPresenterDevice final : public rex::gpu::GraphicsProvider {
 public:
  std::unique_ptr<rex::gpu::Presenter> CreatePresenter(
      const rex::gpu::XenosGraphicsDriverBase&, rex::gpu::Presenter::HostGPULossCallback) override {
    return nullptr;
  }
  std::unique_ptr<rex::gpu::OverlayDrawer> CreateImmediateDrawer() override { return nullptr; }
};

class NoPresenterDriver final : public rex::gpu::XenosGraphicsDriverBase {
 private:
  rex::Result<void> CreateProvider(bool) override {
    provider_ = std::make_unique<NoPresenterDevice>();
    return rex::Ok();
  }
  std::unique_ptr<rex::gpu::CommandProcessor> CreateCommandProcessor() override { return nullptr; }
};

rex::NativeWindow FakeWindow() {
  static int handle = 0;
  rex::NativeWindow window;
  window.type = rex::NativeWindow::Type::kWin32;
  window.window = &handle;
  return window;
}

}  // namespace

REX_TEST_CASE("each Xenos module serves its graphics driver", "[gpu][xenos]") {
  std::vector<std::string_view> names = {"xenos-null", "xenos-vulkan"};
#if REX_PLATFORM_WIN32
  names.push_back("xenos-d3d12");
#endif
  for (const std::string_view name : names) {
    INFO(name);
    GraphicsGroup graphics;
    rex::ModuleGroup& group = graphics.group;
    REQUIRE(group.Load(std::format("rexgpu-{}", name)).has_value());
    REQUIRE(group.Connect().has_value());
    const std::vector<rex::gpu::IGraphicsDriver*> drivers =
        group.FindAll<rex::gpu::IGraphicsDriver>();
    REQUIRE(drivers.size() == 1);
    CHECK(drivers.front()->RequireVulkanSurface() == (name == "xenos-vulkan"));
  }
}

REX_TEST_CASE("a failed presenter keeps the host device", "[gpu][xenos]") {
  NoPresenterDriver driver;
  REQUIRE(driver.Init(true));
  CHECK_FALSE(driver.SetSurface(FakeWindow()));
  CHECK(driver.GetProvider() != nullptr);
  driver.Shutdown();
  CHECK(driver.GetProvider() == nullptr);
}

REX_TEST_CASE("a driver without presentation refuses a window", "[gpu][xenos]") {
  NoPresenterDriver driver;
  REQUIRE(driver.Init(false));
  CHECK_FALSE(driver.SetSurface(FakeWindow()));
  driver.Shutdown();
}
