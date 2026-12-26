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
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/app_info.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/settings_registry.h>

#include "hid/input_system.h"

namespace rex::hid {

/**
 * Serves the system and its control interface, selects the drivers at Init and stops them at
 * Shutdown.
 */
class InputModule final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kInput)
  REX_SERVES_FROM(GetOrCreateSystem(), ::rex::hid::IInputSystem)
  REX_NEEDS(IDriverContext, IAppInfo, ISettingsRegistry, ILogger)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

 private:
  InputSystem& GetOrCreateSystem();

  const rex::AppSysRequirements* needs_ = nullptr;
  std::unique_ptr<InputSystem> system_;
  bool retired_ = false;
  IInterfaceFactory* factory_ = nullptr;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  IDriverContext* context_ = nullptr;
  std::vector<std::unique_ptr<IDriver>> drivers_;
};

}  // namespace rex::hid
