/**
 * @file        tests/unit/gpu/guest_tessellation_test.cpp
 * @brief       Levels and coordinates of the guest tessellator.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/types.h>

#include "gpu/xenos/guest_tessellation.h"

namespace {

using rex::f32;
using rex::u32;
namespace guest = rex::gpu::guest_tessellation;

}  // namespace

REX_TEST_CASE("The tessellator reads two exponent bits of the level", "[gpu][tessellation]") {
  CHECK(guest::GetLevel(1.0f) == 0x100);
  CHECK(guest::GetLevel(4.5f) == 0x480);
  CHECK(guest::GetLevel(3.99f) == 0x3FD);
  CHECK(guest::GetLevel(0.0625f) == 0x100);
  CHECK(guest::GetLevel(0.5f) == 0x800);
  CHECK(guest::GetLevel(0.99f) == 0xFD7);
  CHECK(guest::GetLevel(0.0f) == 0x200);
  CHECK(guest::GetLevel(16.0f) == 0x100);
  CHECK(guest::GetLevel(255.0f) == 0xFF0);
}

REX_TEST_CASE("The segments of a tessellated edge have the guest's length", "[gpu][tessellation]") {
  struct Case {
    f32 level;
    u32 segments;
    /** In 1/1024. */
    f32 step;
  };
  for (const Case& c :
       {Case{1.0f, 2, 512.0f},      Case{1.0625f, 4, 501.3125f},   Case{1.5f, 4, 426.5f},
        Case{2.0f, 4, 341.0f},      Case{2.99f, 4, 256.99609375f}, Case{3.0f, 4, 256.0f},
        Case{3.01f, 6, 255.59375f}, Case{3.75f, 6, 217.0f},        Case{5.0f, 6, 170.0f},
        Case{7.25f, 10, 124.25f},   Case{10.0f, 12, 93.0f},        Case{12.75f, 14, 74.25f},
        Case{14.5f, 16, 66.0f},     Case{15.0f, 16, 64.0f},        Case{15.5f, 18, 62.0f},
        Case{0.0f, 4, 341.0f},      Case{0.99f, 18, 60.640625f},   Case{20.0f, 4, 469.25f},
        Case{63.0f, 6, 207.25f},    Case{255.0f, 18, 60.25f}}) {
    CAPTURE(c.level);
    CHECK(guest::GetContinuousSegments(c.level) == c.segments);
    CHECK(guest::GetContinuousStep(c.level) * 1024.0f == c.step);
  }
  CHECK(guest::GetDiscreteSegments(1.0f) == 2);
  CHECK(guest::GetDiscreteSegments(3.99f) == 4);
  CHECK(guest::GetDiscreteSegments(14.0f) == 15);
  CHECK(guest::GetDiscreteSegments(0.0f) == 3);
}
