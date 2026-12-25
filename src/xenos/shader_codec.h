/**
 * @file        xenos/shader_codec.h
 * @brief       Decodes the smol-v modules of the shader cache
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>

#include <rex/types.h>

namespace rex::xenos {

/**
 * Returns the size of the SPIR-V module that a smol-v module decodes to.
 *
 * @param module The bytes of one smol-v module.
 * @return The size in bytes, or 0 when the header of the module is malformed.
 */
[[nodiscard]] u64 GetModuleDecodedSize(std::span<const u8> module);

/**
 * Decodes a smol-v module into a SPIR-V module.
 *
 * @param module The bytes of one smol-v module.
 * @param out Receives the SPIR-V module. Its size is the size GetModuleDecodedSize returns.
 * @return True when the module decoded. A failed decode can write part of out.
 */
[[nodiscard]] bool DecodeModule(std::span<const u8> module, std::span<u8> out);

}  // namespace rex::xenos
