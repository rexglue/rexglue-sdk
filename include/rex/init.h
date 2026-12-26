/**
 * @file        init.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <string>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>

namespace rex {

struct Config {
  /**
   * The core modules, such as rexfilesystem. They stay loaded, connected and inited until Shutdown
   * and load once, before code_modules. The needs of the modules (IModule::GetNeeds) set their
   * start order, and modules with no need between them start in list order. A core code module
   * with the same name takes the place of the library. A later Init after UnloadToCore lists the
   * same names.
   */
  std::vector<ModuleName> core_modules;
  /**
   * Modules compiled into the program that stay loaded, connected and inited until Shutdown. One
   * named in core_modules takes that position. The others go before the first core module. The
   * modules must outlive the process run, and a later Init after UnloadToCore lists the same
   * modules. The needs of the modules (IModule::GetNeeds) set their start order, and modules with
   * no need between them start in list order.
   */
  std::vector<IModule*> core_code_modules;
  /**
   * The module libraries to load after the core modules, such as rexhid. A code module with the
   * same name takes the place of the library. The needs of the modules (IModule::GetNeeds) set
   * their start order, and modules with no need between them start in list order.
   */
  std::vector<ModuleName> modules;
  /**
   * Modules compiled into the program. They go after the core modules and before the libraries.
   * One named in modules takes that position. The needs of the modules (IModule::GetNeeds) set
   * their start order, and modules with no need between them start in list order.
   */
  std::vector<IModule*> code_modules;
  /**
   * Runs after every listed module connects and before any module inits. Returns the plugin
   * libraries to load next, such as the drivers the settings select. Empty for none.
   *
   * @param factory Finds the public interfaces of the connected modules.
   * @param private_factory Finds the private interfaces, for the app only.
   * @return The plugin library names, or the reason the program cannot start.
   */
  std::function<Result<std::vector<std::string>>(IInterfaceFactory& factory,
                                                 IInterfaceFactory& private_factory)>
      select_plugins;
};

/**
 * Loads and connects the core modules once, then loads and connects the listed modules in order,
 * loads the plugins, inits the core modules on the first run, calls PreInit of the modules above
 * core and inits them. A module that requires an interface only a later
 * module serves fails at Connect. A failure shuts down and disconnects the modules in reverse. A
 * failure after UnloadToCore leaves the core modules as they are. After Stop, Init runs the
 * pending Shutdown first. After UnloadToCore, Init closes the libraries of the modules that
 * unloaded, starts the modules above core again and refuses a config whose core lists differ from
 * the loaded core.
 *
 * @return Success, or the reason a module could not load, connect or init.
 */
[[nodiscard]] REX_API Result<void> Init(const Config& config);

/**
 * Unloads a loaded title with TitleUnloadReason::kReload, then shuts down and disconnects every
 * module above core, in reverse order, makes AppInterfaces::Get return null, stops the timer queue
 * and lifts the init-only freeze of the settings. With a launched title it must run on the UI
 * thread. The libraries
 * of those modules stay loaded until the next Init or Shutdown closes them. The core modules, the
 * crash reporter, the timer resolution, the profiler, every setting value and the open log file
 * stay. Does nothing before Init, after Stop or when called again.
 */
REX_API void UnloadToCore();

/**
 * Unloads a loaded title with TitleUnloadReason::kAppStop, then shuts down and disconnects every
 * module in reverse order and makes AppInterfaces::Get return null. With a launched title it must
 * run on the UI thread. The libraries, settings and logger stay open until Shutdown. Does nothing
 * when called again or before Init.
 */
REX_API void Stop();

/** Runs Stop if needed, unloads the modules and ends the settings and logger sessions. */
REX_API void Shutdown();

}  // namespace rex
