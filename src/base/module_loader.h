/**
 * @file        base/module_loader.h
 * @brief       Adds modules to the module group of the running app
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/module.h>
#include <rex/result.h>

namespace rex {

/** Adds modules to the module group of the running app. Only the app takes it. */
REX_DECLARE_PRIVATE_INTERFACE(IModuleLoader, 1)
/**
 * Adds a module compiled into the program after every module in the group. In a running group
 * it connects and inits immediately, and fails for a module name it starts after that no connected
 * module has. It shuts down and disconnects before the modules added before it. Call it from one
 * thread at a time.
 *
 * @param module The module. It must have static storage duration.
 * @return Ok, or the error of its Connect or Init. A module that fails is not in the group.
 */
  [[nodiscard]] virtual Result<void> Add(IModule& module) = 0;
};

}  // namespace rex
