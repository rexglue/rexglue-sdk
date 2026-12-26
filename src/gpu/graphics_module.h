/**
 * @file        gpu/graphics_module.h
 * @brief       The IModule that serves the graphics system
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>

#include <rex/gpu/graphics_control.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include "gpu/graphics_system.h"

namespace rex::gpu {

/**
 * Serves the system and its control interface, loads the driver module of gpu.driver at PreInit,
 * attaches it at Init and detaches it at Shutdown.
 */
class GraphicsModule final : public Module, public IModuleEvents {
 public:
  REX_MODULE_NAME(rex::modules::kGraphics)
  REX_NEEDS(ISettingsRegistry, ILogger)
  REX_INIT_AFTER(::rex::ui::IUISystem)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> PreInit(IModuleManager& modules) override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

  std::span<const InterfaceType> GetServedInterfaces() const override;
  IInterface* QueryInterface(std::string_view name, u32 version) override;

  /** Refuses the unload of the loaded driver. */
  Result<void> CheckModuleUnload(const ModuleName& name) override;

 private:
  GraphicsSystem& GetOrCreateSystem();

  std::unique_ptr<GraphicsSystem> system_;
  bool retired_ = false;
  IInterfaceFactory* factory_ = nullptr;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  IModuleManager* modules_ = nullptr;
  IGraphicsDriver* driver_ = nullptr;
};

}  // namespace rex::gpu
