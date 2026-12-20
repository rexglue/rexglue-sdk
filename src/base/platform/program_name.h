/**
 * @file        base/platform/program_name.h
 * @brief       The name of the running program for log files and crash reports
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string>

#include <rex/platform.h>

namespace rex::platform::detail {

/**
 * Returns the name of the running program. It is the stem of GetExecutablePath, and in an Android
 * app the package name of the process, as the executable there is the system app_process.
 *
 * @return The name, or empty when the host reports neither.
 */
[[nodiscard]] std::string GetProgramName();

/**
 * Returns the folder the running program keeps its files in when no app sets app.root. It is
 * GetAppRoot for GetProgramName, or GetExecutableFolder when GetAppRoot is empty.
 */
[[nodiscard]] REX_API std::filesystem::path GetProgramRoot();

}  // namespace rex::platform::detail
