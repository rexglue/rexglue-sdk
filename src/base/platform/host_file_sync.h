/**
 * @file        base/platform/host_file_sync.h
 * @brief       Host calls WriteHostFile needs to write a file safely
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <system_error>

#include <rex/types.h>

namespace rex::platform::detail {

/**
 * Writes the data of a closed file to the storage device.
 *
 * @param path The file to flush.
 * @return True when the host flushed the file.
 */
[[nodiscard]] bool FlushHostFile(const std::filesystem::path& path);

/**
 * Moves a file over another path, replacing the file there. Windows refuses a replace with
 * access denied or a sharing violation while another thread replaces or opens the same target, so
 * it retries those two errors for a bounded time.
 *
 * @param from The file to move.
 * @param to The path to replace.
 * @return The host error, or no error when the file moved.
 */
[[nodiscard]] std::error_code ReplaceHostFile(const std::filesystem::path& from,
                                              const std::filesystem::path& to);

/**
 * Returns the identifier of the calling process.
 *
 * @return The process identifier.
 */
[[nodiscard]] u32 GetHostProcessId();

}  // namespace rex::platform::detail
