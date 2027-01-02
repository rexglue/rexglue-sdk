/**
 * @file        xbdm/xbdm_exports.h
 * @brief       The XBDM export bodies and the interface that serves them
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

namespace rex::xbdm {

/** One XBDM export body. */
struct XBDMExport {
  std::string_view name; /**< The export symbol, such as __imp__DmGo. */
  PPCFunc* function;     /**< The body the kernel symbol forwards to. */
};

/**
 * The bodies of the XBDM exports. The kernel binds its XBDM export symbols to them. A module can
 * serve it. Only the app and the kernel find it.
 */
REX_DECLARE_PRIVATE_INTERFACE(IXBDMExports, 1)
  virtual ~IXBDMExports() = default;

  /**
   * Lists every export body.
   */
  [[nodiscard]] virtual std::span<const XBDMExport> GetExports() const = 0;
};

}  // namespace rex::xbdm
