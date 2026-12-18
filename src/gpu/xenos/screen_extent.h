/**
 * @file        gpu/xenos/screen_extent.h
 * @brief       Screen extent reports (SCREEN_EXT_INIT and EVENT_WRITE_EXT).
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
#include <cmath>
#include <limits>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/**
 * GPU_SCREENEXTENT in guest word order: min x, max x, min y, max y in 8-pixel tiles, then min z and
 * max z as the 11 most significant bits of Z.
 */
using ScreenExtentReport = std::array<u16, 6>;

/** Width and height of the screen in 8-pixel tiles. */
inline constexpr u16 kScreenExtentFullTile = u16(xenos::kTexture2DCubeMaxWidthHeight >> 3);

/** The full screen with Z 0 to 1, reported for every screen extent query. */
inline constexpr ScreenExtentReport kScreenExtentLegacyReport = {
    0, kScreenExtentFullTile, 0, kScreenExtentFullTile, 0, 1};

}  // namespace rex::gpu
