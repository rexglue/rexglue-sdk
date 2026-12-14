/**
 * @file        tests/unit/gpu/vulkan_guest_dynamic_state_test.cpp
 * @brief       The dynamic states of Vulkan guest draw pipelines.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include "gpu/xenos/vulkan/guest_dynamic_state.h"

using rex::gpu::vulkan::GetGuestDynamicStates;
using rex::gpu::vulkan::GuestDynamicStates;

namespace {

std::vector<VkDynamicState> List(const GuestDynamicStates& dynamic_states) {
  return {dynamic_states.states.begin(), dynamic_states.states.begin() + dynamic_states.count};
}

}  // namespace

REX_TEST_CASE(
    "A rasterizing Vulkan guest pipeline with host render targets has every dynamic state",
    "[gpu][vulkan]") {
  const GuestDynamicStates dynamic_states = GetGuestDynamicStates(false, false);
  CHECK(List(dynamic_states) ==
        std::vector<VkDynamicState>{
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE});
  CHECK(dynamic_states.Contains(VK_DYNAMIC_STATE_STENCIL_REFERENCE));
}

REX_TEST_CASE("A Vulkan guest pipeline with rasterizer discard has no fragment dynamic state",
              "[gpu][vulkan]") {
  // Blend constants and stencil masks and references belong to the fragment output and fragment
  // shader states, which a pipeline with rasterizer discard does not have.
  const GuestDynamicStates dynamic_states = GetGuestDynamicStates(false, true);
  CHECK(List(dynamic_states) == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT,
                                                            VK_DYNAMIC_STATE_SCISSOR,
                                                            VK_DYNAMIC_STATE_DEPTH_BIAS});
  CHECK_FALSE(dynamic_states.Contains(VK_DYNAMIC_STATE_BLEND_CONSTANTS));
  CHECK_FALSE(dynamic_states.Contains(VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK));
  CHECK_FALSE(dynamic_states.Contains(VK_DYNAMIC_STATE_STENCIL_WRITE_MASK));
  CHECK_FALSE(dynamic_states.Contains(VK_DYNAMIC_STATE_STENCIL_REFERENCE));
}

REX_TEST_CASE("A Vulkan guest pipeline on the interlock has only the viewport and the scissor",
              "[gpu][vulkan]") {
  for (bool rasterizer_discard : {false, true}) {
    CAPTURE(rasterizer_discard);
    CHECK(List(GetGuestDynamicStates(true, rasterizer_discard)) ==
          std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});
  }
}
