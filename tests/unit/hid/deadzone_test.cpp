/**
 * @file        tests/unit/hid/deadzone_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>

#include <rex/hid/pad.h>
#include <rex/types.h>

#include "hid/input_internal.h"

REX_TEST_CASE("a stick inside the radial deadzone reads centered in every direction", "[hid]") {
  struct Position {
    i16 x;
    i16 y;
    bool inside;
  };
  constexpr std::array<Position, 6> kPositions = {{{3000, 4000, true},
                                                   {9000, 12000, false},
                                                   {5000, 0, true},
                                                   {9000, 0, false},
                                                   {0, 5000, true},
                                                   {0, 9000, false}}};
  for (const Position& position : kPositions) {
    for (const i32 sign_x : {1, -1}) {
      for (const i32 sign_y : {1, -1}) {
        const i16 x = static_cast<i16>(position.x * sign_x);
        const i16 y = static_cast<i16>(position.y * sign_y);
        rex::hid::PadState state;
        state.thumb_lx = x;
        state.thumb_ly = y;
        state.thumb_rx = x;
        state.thumb_ry = y;
        rex::hid::detail::ApplyDeadzones(state, 0.25, 0.25);
        const i16 expected_x = position.inside ? i16{0} : x;
        const i16 expected_y = position.inside ? i16{0} : y;
        INFO("x " << x << " y " << y);
        CHECK(state.thumb_lx == expected_x);
        CHECK(state.thumb_ly == expected_y);
        CHECK(state.thumb_rx == expected_x);
        CHECK(state.thumb_ry == expected_y);
      }
    }
  }
}
