/**
 * @file        src/gpu/xenos/pipeline/render_target/float16_bits.h
 * @brief       16-bit float render targets written as float16 bits through 16-bit unorm views.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>
#include <rex/xenos/format.h>

/** XenosSettings::float16_render_target_bits. */
namespace rex::gpu::float16_bits {

/** The pixel shader multiplies the float16 bits by it, and the view stores them exactly. */
inline constexpr f32 kUnorm16Scale = 1.0f / 65535.0f;

constexpr bool IsFormat(xenos::ColorRenderTargetFormat format) {
  return format == xenos::ColorRenderTargetFormat::k_16_16_FLOAT ||
         format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT;
}

/**
 * Whether a draw writes the float16 bits of a color render target: a 16-bit float target with a
 * written component and no blending (1 * source + 0 * destination).
 *
 * @param rt_write_mask The target's 4 bits of the normalized color mask.
 * @param blend_control RB_BLENDCONTROL of the target.
 */
constexpr bool IsDrawn(xenos::ColorRenderTargetFormat format, u32 rt_write_mask,
                       u32 blend_control) {
  return IsFormat(format) && (rt_write_mask & 0b1111) && (blend_control & 0x1FFF1FFF) == 0x00010001;
}

}  // namespace rex::gpu::float16_bits
