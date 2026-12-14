/**
 * @file        tests/unit/gpu/texture_tri_clamp_test.cpp
 * @brief       The trilinear threshold of tri_clamp in the CPU model.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cmath>
#include <initializer_list>
#include <limits>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_tri_clamp.h"

using rex::f32;
using rex::u32;
using rex::gpu::GetTextureFetchTriClamp;
using rex::gpu::GetTriClampGradientScale;
using rex::gpu::GetTriClampLOD;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFilter;

namespace {

struct LODCase {
  f32 lod;
  f32 expected;
};

void CheckLODs(u32 tri_clamp, std::initializer_list<LODCase> cases) {
  for (const LODCase& c : cases) {
    CAPTURE(tri_clamp, c.lod);
    CHECK(GetTriClampLOD(c.lod, tri_clamp) == c.expected);
  }
}

}  // namespace

REX_TEST_CASE("tri_clamp normal keeps the LOD", "[gpu][texture]") {
  CheckLODs(0, {{0.0f, 0.0f},
                {0.125f, 0.125f},
                {0.25f, 0.25f},
                {0.5f, 0.5f},
                {1.75f, 1.75f},
                {3.125f, 3.125f},
                {12.875f, 12.875f}});
}

REX_TEST_CASE("tri_clamp one sixth samples one level within 1/6 of it", "[gpu][texture]") {
  // 1.5 * fraction - 0.25: the band from 1/6 to 5/6 onto 0 to 1.
  CheckLODs(1, {{2.0f, 2.0f},
                {2.125f, 2.0f},
                {2.25f, 2.125f},
                {2.5f, 2.5f},
                {2.75f, 2.875f},
                {2.875f, 3.0f},
                {0.25f, 0.125f},
                {0.75f, 0.875f}});
}

REX_TEST_CASE("tri_clamp one fourth samples one level within 1/4 of it", "[gpu][texture]") {
  // 2 * fraction - 0.5: the band from 1/4 to 3/4 onto 0 to 1.
  CheckLODs(2, {{1.125f, 1.0f},
                {1.25f, 1.0f},
                {1.375f, 1.25f},
                {1.5f, 1.5f},
                {1.625f, 1.75f},
                {1.75f, 2.0f},
                {1.875f, 2.0f},
                {-0.75f, -1.0f},
                {-0.5f, -0.5f}});
}

REX_TEST_CASE("tri_clamp three eighths samples one level within 3/8 of it", "[gpu][texture]") {
  // 4 * fraction - 1.5: the band from 3/8 to 5/8 onto 0 to 1.
  CheckLODs(3, {{4.25f, 4.0f},
                {4.375f, 4.0f},
                {4.4375f, 4.25f},
                {4.5f, 4.5f},
                {4.5625f, 4.75f},
                {4.625f, 5.0f},
                {4.75f, 5.0f},
                {0.4375f, 0.25f}});
}

REX_TEST_CASE("Each threshold keeps levels and their midpoints and moves the LOD by at most it",
              "[gpu][texture]") {
  for (u32 tri_clamp = 0; tri_clamp < 4; ++tri_clamp) {
    CAPTURE(tri_clamp);
    const f32 threshold = rex::gpu::kTextureTriClampThresholds[tri_clamp];
    f32 previous = -std::numeric_limits<f32>::infinity();
    for (u32 step = 0; step <= 14 * 64; ++step) {
      const f32 lod = static_cast<f32>(step) / 64.0f;
      CAPTURE(lod);
      const f32 remapped = GetTriClampLOD(lod, tri_clamp);
      CHECK(remapped >= previous);
      CHECK(std::abs(remapped - lod) <= threshold);
      if (step % 32 == 0) {
        CHECK(remapped == lod);
      }
      // Within the threshold of a level, that level.
      const f32 fraction = lod - std::floor(lod);
      if (fraction <= threshold) {
        CHECK(remapped == std::floor(lod));
      } else if (fraction >= 1.0f - threshold) {
        CHECK(remapped == std::floor(lod) + 1.0f);
      }
      previous = remapped;
    }
  }
}

REX_TEST_CASE("tri_clamp is bits 3:4 of word 5", "[gpu][texture]") {
  for (u32 tri_clamp = 0; tri_clamp < 4; ++tri_clamp) {
    TextureFetch fetch{};
    fetch.dword_5 = tri_clamp << rex::gpu::kTextureTriClampShift;
    CHECK(fetch.tri_clamp == tri_clamp);
    fetch.dword_3 = std::to_underlying(TextureFilter::kLinear) << rex::gpu::kTextureMipFilterShift;
    CHECK(fetch.mip_filter == TextureFilter::kLinear);
  }
}

REX_TEST_CASE("tri_clamp applies only to linear mip filtering", "[gpu][texture]") {
  TextureFetch fetch{};
  fetch.tri_clamp = 2;
  fetch.mip_filter = TextureFilter::kLinear;
  CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kUseFetchConst) == 2);
  CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kLinear) == 2);
  CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kPoint) == 0);
  CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kBaseMap) == 0);
  for (const auto mip_filter : {TextureFilter::kPoint, TextureFilter::kBaseMap}) {
    fetch.mip_filter = mip_filter;
    CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kUseFetchConst) == 0);
    CHECK(GetTextureFetchTriClamp(fetch, TextureFilter::kLinear) == 2);
  }
}

REX_TEST_CASE("Gradients scale by 2 to the change the threshold makes to their LOD",
              "[gpu][texture]") {
  CHECK(GetTriClampGradientScale(2.25f, 1) == std::exp2(-0.125f));
  CHECK(GetTriClampGradientScale(3.75f, 2) == std::exp2(0.25f));
  CHECK(GetTriClampGradientScale(4.4375f, 3) == std::exp2(-0.1875f));
  CHECK(GetTriClampGradientScale(1.5f, 3) == 1.0f);
  CHECK(GetTriClampGradientScale(1.3f, 0) == 1.0f);
  // Zero gradients, infinite ones and LODs past every level keep their gradients.
  CHECK(GetTriClampGradientScale(-std::numeric_limits<f32>::infinity(), 2) == 1.0f);
  CHECK(GetTriClampGradientScale(std::numeric_limits<f32>::infinity(), 2) == 1.0f);
  CHECK(GetTriClampGradientScale(std::numeric_limits<f32>::quiet_NaN(), 2) == 1.0f);
  CHECK(GetTriClampGradientScale(40.25f, 2) == 1.0f);
  CHECK(GetTriClampGradientScale(-40.25f, 2) == 1.0f);
}
