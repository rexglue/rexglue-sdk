/**
 * @file        base/platform/document_android.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <span>
#include <vector>

#include <rex/platform/file.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::platform::detail {

/**
 * Opens a document of the Android file picker.
 *
 * @param uri The content URI.
 * @param mode The access mode of ContentResolver.openFileDescriptor, such as r, rw or wt.
 * @return A file descriptor the caller closes, or -1 when the app has no access, the document is
 *         gone or it cannot be read at offsets.
 */
[[nodiscard]] int OpenDocument(const std::filesystem::path& uri, const char* mode);

/** Returns the display name and size of a document, as GetHostFileInfo does. */
[[nodiscard]] Result<HostFileInfo> GetDocumentInfo(const std::filesystem::path& uri);

/** Reads a range of a document, as ReadHostFile does. */
[[nodiscard]] Result<std::vector<u8>> ReadDocument(const std::filesystem::path& uri, u64 offset,
                                                   u64 length);

/** Replaces the contents of a document. */
[[nodiscard]] Result<void> WriteDocument(const std::filesystem::path& uri,
                                         std::span<const u8> data);

}  // namespace rex::platform::detail
