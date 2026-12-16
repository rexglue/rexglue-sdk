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

#include <algorithm>
#include <utility>

#include <rex/title.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

/**
 * The rectangles of VdInitializeScalerCommandBuffer, with x and width in the high 16 bits. Without
 * a size, it shows all of the front buffer on all of the display.
 */
struct DisplayScaler {
  u32 source_xy = 0;
  u32 source_wh = 0;
  u32 output_wh = 0;

  bool operator==(const DisplayScaler&) const = default;
};

struct SwapRequest {
  u32 frontbuffer_ptr = 0;
  u32 width = 0;
  u32 height = 0;
  xenos::FrontBufferColorSpace color_space = xenos::FrontBufferColorSpace::kRGB;
  DisplayScaler scaler;
};

struct SwapRect {
  u32 x = 0;
  u32 y = 0;
  u32 width = 0;
  u32 height = 0;
};

/**
 * Returns the part of the host texture of the front buffer to show. The host size may have a
 * resolution scale and, like the guest one, padding.
 */
inline SwapRect GetSwapSourceRect(const SwapRequest& request, u32 guest_width, u32 guest_height,
                                  u32 host_width, u32 host_height) {
  auto get_range = [](u32 size, u32 source_start, u32 source_size, u32 guest_size, u32 host_size,
                      u32& start_out, u32& size_out) {
    if (!guest_size) {
      guest_size = host_size;
    }
    size = size ? std::min(size, guest_size) : guest_size;
    if (!source_size || source_start >= size) {
      source_start = 0;
      source_size = size;
    }
    const u32 source_end = source_start + std::min(source_size, size - source_start);
    auto to_host = [&](u32 position) {
      return static_cast<u32>((static_cast<u64>(position) * host_size + (guest_size >> 1)) /
                              std::max(guest_size, u32{1}));
    };
    start_out = to_host(source_start);
    size_out = std::max(to_host(source_end) - start_out, u32{1});
  };
  const DisplayScaler& scaler = request.scaler;
  SwapRect rect;
  get_range(request.width, scaler.source_xy >> 16, scaler.source_wh >> 16, guest_width, host_width,
            rect.x, rect.width);
  get_range(request.height, scaler.source_xy & 0xFFFF, scaler.source_wh & 0xFFFF, guest_height,
            host_height, rect.y, rect.height);
  return rect;
}

/** Returns the size, or the aspect ratio, to show the source at. */
inline std::pair<u32, u32> GetSwapDisplaySize(const SwapRequest& request,
                                              const VideoMode& video_mode) {
  const u32 output_width = request.scaler.output_wh >> 16;
  const u32 output_height = request.scaler.output_wh & 0xFFFF;
  if (output_width && output_height) {
    return {output_width, output_height};
  }
  return {std::max(video_mode.width, u32{1}), std::max(video_mode.height, u32{1})};
}

}  // namespace rex::gpu
