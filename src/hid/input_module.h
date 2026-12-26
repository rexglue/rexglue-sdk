/**
 * @file        hid/input_module.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>
#include <vector>

#include <rex/app_info.h>
#include <rex/hid/input_driver.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/settings_registry.h>

#include "hid/input_system.h"

namespace rex::hid {

/** Serves the input system and loads the driver modules that hid.drivers lists. */
class InputModule final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kInput)
  REX_SERVES_FROM(GetOrCreateSystem(), ::rex::hid::IInputSystem)
  REX_NEEDS(IAppInfo, ISettingsRegistry, ILogger)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> PreInit(IModuleManager& modules) override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

 private:
  InputSystem& GetOrCreateSystem();

  const rex::AppSysRequirements* needs_ = nullptr;
  std::unique_ptr<InputSystem> system_;
  bool retired_ = false;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  std::vector<IInputDriver*> drivers_;
};

}  // namespace rex::hid
