/**
 * @file        xenos/shader_codec.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "xenos/shader_codec.h"

#include <stdint.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

// clang-format off
namespace {
#include "smolv.cpp"  // NOLINT(bugprone-suspicious-include): smol-v provides its code as a .cpp only
}  // namespace
// clang-format on

namespace rex::xenos {

u64 GetModuleDecodedSize(std::span<const u8> module) {
  return smolv::GetDecodedBufferSize(module.data(), module.size());
}

bool DecodeModule(std::span<const u8> module, std::span<u8> out) {
  return smolv::Decode(module.data(), module.size(), out.data(), out.size());
}

}  // namespace rex::xenos
