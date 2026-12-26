/**
 * @file        ui/ui_module.h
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

#include "ui/ui_system.h"

namespace rex::ui {

/** Serves the UI system and its control interface, and selects the drivers at Init. */
class UIModule final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kUI)
  REX_SERVES_FROM(GetOrCreateSystem(), ::rex::ui::IUISystem, ::rex::ui::IUIControl,
                  ::rex::IUIThread)
  REX_NEEDS(IDriverContext, IAppInfo, ISettingsRegistry, ILogger)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

 private:
  UISystem& GetOrCreateSystem();

  const rex::AppSysRequirements* needs_ = nullptr;
  IAppInfo* info_ = nullptr;
  std::unique_ptr<UISystem> system_;
  bool retired_ = false;
  IInterfaceFactory* factory_ = nullptr;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  IDriverContext* context_ = nullptr;
  std::unique_ptr<IDriver> driver_;
};

}  // namespace rex::ui
