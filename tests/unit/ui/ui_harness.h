/**
 * @file        tests/unit/ui/ui_harness.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "object_app.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/platform/native_window.h>
#include <rex/cli.h>
#include <rex/hid/input_system.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/dialog.h>
#include <rex/ui/ui_system_impl.h>
#include <rex/ui/window.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

#include "../hid/input_harness.h"
#include "temp_folder.h"

namespace rex::test_ui {

struct FakeUIData {
  bool has_display = true;
  bool open_fails = false;
  bool window_open = false;
  bool focus = true;
  bool quit = false;
  bool woken = false;
  u32 width = 1280;
  u32 height = 720;
  /** The X11 window id GetNativeWindow reports, 0 for a window without a surface. */
  std::uintptr_t native_window = 0x1234;
  f32 scale = 1.0f;
  bool fullscreen = true;
  bool exclusive = false;
  i32 monitor = 0;
  u32 min_width = 0;
  u32 min_height = 0;
  ui::AspectRatio ratio = ui::AspectRatio::kStretch;
  std::string title;
  std::string opened_title;
  std::string clipboard;
  PointerMode pointer_mode = PointerMode::kFree;
  bool cursor_visible = true;
  bool text_input = false;
  bool mouse_captured = false;
  int set_fullscreen_calls = 0;
  int set_size_calls = 0;
  int wake_calls = 0;
  std::vector<platform::HostLocale> locales;
  std::vector<ui::Monitor> monitors;
  std::vector<std::string> boxes;
  u32 box_choice = 0;
  std::thread::id thread_of_last_call;
  std::function<void()> on_wake;
  std::deque<std::function<void(rex::ui::IUIEventListener&)>> script;
};

struct FakeUIState : FakeUIData {
  FakeUIState() noexcept = default;

  std::mutex mutex;
  std::condition_variable cv;
};

inline FakeUIState g_ui;

class FakeUIDriver : public Module, public rex::ui::IUIDriver {
 public:
  explicit FakeUIDriver(ModuleName name = ModuleName("rexui-fake")) : name_(name) {}

  const ModuleName& GetName() const override { return name_; }
  REX_SERVES(rex::ui::IUIDriver)

  bool HasDisplay() const override { return g_ui.has_display; }
  Result<void> OpenWindow(const rex::ui::WindowConfig& config) override {
    if (g_ui.open_fails) {
      return Err(ErrorCategory::kPlatform, "the fake window refuses to open");
    }
    g_ui.window_open = true;
    g_ui.title = config.title;
    g_ui.opened_title = config.title;
    g_ui.fullscreen = config.fullscreen;
    g_ui.exclusive = config.fullscreen_exclusive;
    g_ui.monitor = config.monitor;
    g_ui.min_width = config.min_width;
    g_ui.min_height = config.min_height;
    g_ui.ratio = config.aspect_ratio;
    g_ui.width = config.width;
    g_ui.height = config.height;
    return {};
  }
  void CloseUIWindow() override { g_ui.window_open = false; }
  void SetWindowTitle(std::string_view title) override {
    g_ui.thread_of_last_call = std::this_thread::get_id();
    g_ui.title = std::string(title);
  }
  void SetWindowSize(u32 width, u32 height) override {
    g_ui.thread_of_last_call = std::this_thread::get_id();
    ++g_ui.set_size_calls;
    g_ui.width = width;
    g_ui.height = height;
  }
  void SetWindowSizeLimits(u32 min_width, u32 min_height, ui::AspectRatio ratio) override {
    g_ui.min_width = min_width;
    g_ui.min_height = min_height;
    g_ui.ratio = ratio;
  }
  void SetFullscreen(bool fullscreen, bool exclusive, i32 monitor, u32, u32) override {
    g_ui.thread_of_last_call = std::this_thread::get_id();
    ++g_ui.set_fullscreen_calls;
    g_ui.fullscreen = fullscreen;
    g_ui.exclusive = exclusive;
    g_ui.monitor = monitor;
  }
  void RaiseWindow() override {}
  void SetCursorShape(bool visible, rex::ui::CursorShape) override {
    g_ui.cursor_visible = visible;
  }
  void SetPointerMode(PointerMode mode) override { g_ui.pointer_mode = mode; }
  void CaptureMouse(bool captured) override { g_ui.mouse_captured = captured; }
  f32 GetContentScale() const override { return g_ui.scale; }
  ui::WindowSize GetWindowSize() const override { return {g_ui.width, g_ui.height}; }
  bool HasFocus() const override { return g_ui.focus; }
  void SetTextInputActive(bool active) override { g_ui.text_input = active; }
  Result<rex::NativeWindow> GetNativeWindow() const override {
    if (!g_ui.window_open) {
      return Err<rex::NativeWindow>(ErrorCategory::kNotFound, "closed");
    }
    rex::NativeWindow window;
    if (g_ui.native_window != 0) {
      window.type = rex::NativeWindow::Type::kX11;
      // NOLINTNEXTLINE(performance-no-int-to-ptr): the fake window id is not an address
      window.window = reinterpret_cast<void*>(g_ui.native_window);
    }
    return window;
  }
  bool WaitEvents(rex::ui::IUIEventListener& listener, u32 timeout_ms) override {
    std::deque<std::function<void(rex::ui::IUIEventListener&)>> batch;
    {
      std::unique_lock lock(g_ui.mutex);
      if (g_ui.script.empty() && !g_ui.woken && timeout_ms > 0) {
        g_ui.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [] { return !g_ui.script.empty() || g_ui.woken; });
      }
      g_ui.woken = false;
      batch.swap(g_ui.script);
    }
    for (auto& step : batch) {
      step(listener);
    }
    return !g_ui.quit;
  }
  void WakeUp() override {
    if (g_ui.on_wake) {
      g_ui.on_wake();
    }
    {
      std::lock_guard lock(g_ui.mutex);
      g_ui.woken = true;
      ++g_ui.wake_calls;
    }
    g_ui.cv.notify_all();
  }
  Result<u32> ShowMessageBox(MessageBoxType, std::string_view title, std::string_view,
                             std::span<const std::string>) override {
    g_ui.boxes.emplace_back(title);
    return g_ui.box_choice;
  }
  Result<std::vector<std::filesystem::path>> ShowFileDialog(const ui::FileDialogConfig&) override {
    return std::vector<std::filesystem::path>{};
  }
  std::vector<ui::Monitor> GetMonitors() override { return g_ui.monitors; }
  std::vector<platform::HostLocale> GetPreferredLocales() override { return g_ui.locales; }
  std::string GetClipboardText() override { return g_ui.clipboard; }
  void SetClipboardText(std::string_view text) override { g_ui.clipboard = std::string(text); }

 private:
  ModuleName name_;
};

