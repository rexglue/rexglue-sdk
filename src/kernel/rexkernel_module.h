/**
 * @file        kernel/rexkernel_module.h
 * @brief       The kernel as a module, and the services it connected to
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <span>
#include <string_view>

#include <rex/filesystem/file_system_factory.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/settings_registry.h>
#include <rex/xam/language.h>
#include <rex/xam/title_lifecycle.h>

#include "base/core_unload.h"
#include "kernel/kernel_control.h"

namespace rex::kernel {

/** The services the kernel module connected to. Each is set while the module is connected. */
struct KernelServices {
  filesystem::IFileSystemFactory* file_system = nullptr;
  xam::IXAMLanguageDetector* language = nullptr;
  xam::IXAMTitleLifecycle* xam = nullptr;
  xam::IXAMTitleServices* managers = nullptr;
  IInterfaceFactory* controls =
      nullptr; /**< The private factory the app set, null until it is set. */
  KernelSettings* kernel_settings = nullptr;
  std::function<void()> title_ended; /**< Called each time a loaded title has ended, when set. */
};

/** Returns the services of the running kernel module, or null when the module is not connected. */
const KernelServices* GetKernelServices();

/** The kernel module. The program registers one with the app or loads it from rexkernel. */
class KernelModule final : public Module,
                           public IKernelControl,
                           public ICoreUnload,
                           public IModuleEvents {
 public:
  REX_MODULE_NAME(rex::modules::kKernel)
  REX_REQUIRES(ISettingsRegistry, ILogger, ::rex::filesystem::IFileSystemFactory,
               ::rex::xam::IXAMLanguageDetector, ::rex::xam::IXAMTitleLifecycle,
               ::rex::xam::IXAMTitleServices)

  std::span<const InterfaceType> GetServedInterfaces() const override;
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;
  IInterface* QueryInterface(std::string_view name, u32 version) override;
  void SetControls(IInterfaceFactory& controls) override;

  /**
   * Unloads the loaded title before the modules stop.
   *
   * @param reload True to unload with TitleUnloadReason::kReload, false for kAppStop.
   */
  void OnModulesStop(bool reload) override;

  bool IsTitleLoaded() const override;
  void SetTitleEndHandler(std::function<void()> handler) override;
  bool IsTitleChanging() const override;

  /** Refuses the recompiled code of the loaded title. */
  Result<void> CheckModuleUnload(const ModuleName& name) override;
  /** Calls OnTitleLaunch of the module when the title launched the others. */
  Result<void> OnModuleLoad(const ModuleName& name) override;
  /** Calls OnTitleUnload of a module that got OnTitleLaunch. */
  void OnModuleUnload(const ModuleName& name) override;

 private:
  Result<void> RegisterSettings();
  void RegisterCounters();

  KernelSettings kernel_settings_;
  IInterfaceFactory* factory_ = nullptr;
  IModuleManager* modules_ = nullptr;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  bool hooks_ = false;
  bool forwards_ = false;
  bool xbdm_forwards_ = false;
};

}  // namespace rex::kernel
