/**
 * @file        tests/unit/gpu/occlusion_samples_test.cpp
 * @brief       Host to guest occlusion sample count conversion.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <limits>

#include "gpu/xenos/occlusion_samples.h"

using rex::u32;
using rex::u64;
using rex::gpu::NormalizeOcclusionSamples;

REX_TEST_CASE("Occlusion samples at 1x pass through", "[gpu][occlusion]") {
  CHECK(NormalizeOcclusionSamples(0, 1, 1) == 0);
  CHECK(NormalizeOcclusionSamples(1, 1, 1) == 1);
  CHECK(NormalizeOcclusionSamples(12345, 1, 1) == 12345);
}

REX_TEST_CASE("Occlusion samples divide by the draw resolution scale with rounding",
              "[gpu][occlusion]") {
  // 2x2 scale: 4 host samples per guest sample.
  CHECK(NormalizeOcclusionSamples(4, 2, 2) == 1);
  CHECK(NormalizeOcclusionSamples(400, 2, 2) == 100);
  CHECK(NormalizeOcclusionSamples(5, 2, 2) == 1);
  CHECK(NormalizeOcclusionSamples(6, 2, 2) == 2);
  CHECK(NormalizeOcclusionSamples(7, 2, 2) == 2);
  // 3x3 scale: 9 host samples per guest sample, odd divisor.
  CHECK(NormalizeOcclusionSamples(13, 3, 3) == 1);
  CHECK(NormalizeOcclusionSamples(14, 3, 3) == 2);
  CHECK(NormalizeOcclusionSamples(18, 3, 3) == 2);
  // Unequal axes.
  CHECK(NormalizeOcclusionSamples(30, 3, 1) == 10);
}

REX_TEST_CASE("A nonzero host occlusion count stays nonzero at any scale", "[gpu][occlusion]") {
  // One host sample at 2x2 rounded to 0 before.
  CHECK(NormalizeOcclusionSamples(1, 2, 2) == 1);
  CHECK(NormalizeOcclusionSamples(1, 3, 3) == 1);
  CHECK(NormalizeOcclusionSamples(4, 3, 3) == 1);
  CHECK(NormalizeOcclusionSamples(0, 3, 3) == 0);
}

REX_TEST_CASE("Occlusion samples saturate to the guest field", "[gpu][occlusion]") {
  constexpr u64 kMax = std::numeric_limits<u64>::max();
  CHECK(NormalizeOcclusionSamples(kMax, 1, 1) == std::numeric_limits<u32>::max());
  CHECK(NormalizeOcclusionSamples(kMax, 2, 2) == std::numeric_limits<u32>::max());
  CHECK(NormalizeOcclusionSamples(u64(std::numeric_limits<u32>::max()) * 4 + 3, 2, 2) ==
        std::numeric_limits<u32>::max());
  CHECK(NormalizeOcclusionSamples(u64(1) << 33, 2, 1) == std::numeric_limits<u32>::max());
  CHECK(NormalizeOcclusionSamples(u64(1) << 33, 4, 1) == u32(1) << 31);
}

REX_TEST_CASE("A zero occlusion scale is taken as 1", "[gpu][occlusion]") {
  CHECK(NormalizeOcclusionSamples(7, 0, 0) == 7);
  CHECK(NormalizeOcclusionSamples(8, 0, 2) == 4);
}
