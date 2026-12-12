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

#include <rex/module.h>

namespace rex {

/** Called by rex::UnloadToCore, rex::Stop and rex::Shutdown before they stop modules. */
REX_DECLARE_PRIVATE_INTERFACE(ICoreUnload, 1)
/**
 * Runs on the thread that called rex::UnloadToCore, rex::Stop or rex::Shutdown, before any module
 * stops.
 *
 * @param reload True for rex::UnloadToCore, false for rex::Stop and rex::Shutdown.
 */
  virtual void OnModulesStop(bool reload) = 0;
};

}  // namespace rex
