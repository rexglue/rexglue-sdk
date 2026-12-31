/**
 * @file        app_info.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <string_view>

#include <rex/module.h>

namespace rex {

REX_DECLARE_INTERFACE(IAppInfo, 4)
  virtual std::string_view GetAppName() const = 0;

  /** Returns the title for a window that opens while ui.window_title is empty. */
  virtual std::string GetWindowTitle() = 0;
};

}  // namespace rex
