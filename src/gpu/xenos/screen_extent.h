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

/** A box of X and Y in window pixels and Z from 0 to 1, empty as constructed. */
struct ScreenExtentBox {
  std::array<f32, 3> min = {std::numeric_limits<f32>::infinity(),
                            std::numeric_limits<f32>::infinity(),
                            std::numeric_limits<f32>::infinity()};
  std::array<f32, 3> max = {-std::numeric_limits<f32>::infinity(),
                            -std::numeric_limits<f32>::infinity(),
                            -std::numeric_limits<f32>::infinity()};

  /** The whole screen and Z range. */
  static constexpr ScreenExtentBox Full() {
    constexpr f32 kMaxPixel = static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight);
    return {{0.0f, 0.0f, 0.0f}, {kMaxPixel, kMaxPixel, 1.0f}};
  }

  /** Whether it covers no pixels. A Z range of one value is not empty. */
  bool IsEmpty() const { return !(min[0] < max[0] && min[1] < max[1] && min[2] <= max[2]); }

  void Include(const std::array<f32, 3>& point) {
    for (size_t i = 0; i < 3; ++i) {
      min[i] = std::min(min[i], point[i]);
      max[i] = std::max(max[i], point[i]);
    }
  }
  /** Grows to hold another box, unless that one is empty. */
  void Include(const ScreenExtentBox& box) {
    if (!box.IsEmpty()) {
      Include(box.min);
      Include(box.max);
    }
  }
  void Intersect(const ScreenExtentBox& box) {
    for (size_t i = 0; i < 3; ++i) {
      min[i] = std::max(min[i], box.min[i]);
      max[i] = std::min(max[i], box.max[i]);
    }
  }
};

/** The report of a box: whole tiles around it, the max ones exclusive. */
inline ScreenExtentReport GetScreenExtentBoxReport(const ScreenExtentBox& drawn_box) {
  ScreenExtentBox box = drawn_box;
  box.Intersect(ScreenExtentBox::Full());
  if (box.IsEmpty()) {
    return kScreenExtentEmptyReport;
  }
  const auto get_z = [](f32 z) {
    return static_cast<u16>(std::min(z * 2048.0f, static_cast<f32>(kScreenExtentMaxZ)));
  };
  return {static_cast<u16>(std::floor(box.min[0] / 8.0f)),
          static_cast<u16>(std::ceil(box.max[0] / 8.0f)),
          static_cast<u16>(std::floor(box.min[1] / 8.0f)),
          static_cast<u16>(std::ceil(box.max[1] / 8.0f)),
          get_z(box.min[2]),
          get_z(box.max[2])};
}

/** What was drawn since the last SCREEN_EXT_INIT. */
class ScreenExtentTracker {
 public:
  /** Vertex shader instructions that may run on the CPU for the reports of one frame. */
  static constexpr u32 kMaxInstructions = 65536;

  void OnInit() {
    drawn_ = false;
    bounded_ = true;
    measuring_ = true;
    box_ = {};
  }
  /** A draw anywhere. */
  void OnDraw() {
    drawn_ = true;
    bounded_ = false;
  }
  /** A draw within a box. */
  void OnDraw(const ScreenExtentBox& box) {
    drawn_ = true;
    box_.Include(box);
  }
  /** Draws between a report and the next SCREEN_EXT_INIT are not worth measuring. */
  void OnReport() { measuring_ = false; }
  void OnSwap() { instructions_left_ = kMaxInstructions; }

  bool IsDrawn() const { return drawn_; }
  /** Whether the box of a draw can still make the report smaller. */
  bool IsMeasuring() const { return measuring_ && bounded_; }
  /** The vertex shader instructions left to run on the CPU until the next swap. */
  u32& GetInstructionsLeft() { return instructions_left_; }

  /**
   * With init_empty off, the legacy report whatever was drawn. With draw_bounds, the box of the
   * draws, or the empty one.
   */
  ScreenExtentReport Report(bool init_empty, bool draw_bounds = false) const {
    if (draw_bounds) {
      if (drawn_ && !bounded_) {
        return kScreenExtentDrawnReport;
      }
      return GetScreenExtentBoxReport(box_);
    }
    if (!init_empty) {
      return kScreenExtentLegacyReport;
    }
    return drawn_ ? kScreenExtentDrawnReport : kScreenExtentEmptyReport;
  }

 private:
  // Unknown before the first INIT, so report a draw.
  bool drawn_ = true;
  /** Every draw since SCREEN_EXT_INIT is in box_. */
  bool bounded_ = false;
  bool measuring_ = false;
  ScreenExtentBox box_;
  u32 instructions_left_ = kMaxInstructions;
};

}  // namespace rex::gpu
