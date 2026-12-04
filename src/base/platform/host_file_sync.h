/**
 * @file        base/platform/host_file_sync.h
 * @brief       Host calls WriteHostFile needs to write a file safely, and its flushing form
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string_view>
#include <system_error>

#include <rex/result.h>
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
 * @param write_through True to return only after Windows writes the move to the storage device.
 * @return The host error, or no error when the file moved.
 */
[[nodiscard]] std::error_code ReplaceHostFile(const std::filesystem::path& from,
                                              const std::filesystem::path& to, bool write_through);

/**
 * Replaces a host file with text as WriteHostFile does, and writes the new file to the storage
 * device before the replace, so a crash leaves the old file or the new one. The flush makes it
 * slower than WriteHostFile.
 *
 * @param path The file to replace.
 * @param text The new contents.
 * @return An IO error when a folder, the temporary file, the flush or the rename fails.
 */
[[nodiscard]] Result<void> WriteHostFileToDisk(const std::filesystem::path& path,
                                               std::string_view text);

/**
 * Returns the identifier of the calling process.
 *
 * @return The process identifier.
 */
[[nodiscard]] u32 GetHostProcessId();

}  // namespace rex::platform::detail