class FakeUIProvider final : public Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("fake_ui"))

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    return factory.Get<IModuleManager>()->Register(driver_);
  }

 private:
  FakeUIDriver driver_;
};

inline void Deliver(std::function<void(rex::ui::IUIEventListener&)> step) {
  {
    std::lock_guard lock(g_ui.mutex);
    g_ui.script.push_back(std::move(step));
  }
  g_ui.cv.notify_all();
}

inline void DeliverKey(InputEvent::Type type, VirtualKey key, bool repeat = false) {
  Deliver([=](rex::ui::IUIEventListener& listener) {
    InputEvent event{.type = type, .key = key, .repeat = repeat};
    listener.OnInputEvent(event);
  });
}

inline void DeliverMouseButton(InputEvent::Type type, MouseButton button) {
  Deliver([=](rex::ui::IUIEventListener& listener) {
    InputEvent event{.type = type, .button = button, .x = 4.0f, .y = 4.0f};
    listener.OnInputEvent(event);
  });
}

inline void DeliverWheelTurn(f32 detents) {
  Deliver([=](rex::ui::IUIEventListener& listener) {
    InputEvent event{.type = InputEvent::Type::kWheel, .x = 4.0f, .y = 4.0f, .scroll_y = detents};
    listener.OnInputEvent(event);
  });
}

inline void DeliverWheel(i32 detents) {
  DeliverWheelTurn(static_cast<f32>(detents));
}

inline void DeliverResize(u32 width, u32 height) {
  g_ui.width = width;
  g_ui.height = height;
  Deliver([=](rex::ui::IUIEventListener& listener) {
    ui::UISetupEvent event(ui::UIEvent::Type::kResize);
    listener.OnUIEvent(event);
  });
}

inline void DeliverFocus(bool focused) {
  g_ui.focus = focused;
  Deliver([=](rex::ui::IUIEventListener& listener) {
    ui::UISetupEvent event(ui::UIEvent::Type::kFocus);
    listener.OnUIEvent(event);
  });
}

/** An app on the fake UI driver with the real UI, input and audio systems. */
class UIApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit UIApp(bool display = true) : ObjectApp("ui_test"), display_(display) {
    static_cast<FakeUIData&>(g_ui) = FakeUIData{};
    g_ui.has_display = display;
  }

  std::string input_drivers;
  bool without_input = false;
  /** Modules the app registers after the driver modules. */
  std::vector<rex::IModule*> extra_modules;
  std::function<void(rex::ui::IUISystem&)> configure;
  std::function<void(rex::ui::IUISystem&)> body;
  std::function<void()> on_release;
  std::function<std::string()> window_title;

  Result<void> Start() { return Init(CLIArgList::Parse(std::vector<std::string>{})); }

  bool Pump() { return RunFrame(); }

  ui::IUISystemImpl* GetUIControl() {
    return GetPrivateInterfaceFactory().Get<ui::IUISystemImpl>();
  }

 protected:
  std::vector<DeclaredModule> DeclareModules() override {
    std::vector<DeclaredModule> list = ObjectApp::DeclareModules();
    if (without_input) {
      std::erase_if(
          list, [](const DeclaredModule& module) { return module.name == rex::modules::kInput; });
    }
    for (IModule* module :
         {static_cast<IModule*>(&provider_), static_cast<IModule*>(&input_provider_)}) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    for (IModule* module : extra_modules) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    if (display_) {
      list.push_back({.name = ModuleName("rexui-fake")});
    }
    if (!input_drivers.empty()) {
      list.push_back({.name = ModuleName("rexhid-fake_a"), .is_on_demand = true});
      list.push_back({.name = ModuleName("rexhid-fake_b"), .is_on_demand = true});
    }
    return list;
  }

  Result<void> OnConfigure(SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(root.SetText(SettingLayer::kTitle, folder_.path.string()));
    if (display_) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(SettingLayer::kTitle, "rexui-fake"));
    }
    if (!input_drivers.empty()) {
      test_input::g_fake = {};
      REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(SettingLayer::kTitle, input_drivers));
    }
    if (configure) {
      configure(GetUI());
    }
    return Ok();
  }

  std::string GetWindowTitle() override {
    return window_title ? window_title() : ObjectApp::GetWindowTitle();
  }

  void OnShutdownEnd() override {
    if (on_release) {
      on_release();
    }
  }

  Result<void> OnInit() override {
    if (body) {
      body(GetUI());
    }
    return Ok();
  }

 private:
  bool display_;
  test::TempFolder folder_{"rex_ui_"};
  FakeUIProvider provider_;
  test_input::FakeProvider input_provider_;
};

}  // namespace rex::test_ui
