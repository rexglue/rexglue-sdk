/**
 * @file        tests/unit/gpu/xenos_sample_positions_test.cpp
 * @brief       Xenos MSAA sample positions, their host render target mapping and the viewport
 *              offset kept on a sample with resolution scaling.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <cmath>

#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"

namespace draw_state = rex::gpu::draw_state;
using rex::f32;
using rex::i8;
using rex::u32;
using rex::xenos::MSAASamples;

namespace {

bool SamePosition(const i8* a, const i8* b) {
  return a[0] == b[0] && a[1] == b[1];
}

}  // namespace

REX_TEST_CASE("Xenos sample 0 is where predicated tiling titles shift the viewport",
              "[gpu][sample_positions]") {
  // (-0.25, 0.25) at 2x and (-0.125, -0.125) at 4x, in 1/16 of a pixel.
  CHECK(draw_state::kXenosSamplePositions2x[0][0] == -4);
  CHECK(draw_state::kXenosSamplePositions2x[0][1] == 4);
  CHECK(draw_state::kXenosSamplePositions4x[0][0] == -2);
  CHECK(draw_state::kXenosSamplePositions4x[0][1] == -2);
  // The standard positions don't have such a sample, so the shift can't land on one there.
  for (const auto& position : draw_state::kD3D10StandardSamplePositions2x) {
    CHECK_FALSE(SamePosition(position, draw_state::kXenosSamplePositions2x[0]));
  }
  for (const auto& position : draw_state::kD3D10StandardSamplePositions4x) {
    CHECK_FALSE(SamePosition(position, draw_state::kXenosSamplePositions4x[0]));
  }
}

REX_TEST_CASE("Xenos samples share no row or column and stay inside the pixel",
              "[gpu][sample_positions]") {
  const auto check = [](const i8(*positions)[2], u32 count) {
    for (u32 i = 0; i < count; ++i) {
      CAPTURE(count, i);
      for (u32 axis = 0; axis < 2; ++axis) {
        CHECK(positions[i][axis] >= -8);
        CHECK(positions[i][axis] <= 7);
      }
      for (u32 j = i + 1; j < count; ++j) {
        CHECK(positions[i][0] != positions[j][0]);
        CHECK(positions[i][1] != positions[j][1]);
      }
    }
  };
  check(draw_state::kXenosSamplePositions2x, 2);
  check(draw_state::kXenosSamplePositions4x, 4);
}

REX_TEST_CASE("Interlock samples are at the position of the host sample with their coverage",
              "[gpu][sample_positions]") {
  // Guest samples 1 and 2 take the coverage of host samples 2 and 1.
  constexpr u32 kHostSamples4x[] = {0, 2, 1, 3};
  for (const bool native_2x : {true, false}) {
    i8 xenos_4x[4][2] = {};
    i8 xenos_2x[4][2] = {};
    draw_state::GetHostRenderTargetXenosSamplePositions(MSAASamples::k4X, native_2x, xenos_4x);
    draw_state::GetHostRenderTargetXenosSamplePositions(MSAASamples::k2X, native_2x, xenos_2x);
    for (u32 i = 0; i < 4; ++i) {
      CAPTURE(native_2x, i);
      const u32 host_sample = kHostSamples4x[i];
      CHECK(SamePosition(draw_state::GetInterlockSamplePosition(true, true, native_2x, i),
                         xenos_4x[host_sample]));
      CHECK(SamePosition(draw_state::GetInterlockSamplePosition(false, true, native_2x, i),
                         draw_state::kD3D10StandardSamplePositions4x[host_sample]));
    }
    for (u32 i = 0; i < 2; ++i) {
      CAPTURE(native_2x, i);
      const u32 host_sample = draw_state::GetD3D10SampleIndexForGuest2xMSAA(i, native_2x);
      CHECK(SamePosition(draw_state::GetInterlockSamplePosition(true, false, native_2x, i),
                         xenos_2x[host_sample]));
      CHECK(SamePosition(draw_state::GetInterlockSamplePosition(false, false, native_2x, i),
                         native_2x ? draw_state::kD3D10StandardSamplePositions2x[host_sample]
                                   : draw_state::kD3D10StandardSamplePositions4x[host_sample]));
    }
  }
}

REX_TEST_CASE("Host render target samples get the Xenos position of their guest sample",
              "[gpu][sample_positions]") {
  i8 positions[4][2] = {};
  CHECK(draw_state::GetHostRenderTargetXenosSamplePositions(MSAASamples::k1X, true, positions) ==
        0);

  REQUIRE(draw_state::GetHostRenderTargetXenosSamplePositions(MSAASamples::k4X, true, positions) ==
          4);
  for (u32 i = 0; i < 4; ++i) {
    CAPTURE(i);
    // Host samples 1 and 2 are top right and bottom left, guest ones bottom left and top right.
    const u32 guest_sample = i == 1 ? 2 : i == 2 ? 1 : i;
    CHECK(SamePosition(positions[i], draw_state::kXenosSamplePositions4x[guest_sample]));
  }
  i8 positions_no_native_2x[4][2] = {};
  REQUIRE(draw_state::GetHostRenderTargetXenosSamplePositions(MSAASamples::k4X, false,
                                                              positions_no_native_2x) == 4);
  for (u32 i = 0; i < 4; ++i) {
    CHECK(SamePosition(positions_no_native_2x[i], positions[i]));
  }

  for (const bool native_2x : {true, false}) {
    CAPTURE(native_2x);
    i8 positions_2x[4][2] = {};
    const u32 host_sample_count = draw_state::GetHostRenderTargetXenosSamplePositions(
        MSAASamples::k2X, native_2x, positions_2x);
    CHECK(host_sample_count == (native_2x ? 2u : 4u));
    // The same host sample that loads and stores of the guest sample use.
    for (u32 guest_sample = 0; guest_sample < 2; ++guest_sample) {
      CAPTURE(guest_sample);
      const u32 host_sample =
          draw_state::GetD3D10SampleIndexForGuest2xMSAA(guest_sample, native_2x);
      REQUIRE(host_sample < host_sample_count);
      CHECK(SamePosition(positions_2x[host_sample],
                         draw_state::kXenosSamplePositions2x[guest_sample]));
    }
    if (!native_2x) {
      // Masked out samples 1 and 2 still get valid positions.
      CHECK(SamePosition(positions_2x[1], draw_state::kXenosSamplePositions2x[1]));
      CHECK(SamePosition(positions_2x[2], draw_state::kXenosSamplePositions2x[0]));
    }
  }
}

REX_TEST_CASE("A viewport shift onto a Xenos sample stays in host pixels when scaled",
              "[gpu][sample_positions]") {
  struct Shift {
    MSAASamples msaa_samples;
    const i8* position;
  };
  const Shift shifts[] = {
      {MSAASamples::k2X, draw_state::kXenosSamplePositions2x[0]},
      {MSAASamples::k2X, draw_state::kXenosSamplePositions2x[1]},
      {MSAASamples::k4X, draw_state::kXenosSamplePositions4x[0]},
      {MSAASamples::k4X, draw_state::kXenosSamplePositions4x[3]},
  };
  for (const Shift& shift : shifts) {
    for (u32 scale_x = 1; scale_x <= 3; ++scale_x) {
      for (u32 scale_y = 1; scale_y <= 3; ++scale_y) {
        CAPTURE(static_cast<u32>(shift.msaa_samples), shift.position[0], shift.position[1], scale_x,
                scale_y);
        // Window offset 16, 8, half pixel offset, then the title's sub-pixel shift.
        const f32 fraction[2] = {static_cast<f32>(shift.position[0]) / 16.0f,
                                 static_cast<f32>(shift.position[1]) / 16.0f};
        const f32 offset[2] = {656.5f + fraction[0], 368.5f + fraction[1]};
        f32 correction[2];
        draw_state::GetXenosSampleViewportOffsetCorrection(shift.msaa_samples, scale_x, scale_y,
                                                           offset, correction);
        const u32 scales[2] = {scale_x, scale_y};
        for (u32 axis = 0; axis < 2; ++axis) {
          // Scaled to host pixels, the sub-pixel part is the unscaled sample offset again.
          const f32 host_shift =
              (fraction[axis] + correction[axis]) * static_cast<f32>(scales[axis]);
          if (scale_x > 1 || scale_y > 1) {
            CHECK(host_shift == Catch::Approx(fraction[axis]).margin(1e-6));
          } else {
            CHECK(correction[axis] == 0.0f);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("Other viewport offsets and unscaled draws are not changed for Xenos samples",
              "[gpu][sample_positions]") {
  f32 correction[2];
  const f32 centered[2] = {656.5f, 368.5f};
  draw_state::GetXenosSampleViewportOffsetCorrection(MSAASamples::k4X, 2, 2, centered, correction);
  CHECK(correction[0] == 0.0f);
  CHECK(correction[1] == 0.0f);

  // The 2x shift does not land on a 4x sample and the other way around.
  const f32 shift_2x[2] = {656.25f, 368.75f};
  draw_state::GetXenosSampleViewportOffsetCorrection(MSAASamples::k4X, 2, 2, shift_2x, correction);
  CHECK(correction[0] == 0.0f);
  CHECK(correction[1] == 0.0f);
  draw_state::GetXenosSampleViewportOffsetCorrection(MSAASamples::k2X, 2, 2, shift_2x, correction);
  CHECK(correction[0] == Catch::Approx(0.125f));
  CHECK(correction[1] == Catch::Approx(-0.125f));
  const f32 shift_4x[2] = {656.375f, 368.375f};
  draw_state::GetXenosSampleViewportOffsetCorrection(MSAASamples::k2X, 2, 2, shift_4x, correction);
  CHECK(correction[0] == 0.0f);
  CHECK(correction[1] == 0.0f);

  // Without MSAA nothing is rasterized at Xenos positions.
  draw_state::GetXenosSampleViewportOffsetCorrection(MSAASamples::k1X, 2, 2, shift_4x, correction);
  CHECK(correction[0] == 0.0f);
  CHECK(correction[1] == 0.0f);
}
