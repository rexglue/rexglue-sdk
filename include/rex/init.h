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
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>

namespace rex {

struct Config {
  /**
   * The module list of the program. Init starts the required modules. The core modules, which are
   * those with keep_on_reload, start before the others and run until Shutdown. The others start in
   * each run. The requirements of the modules (IModule::GetRequirements) set the start order, and
   * modules with no requirement between them start in list order. A module compiled into the
   * program that is not required starts only when it is loaded by name. The modules compiled into
   * the program must outlive the process run.
   */
  std::vector<DeclaredModule> modules;
  /**
   * Runs after every listed module connects and before any module inits, such as to set the values
   * the modules start with.
   *
   * @param factory Finds the public interfaces of the connected modules.
   * @param private_factory Finds the private interfaces, for the app only.
   * @return Ok, or the reason the program cannot start.
   */
  std::function<Result<void>(IInterfaceFactory& factory, IInterfaceFactory& private_factory)>
      on_connected;
  /**
   * False to start the modules above core without their PreInit, so they load no drivers, such as
   * for a tool run.
   */
  bool pre_init = true;
};

/**
 * Loads and connects the core modules on the first run, then loads and connects the other required
 * modules, loads the plugins, inits the core modules on the first run, calls PreInit of the modules
 * above core and inits them. A module that requires an interface only a later module serves fails
 * at Connect. A failure shuts down and disconnects the modules in reverse. A failure after
 * UnloadNonCoreModules leaves the core modules as they are. After ShutdownModules, Init runs the
 * pending Shutdown first. After UnloadNonCoreModules, Init closes the libraries of the modules that
 * unloaded, starts the modules above core again and refuses a config whose core modules differ from
 * those of the first run.
 *
 * @return Success, or the reason a module could not load, connect or init.
 */
[[nodiscard]] REX_API Result<void> Init(const Config& config);

/**
 * Unloads a loaded title with TitleUnloadReason::kReload, then shuts down and disconnects every
 * module above core, in reverse order, makes AppInterfaces::Get return null, stops the timer queue
 * and lifts the init-only freeze of the settings. With a launched title it must run on the UI
 * thread. The libraries of those modules stay loaded until the next Init or Shutdown closes them.
 * The core modules, the crash reporter, the timer resolution, the profiler, every setting value and
 * the open log file stay. Does nothing before Init, after ShutdownModules or when called again.
 */
REX_API void UnloadNonCoreModules();

/**
 * Unloads a loaded title with TitleUnloadReason::kAppStop, then shuts down and disconnects every
 * module in reverse order and makes AppInterfaces::Get return null. With a launched title it must
 * run on the UI thread. The libraries, settings and logger stay open until Shutdown. Does nothing
 * when called again or before Init.
 */
REX_API void ShutdownModules();

/** Runs ShutdownModules if needed, unloads the modules and ends the settings and logger sessions.
 */
REX_API void Shutdown();

}  // namespace rex
