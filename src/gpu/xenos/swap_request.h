/**
 * @file        gpu/xenos/swap_request.h
 * @brief       The front buffer that a swap shows.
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

namespace rex::gpu {

struct SwapRequest {
  u32 frontbuffer_ptr = 0;
  u32 width = 0;
  u32 height = 0;
  xenos::FrontBufferColorSpace color_space = xenos::FrontBufferColorSpace::kRGB;
};

}  // namespace rex::gpu
