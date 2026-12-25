/**
 * @file        rex/zstd.h
 * @brief       Decodes zstd frames
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>

#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::zstd {

/**
 * Returns the decoded size stored in the header of a zstd data frame.
 *
 * @param frame The bytes of one zstd data frame.
 * @return The decoded size, or a kFormat error when the bytes are not a zstd frame, are a
 *         skippable frame, or have a header that holds no decoded size.
 */
[[nodiscard]] REX_API Result<u64> GetDecompressedSize(std::span<const u8> frame);

/**
 * Decodes one zstd data frame, and checks its checksum when the frame has one.
 *
 * @param frame The bytes of exactly one zstd data frame.
 * @param out Receives the decoded bytes. Its size is the decoded size of the frame.
 * @return A kFormat error when the bytes are a skippable frame or hold more than one frame, or when
 *         the frame does not decode or decodes to a size other than the size of out.
 */
[[nodiscard]] REX_API Result<void> Decompress(std::span<const u8> frame, std::span<u8> out);

}  // namespace rex::zstd
