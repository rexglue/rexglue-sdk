/**
 * @file        gpu/xenos/vulkan/resolve_fixed16_unpack.h
 * @brief       16-bit fixed EDRAM unpack scale of the prebuilt full resolve shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <span>
#include <vector>

#include <SPIRV/spirv.hpp>

#include <rex/types.h>

namespace rex::gpu::vulkan {

/** Scale of the 16-bit fixed EDRAM unpack in the prebuilt full resolve shaders. */
inline constexpr f32 kResolveFixed16UnpackScale = 32.0f / 32767.0f;
/** The unpack scale of 10 fraction bits. */
inline constexpr f32 kResolveFixed16UnpackScaleS5Point10 = 1.0f / 1024.0f;

/**
 * Replaces the 32-bit float constant kResolveFixed16UnpackScale of a full resolve shader with
 * kResolveFixed16UnpackScaleS5Point10, so it unpacks 16-bit fixed EDRAM components with 10 fraction
 * bits. The clamp to -32 after the unpack then changes nothing.
 *
 * @return How many constants were replaced.
 */
inline u32 PatchResolveFixed16UnpackScale(std::span<u32> words) {
  const u32 old_bits = std::bit_cast<u32>(kResolveFixed16UnpackScale);
  const u32 new_bits = std::bit_cast<u32>(kResolveFixed16UnpackScaleS5Point10);
  // Types precede the constants of them.
  std::vector<u32> float32_types;
  u32 replaced = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count || word_count > words.size() - i) {
      break;
    }
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::OpTypeFloat && word_count >= 3 && words[i + 2] == 32) {
      float32_types.push_back(words[i + 1]);
    } else if (op == spv::OpConstant && word_count == 4 && words[i + 3] == old_bits &&
               std::ranges::find(float32_types, words[i + 1]) != float32_types.end()) {
      words[i + 3] = new_bits;
      ++replaced;
    }
    i += word_count;
  }
  return replaced;
}

}  // namespace rex::gpu::vulkan
