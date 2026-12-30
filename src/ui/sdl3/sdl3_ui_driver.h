/**
 * @file        ui/sdl3/sdl3_ui_driver.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>

#include <rex/module.h>
#include <rex/platform/native_window.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/dialog.h>
#include <rex/ui/window.h>
#include <rex/ui/ui_event.h>

namespace rex::ui::sdl3 {

class SDL3UIDriver final : public Module, public IUIDriver, public SettingOwner {
 public:
  REX_MODULE_NAME(rex::modules::kUISDL3)
  REX_SERVES(::rex::ui::IUIDriver)
  REX_REQUIRES(::rex::ISettingsRegistry)

  REX_SETTING(std::string, video_driver, "",
              "SDL video driver. When empty, SDL chooses its default. With dummy, the driver runs "
              "with no display",
              kInitOnly);

  SDL3UIDriver();
  ~SDL3UIDriver() override;

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

  bool HasDisplay() const override;
  [[nodiscard]] Result<void> OpenWindow(const WindowConfig& config) override;
  void CloseUIWindow() override;
  void SetWindowTitle(std::string_view title) override;
  void SetWindowSize(u32 width, u32 height) override;
  void SetWindowSizeLimits(u32 min_width, u32 min_height, AspectRatio ratio) override;
  void SetFullscreen(bool fullscreen, bool exclusive, i32 monitor, u32 mode_width,
                     u32 mode_height) override;
  void RaiseWindow() override;
  void SetCursorShape(bool visible, CursorShape shape) override;
  void SetPointerMode(PointerMode mode) override;
  void CaptureMouse(bool captured) override;
  f32 GetContentScale() const override;
  WindowSize GetWindowSize() const override;
  bool HasFocus() const override;
  void SetTextInputActive(bool active) override;
  [[nodiscard]] Result<NativeWindow> GetNativeWindow() const override;
  bool WaitEvents(IUIEventListener& listener, u32 timeout_ms) override;
  void WakeUp() override;
  [[nodiscard]] Result<u32> ShowMessageBox(MessageBoxType type, std::string_view title,
                                           std::string_view body,
                                           std::span<const std::string> buttons) override;
  [[nodiscard]] Result<std::vector<std::filesystem::path>> ShowFileDialog(
      const FileDialogConfig& config) override;
  std::vector<Monitor> GetMonitors() override;
  std::vector<platform::HostLocale> GetPreferredLocales() override;
  std::string GetClipboardText() override;
  void SetClipboardText(std::string_view text) override;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace rex::ui::sdl3
