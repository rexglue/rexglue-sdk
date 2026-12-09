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

#include <array>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/**
 * GPU_SCREENEXTENT in guest word order: min x, max x, min y, max y in 8-pixel tiles, then min z and
 * max z as the 11 most significant bits of Z.
 */
using ScreenExtentReport = std::array<u16, 6>;

/** Reported for every draw, and always when the empty box is off. */
inline constexpr u16 kScreenExtentFullTile = u16(xenos::kTexture2DCubeMaxWidthHeight >> 3);
/** Largest tile coordinate and largest 11-bit Z, the min side of the empty box. */
inline constexpr u16 kScreenExtentEmptyMinTile = u16(kScreenExtentFullTile - 1);
inline constexpr u16 kScreenExtentMaxZ = 0x7FF;

/** The report from before the empty box: the full screen with Z 0 to 1. */
inline constexpr ScreenExtentReport kScreenExtentLegacyReport = {
    0, kScreenExtentFullTile, 0, kScreenExtentFullTile, 0, 1};
/** No draw since SCREEN_EXT_INIT: min above max on every axis. */
inline constexpr ScreenExtentReport kScreenExtentEmptyReport = {
    kScreenExtentEmptyMinTile, 0, kScreenExtentEmptyMinTile, 0, kScreenExtentMaxZ, 0};
/** Any draw since SCREEN_EXT_INIT: positions are not known, so the full screen and Z range. */
inline constexpr ScreenExtentReport kScreenExtentDrawnReport = {
    0, kScreenExtentFullTile, 0, kScreenExtentFullTile, 0, kScreenExtentMaxZ};

/** Whether a draw happened since the last SCREEN_EXT_INIT. */
class ScreenExtentTracker {
 public:
  void OnInit() { drawn_ = false; }
  void OnDraw() { drawn_ = true; }
  bool IsDrawn() const { return drawn_; }

  /** With init_empty off, the legacy report whatever was drawn. */
  ScreenExtentReport Report(bool init_empty) const {
    if (!init_empty) {
      return kScreenExtentLegacyReport;
    }
    return drawn_ ? kScreenExtentDrawnReport : kScreenExtentEmptyReport;
  }

 private:
  // Unknown before the first INIT, so report a draw.
  bool drawn_ = true;
};

}  // namespace rex::gpu
