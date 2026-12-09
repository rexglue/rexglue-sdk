/**
 * @file        tests/unit/gpu/pwl_gamma_test.cpp
 * @brief       Gamma bytes decoded for linear UNORM16 render targets encode back to themselves.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/types.h>
#include <rex/xenos/format.h>

namespace {

using rex::f32;
using rex::u32;
namespace xenos = rex::xenos;

/** The transfer and dump shaders: encode to gamma, then pack with round to nearest. */
u32 EncodeGammaByte(f32 linear) {
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  return static_cast<u32>(xenos::LinearToPWLGamma(linear) * 255.0f + 0.5f);
}

/** A UNORM16 store and load, the code optionally off from the nearest. */
f32 ThroughUnorm16(f32 value, int code_delta = 0) {
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  int code = static_cast<int>(value * 65535.0f + 0.5f) + code_delta;
  code = code < 0 ? 0 : (code > 65535 ? 65535 : code);
  return static_cast<f32>(code) * (1.0f / 65535.0f);
}

f32 ExactDecode(u32 byte) {
  return xenos::PWLGammaToLinear(static_cast<f32>(byte) * (1.0f / 255.0f));
}

}  // namespace

TEST_CASE("Every gamma byte encodes back from its round trip linear value", "[gpu][gamma]") {
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    INFO("byte " << byte);
    CHECK(EncodeGammaByte(xenos::PWLGammaByteToRoundTripLinear(byte)) == byte);
  }
}

TEST_CASE("Every gamma byte survives a linear UNORM16 render target", "[gpu][gamma]") {
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    f32 linear = xenos::PWLGammaByteToRoundTripLinear(byte);
    // A few codes off the nearest, for hosts that convert less exactly.
    for (int code_delta = -4; code_delta <= 4; ++code_delta) {
      INFO("byte " << byte << " code delta " << code_delta);
      CHECK(EncodeGammaByte(ThroughUnorm16(linear, code_delta)) == byte);
    }
  }
}

TEST_CASE("The exact gamma decode does not survive UNORM16 for every byte", "[gpu][gamma]") {
  // The decode the transfers and clears used before. Bytes whose decode is exactly on the lower
  // edge of their encode range and rounds down in UNORM16.
  u32 lost = 0;
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    lost += EncodeGammaByte(ThroughUnorm16(ExactDecode(byte))) != byte;
  }
  CHECK(lost == 64);
}

TEST_CASE("A gamma byte round trip value stays within 1/8 step of the exact decode",
          "[gpu][gamma]") {
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    INFO("byte " << byte);
    f32 exact = ExactDecode(byte);
    f32 linear = xenos::PWLGammaByteToRoundTripLinear(byte);
    CHECK(linear >= exact);
    CHECK(linear <= 1.0f);
    CHECK((linear - exact) * 1023.0f <= 0.126f);
  }
  CHECK(xenos::PWLGammaByteToRoundTripLinear(0xFF) == 1.0f);
}

TEST_CASE("A gamma byte round trip value reads only bits 0:7", "[gpu][gamma]") {
  CHECK(xenos::PWLGammaByteToRoundTripLinear(0x1FF) == xenos::PWLGammaByteToRoundTripLinear(0xFF));
  CHECK(xenos::PWLGammaByteToRoundTripLinear(0xAB40) == xenos::PWLGammaByteToRoundTripLinear(0x40));
}
