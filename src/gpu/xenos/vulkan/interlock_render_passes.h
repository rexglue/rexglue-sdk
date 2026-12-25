/**
 * @file        gpu/xenos/vulkan/interlock_render_passes.h
 * @brief       Render passes of the Vulkan fragment shader interlock path by sample count
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::gpu::vulkan {

/**
 * Number of render passes of the interlock path: one, or without variableMultisampleRate, one for
 * 1x and one for the 4x that also emulates 2x.
 */
constexpr u32 GetInterlockRenderPassCount(bool variable_multisample_rate) {
  return variable_multisample_rate ? 1 : 2;
}

/** Index of the interlock render pass for draws with the guest sample count. */
constexpr u32 GetInterlockRenderPassIndex(bool variable_multisample_rate,
                                          xenos::MSAASamples msaa_samples) {
  return !variable_multisample_rate && msaa_samples != xenos::MSAASamples::k1X ? 1 : 0;
}

}  // namespace rex::gpu::vulkan
