/**
 * @file        tests/unit/gpu/vulkan_interlock_render_passes_test.cpp
 * @brief       Vulkan fragment shader interlock render passes by rasterization sample count.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/vulkan/interlock_render_passes.h"

using rex::gpu::vulkan::GetInterlockRenderPassCount;
using rex::gpu::vulkan::GetInterlockRenderPassIndex;
using rex::xenos::MSAASamples;

REX_TEST_CASE(
    "Vulkan interlock draws of 1x and 4x rasterization take separate render passes only without "
    "variableMultisampleRate",
    "[gpu][vulkan]") {
  CHECK(GetInterlockRenderPassCount(true) == 1);
  CHECK(GetInterlockRenderPassIndex(true, MSAASamples::k1X) == 0);
  CHECK(GetInterlockRenderPassIndex(true, MSAASamples::k2X) == 0);
  CHECK(GetInterlockRenderPassIndex(true, MSAASamples::k4X) == 0);

  CHECK(GetInterlockRenderPassCount(false) == 2);
  CHECK(GetInterlockRenderPassIndex(false, MSAASamples::k1X) == 0);
  // 2x rasterizes at 4x on the interlock path.
  CHECK(GetInterlockRenderPassIndex(false, MSAASamples::k2X) == 1);
  CHECK(GetInterlockRenderPassIndex(false, MSAASamples::k4X) == 1);
}
