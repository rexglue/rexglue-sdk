/**
 * @file        base/core_unload.h
 * @brief       Lets a module end its work before the modules stop
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>

#include <rex/module.h>

namespace rex {

/** Called by rex::UnloadNonCoreModules, rex::ShutdownModules and rex::Shutdown before they stop
 * modules. */
REX_DECLARE_PRIVATE_INTERFACE(ICoreUnload, 3)
/**
 * Runs on the thread that called rex::UnloadNonCoreModules, rex::ShutdownModules or rex::Shutdown,
 * before any module stops.
 *
 * @param reload True for rex::UnloadNonCoreModules, false for rex::ShutdownModules and
 * rex::Shutdown.
 */
  virtual void OnModulesStop(bool reload) = 0;

  /** Returns true while a title is loaded, so that the code of an unloaded module must stay. */
  virtual bool IsTitleLoaded() const = 0;

  /** Returns true while a title launches or unloads. No module unloads then. */
  virtual bool IsTitleChanging() const = 0;

  /** Gives the function to call each time a loaded title has ended. Replaces an earlier one. */
  virtual void SetTitleEndHandler(std::function<void()> handler) = 0;
};

}  // namespace rex
