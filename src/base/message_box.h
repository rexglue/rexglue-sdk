/**
 * @file        base/message_box.h
 * @brief       The native message box behind rex::ShowMessageBox
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string_view>

#include <rex/platform/process.h>

namespace rex::detail {

/**
 * Shows the message box of the platform, or writes to stderr on POSIX.
 *
 * @param type The icon and severity.
 * @param message The UTF-8 text.
 */
void ShowNativeMessageBox(MessageBoxType type, std::string_view message);

}  // namespace rex::detail
