/**
 * @file        tests/unit/gpu/depth_bias_factor_test.cpp
 * @brief       Guest polygon offset to host depth bias factor, with and without constant units.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cmath>

#include <rex/xenos/format.h>

#include "gpu/xenos/draw_state.h"

namespace draw_state = rex::gpu::draw_state;
using rex::xenos::DepthRenderTargetFormat;

namespace {

/** Vulkan float32 depth bias unit 2^(e - 23) for the primitive's maximum depth. */
double FloatDepthBiasUnit(const double max_depth) {
  int exponent;
  std::frexp(max_depth, &exponent);
  // frexp gives [0.5, 1) mantissas, so the IEEE exponent is one lower.
  return std::ldexp(1.0, exponent - 1 - 23);
}

/** Force UNORM exact unit for float32: 2^-(mantissa bits + 1). */
constexpr double kForceUnormUnit = 1.0 / 16777216.0;

/** Host bias for the guest float24 offset, in guest depth units (host stores guest / 2). */
double GuestFloat24Bias(const double guest_offset, const double guest_depth,
                        const bool constant_unit) {
  const double host_depth = guest_depth * 0.5;
  const double factor = draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24FS8,
                                                                constant_unit, true);
  const double unit = constant_unit ? kForceUnormUnit : FloatDepthBiasUnit(host_depth);
  return guest_offset * factor * unit * 2.0;
}

}  // namespace

REX_TEST_CASE("Depth bias factors keep the old values without constant units",
              "[gpu][depth_bias]") {
  for (const bool full_float24_in_0_to_1 : {false, true}) {
    CAPTURE(full_float24_in_0_to_1);
    CHECK(draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24S8, false,
                                                  full_float24_in_0_to_1) ==
          draw_state::kD3D10PolygonOffsetFactorUnorm24);
    CHECK(draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24FS8, false,
                                                  full_float24_in_0_to_1) ==
          draw_state::kD3D10PolygonOffsetFactorFloat24);
    CHECK(draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24S8, true,
                                                  full_float24_in_0_to_1) ==
          draw_state::kD3D10PolygonOffsetFactorUnorm24);
  }
  CHECK(draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24FS8, true, false) ==
        draw_state::kD3D10PolygonOffsetFactorFloat24);
  CHECK(draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24FS8, true, true) ==
        draw_state::kD3D10PolygonOffsetFactorFloat24 * 0.5f);
}

REX_TEST_CASE("Constant depth bias units give the guest float24 offset at every depth",
              "[gpu][depth_bias]") {
  const double guest_offset = std::ldexp(1.0, -18);
  for (int exponent = -1; exponent >= -20; --exponent) {
    // Just below each power of two, the worst case of its binade.
    const double guest_depth = std::ldexp(1.0, exponent + 1) * (1.0 - 1.0 / 1024.0);
    CAPTURE(exponent, guest_depth);
    CHECK(GuestFloat24Bias(guest_offset, guest_depth, true) == guest_offset);
  }
}

REX_TEST_CASE("Relative depth bias units shrink the guest float24 offset at lower depths",
              "[gpu][depth_bias]") {
  const double guest_offset = std::ldexp(1.0, -18);
  // Guest [0.5, 1), host [0.25, 0.5): the factor is exact there.
  CHECK(GuestFloat24Bias(guest_offset, 0.75, false) == guest_offset);
  // Each binade lower halves the applied bias.
  for (int binades = 1; binades <= 8; ++binades) {
    CAPTURE(binades);
    const double guest_depth = std::ldexp(0.75, -binades);
    CHECK(GuestFloat24Bias(guest_offset, guest_depth, false) == std::ldexp(guest_offset, -binades));
  }
}

REX_TEST_CASE("Constant depth bias units match the unorm24 unit", "[gpu][depth_bias]") {
  // Unorm24 emulated as float32 gets about one guest step at any depth.
  const double guest_offset = 1.0 / 16777215.0;
  const double bias =
      guest_offset *
      draw_state::GetD3D10PolygonOffsetFactor(DepthRenderTargetFormat::kD24S8, true, true) *
      kForceUnormUnit;
  CHECK(std::abs(bias - guest_offset) < guest_offset * 1e-6);
}
