/**
 * @file        tests/unit/hid/merge_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <limits>

#include "hid/input_internal.h"

using rex::hid::PadState;
using rex::hid::detail::ApplyDeadzones;

TEST_CASE("ApplyDeadzones zeroes sticks inside radial deadzone in all quadrants",
          "[hid][deadzone]") {
  // With percentage = 0.2, deadzone radius = 32767.0 * 0.2 = 6553.4.
  // (+/-2000, +/-2000) has radius ~2828.4 < 6553.4.
  const struct {
    i16 x;
    i16 y;
  } inside[] = {
      {2000, 2000},   // Q1
      {-2000, 2000},  // Q2
      {-2000, -2000}, // Q3
      {2000, -2000},  // Q4
      {0, 6553},      // +Y axis inside
      {0, -6553},     // -Y axis inside
      {6553, 0},      // +X axis inside
      {-6553, 0},     // -X axis inside
      {0, 0},
  };

  for (const auto& pt : inside) {
    PadState state{};
    state.thumb_lx = pt.x;
    state.thumb_ly = pt.y;
    state.thumb_rx = pt.x;
    state.thumb_ry = pt.y;
    ApplyDeadzones(state, 0.2, 0.2);
    CHECK(state.thumb_lx == 0);
    CHECK(state.thumb_ly == 0);
    CHECK(state.thumb_rx == 0);
    CHECK(state.thumb_ry == 0);
  }
}

TEST_CASE("ApplyDeadzones preserves sticks outside radial deadzone in all quadrants",
          "[hid][deadzone]") {
  // (+/-5000, +/-5000) has radius ~7071.1 > 6553.4.
  const struct {
    i16 x;
    i16 y;
  } outside[] = {
      {5000, 5000},
      {-5000, 5000},
      {-5000, -5000},
      {5000, -5000},
      {std::numeric_limits<i16>::min(), 0},
      {0, std::numeric_limits<i16>::min()},
  };

  for (const auto& pt : outside) {
    PadState state{};
    state.thumb_lx = pt.x;
    state.thumb_ly = pt.y;
    ApplyDeadzones(state, 0.2, 0.0);
    CHECK(state.thumb_lx == pt.x);
    CHECK(state.thumb_ly == pt.y);
  }
}

TEST_CASE("ApplyDeadzones ignores disabled and out-of-range percentages", "[hid][deadzone]") {
  PadState state{};
  state.thumb_lx = -2000;
  state.thumb_ly = -2000;
  ApplyDeadzones(state, 0.0, 0.0);
  CHECK(state.thumb_lx == -2000);
  CHECK(state.thumb_ly == -2000);

  ApplyDeadzones(state, 1.0, 0.0);
  CHECK(state.thumb_lx == -2000);
  CHECK(state.thumb_ly == -2000);
}
