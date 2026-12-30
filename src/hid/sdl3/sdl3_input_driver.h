/**
 * @file        hid/sdl3/sdl3_input_driver.h
 * @brief       The SDL3 input driver module rexhid-sdl3 (private to the module)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/module.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui_thread.h>

namespace rex::hid::sdl3 {

/**
 * Pads through the SDL3 gamepad API. On Windows PadIdentity::xinput_slot is SDL's player index,
 * which SDL sets to the XInput slot for XInput pads.
 */
class SDL3InputDriver final : public Module, public IInputDriver, public SettingOwner {
 public:
  REX_MODULE_NAME(rex::modules::kInputSDL3)
  REX_SERVES(::rex::hid::IInputDriver)
  REX_REQUIRES(::rex::ISettingsRegistry, ::rex::IUIThread)

  REX_SETTING(std::filesystem::path, mappings_file, "{app.root}/gamecontrollerdb.txt",
              "SDL gamepad mappings file", kInitOnly);

  SDL3InputDriver();

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

  u64 GetDeviceRevision() const override;
  void EnumerateDevices(std::vector<PadDevice>& out) override;
  [[nodiscard]] Result<PadState> GetDeviceState(PadDeviceID id) override;
  [[nodiscard]] Result<PadCapabilities> GetDeviceCapabilities(PadDeviceID id) override;
  [[nodiscard]] u16 TakeDevicePresses(PadDeviceID id) override;
  [[nodiscard]] Result<void> SetDeviceVibration(PadDeviceID id,
                                                const PadVibration& vibration) override;

 private:
  struct State;
  ISettingsRegistry* settings_ = nullptr;
  IUIThread* ui_thread_ = nullptr;
  std::shared_ptr<State> state_;
};

}  // namespace rex::hid::sdl3
