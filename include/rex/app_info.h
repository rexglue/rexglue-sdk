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

#include <string_view>

#include <rex/module.h>

namespace rex {

REX_DECLARE_INTERFACE(IAppInfo, 3)
  virtual std::string_view GetAppName() const = 0;
};

}  // namespace rex
