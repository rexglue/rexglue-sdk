/**
 * @file        rexglue/command/package_registry.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>

namespace rexglue::cli {

/**
 * Checks the Unix installer location and the CMake user package registry.
 *
 * @param prefix The install folder of the SDK.
 * @return True when CMake can find the folder through one of these locations.
 */
[[nodiscard]] bool IsPackageDiscoverable(const std::filesystem::path& prefix);

}  // namespace rexglue::cli
