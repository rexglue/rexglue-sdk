/**
 * @file        kernel/section_digest.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <format>
#include <string>

#include <rex/types.h>

namespace rex::kernel {

/**
 * Formats a section digest as lowercase hex text.
 *
 * @param digest The digest bytes.
 * @return 40 hex digits.
 */
inline std::string FormatSectionDigest(const std::array<u8, 0x14>& digest) {
  std::string text;
  for (const u8 byte : digest) {
    text += std::format("{:02x}", byte);
  }
  return text;
}

}  // namespace rex::kernel
