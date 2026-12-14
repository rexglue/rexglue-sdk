/**
 * @file        gpu/xenos/vulkan/guest_dynamic_state.h
 * @brief       The dynamic states of Vulkan guest draw pipelines.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>

#include <rex/types.h>

// The same core header configuration as gpu/xenos/host/vulkan/api.h, without the platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan_core.h>

namespace rex::gpu::vulkan {

struct GuestDynamicStates {
  std::array<VkDynamicState, 7> states;
  u32 count = 0;

  bool Contains(VkDynamicState state) const {
    return std::find(states.begin(), states.begin() + count, state) != states.begin() + count;
  }
};

/**
 * The dynamic states of a guest pipeline. Host render targets add depth bias, and with
 * rasterization the blend constants and stencil masks and references of the fragment states.
 */
inline GuestDynamicStates GetGuestDynamicStates(bool fragment_shader_interlock,
                                                bool rasterizer_discard) {
  GuestDynamicStates dynamic_states;
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_SCISSOR;
  if (fragment_shader_interlock) {
    return dynamic_states;
  }
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
  if (rasterizer_discard) {
    return dynamic_states;
  }
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
  dynamic_states.states[dynamic_states.count++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
  return dynamic_states;
}

}  // namespace rex::gpu::vulkan
