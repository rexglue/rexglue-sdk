/**
 * @file        xam/xam_exports.h
 * @brief       The XAM export bodies and the interface that serves them
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>
#include <string_view>

#include <rex/module.h>
#include <rex/ppc/recompiled_code.h>

namespace rex::xam {

/** One implemented XAM export. */
struct XAMExport {
  std::string_view name; /**< The export symbol, such as __imp__XamGetSystemVersion. */
  PPCFunc* function;     /**< The body the kernel symbol forwards to. */
};

/**
 * The bodies of the XAM exports. The kernel binds its XAM export symbols to them. A module can
 * serve it. Only the app and the kernel find it.
 */
REX_DECLARE_PRIVATE_INTERFACE(IXAMExports, 1)
  virtual ~IXAMExports() = default;

  /**
   * Lists every implemented export.
   */
  [[nodiscard]] virtual std::span<const XAMExport> GetExports() const = 0;
};

}  // namespace rex::xam
