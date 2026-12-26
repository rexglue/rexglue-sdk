/**
 * @file        tests/unit/gpu/vulkan_window_test.cpp
 * @brief       The Vulkan presenter in a window of the SDL3 UI driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <chrono>
#include <memory>
#include <string_view>

#include <SDL3/SDL_hints.h>
#include <imgui.h>

#include <rex/app_info.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/platform.h>
#include <rex/platform/native_window.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/window.h>

#include "base/module_group.h"
#include "base/module_registration.h"
#include "gpu/fake_driver_context.h"

namespace {

using namespace std::chrono_literals;

/** The color of the rectangle the tests present over the whole window. */
constexpr ImU32 kFrameColor = IM_COL32(32, 192, 64, 255);

class FakeAppInfo final : public rex::IAppInfo {
 public:
  const rex::AppSysRequirements& GetRequirements() const override { return needs; }
  std::string_view GetAppName() const override { return "vulkan_window_test"; }

  rex::AppSysRequirements needs;
};

class IgnoredEvents final : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent&) override {}
  void OnInputEvent(rex::InputEvent&) override {}
};

/** An overlay frame of one rectangle in kFrameColor over the whole window. */
struct ColorFrame {
  ColorFrame(rex::u32 width, rex::u32 height) {
    const ImVec2 size(static_cast<float>(width), static_cast<float>(height));
    list.VtxBuffer.push_back(ImDrawVert{ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), kFrameColor});
    list.VtxBuffer.push_back(ImDrawVert{ImVec2(size.x, 0.0f), ImVec2(0.0f, 0.0f), kFrameColor});
    list.VtxBuffer.push_back(ImDrawVert{size, ImVec2(0.0f, 0.0f), kFrameColor});
    list.VtxBuffer.push_back(ImDrawVert{ImVec2(0.0f, size.y), ImVec2(0.0f, 0.0f), kFrameColor});
    constexpr std::array<ImDrawIdx, 6> kIndices = {0, 1, 2, 0, 2, 3};
    for (const ImDrawIdx index : kIndices) {
      list.IdxBuffer.push_back(index);
    }
    ImDrawCmd command;
    command.ClipRect = ImVec4(0.0f, 0.0f, size.x, size.y);
    command.ElemCount = 6;
    list.CmdBuffer.push_back(command);
    data.Valid = true;
    data.CmdLists.push_back(&list);
    data.CmdListsCount = 1;
    data.TotalVtxCount = list.VtxBuffer.Size;
    data.TotalIdxCount = list.IdxBuffer.Size;
    data.DisplaySize = size;
    data.FramebufferScale = ImVec2(1.0f, 1.0f);
    data.Textures = &textures;
  }

  ImDrawList list{nullptr};
  ImVector<ImTextureData*> textures;
  ImDrawData data;
};

/** The SDL3 UI driver and the Vulkan graphics driver, loaded from their modules. */
struct WindowFixture {
  WindowFixture() {
    group.Serve(static_cast<rex::IDriverContext&>(context), rex::IDriverContext::kInterface);
    group.Serve(static_cast<rex::IAppInfo&>(info), rex::IAppInfo::kInterface);
    REQUIRE(group.Load("rexgpu").has_value());
    REQUIRE(group.Load("rexgpu-xenos-vulkan").has_value());
    REQUIRE(group.Connect().has_value());
    REQUIRE(ui_group.Load("rexui-sdl3").has_value());
    REQUIRE(ui_group.Connect().has_value());
    ui = ui_group.FindAll<rex::ui::IUIDriver>().front();
    gpu = Create<rex::gpu::IGraphicsDriver>(rex::DriverType::kGraphics, "xenos-vulkan");
    REQUIRE(gpu);
  }

  ~WindowFixture() {
    if (gpu) {
      gpu->Shutdown();
      gpu.reset();
    }
    ui_group.Shutdown();
  }

  template <typename T>
  std::unique_ptr<T> Create(rex::DriverType type, std::string_view name) {
    for (const rex::DriverRegistration* registration : rex::test::GetRegistrations(group, type)) {
      if (registration->name == name) {
        return std::unique_ptr<T>(static_cast<T*>(registration->create().release()));
      }
    }
    return nullptr;
  }

  /**
   * Opens a window on the video driver of the platform and gives it to the graphics driver.
   *
   * @return False when the host has no display or no Vulkan device.
   */
  bool OpenWindow() {
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    REQUIRE(
        REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "").has_value());
    REQUIRE(ui_group.Init().has_value());
    if (!ui->HasDisplay()) {
      return false;
    }
    rex::ui::WindowConfig config;
    config.title = "vulkan window test";
    config.width = 640;
    config.height = 480;
    config.fullscreen = false;
    config.vulkan_surface = true;
    REQUIRE(ui->OpenWindow(config).has_value());
    const rex::Result<rex::NativeWindow> window = ui->GetNativeWindow();
    REQUIRE(window.has_value());
    REQUIRE(window->type != rex::NativeWindow::Type::kNone);
#if REX_PLATFORM_ANDROID
    CHECK(window->type == rex::NativeWindow::Type::kAndroid);
#endif
    REQUIRE(gpu->Initialize(context).has_value());
    if (!gpu->SetSurface(*window)) {
      return false;
    }
    const rex::ui::WindowSize size = ui->GetWindowSize();
    width = size.width_px;
    height = size.height_px;
    gpu->ResizeSurface(width, height);
    return true;
  }

  /**
   * Presents the color frame for a time while serving the window events.
   *
   * @return The number of presents BeginPresent allowed.
   */
  int Present(std::chrono::milliseconds duration) const {
    ColorFrame frame(width, height);
    IgnoredEvents events;
    int presented = 0;
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) {
      ui->WaitEvents(events, 0);
      if (gpu->BeginPresent()) {
        gpu->RenderOverlays(frame.data);
        gpu->EndPresent();
        ++presented;
      }
    }
    return presented;
  }

  rex::test::FakeDriverContext context;
  FakeAppInfo info;
  rex::ModuleGroup group;
  rex::ModuleGroup ui_group;
  rex::ui::IUIDriver* ui = nullptr;
  std::unique_ptr<rex::gpu::IGraphicsDriver> gpu;
  rex::u32 width = 0;
  rex::u32 height = 0;
};

}  // namespace

REX_TEST_CASE_METHOD(WindowFixture, "a window presents a frame of one color through Vulkan",
                     "[gpu][vulkan][window]") {
  if (!OpenWindow()) {
    SKIP("no display or no Vulkan device is available");
  }
  CHECK(width > 0);
  CHECK(height > 0);
  CHECK(Present(1000ms) > 0);
}

REX_TEST_CASE_METHOD(WindowFixture,
                     "a window presents again after its surface is lost and given back",
                     "[gpu][vulkan][window]") {
  if (!OpenWindow()) {
    SKIP("no display or no Vulkan device is available");
  }
  CHECK(Present(250ms) > 0);

  REQUIRE(gpu->SetSurface(rex::NativeWindow{}).has_value());
  CHECK_FALSE(gpu->BeginPresent());

  const rex::Result<rex::NativeWindow> window = ui->GetNativeWindow();
  REQUIRE(window.has_value());
  REQUIRE(gpu->SetSurface(*window).has_value());
  CHECK(Present(250ms) > 0);
}
