/**
 * @file        tests/unit/gpu/texture_border_color_test.cpp
 * @brief       Host border colors of texture fetch constants, with ForceBCWToMax.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_border_color.h"

using rex::f32;
using rex::gpu::BuiltinTextureBorderColor;
using rex::gpu::GetBuiltinTextureBorderColor;
using rex::gpu::GetFallbackTextureBorderColor;
using rex::gpu::GetTextureBorderColor;
using rex::xenos::BorderColor;

namespace {

using Color = std::array<f32, 4>;

constexpr BorderColor kBorderColors[] = {
    BorderColor::k_ABGR_Black,
    BorderColor::k_ABGR_White,
    BorderColor::k_ACBYCR_Black,
    BorderColor::k_ACBCRY_Black,
};

}  // namespace

REX_TEST_CASE("Border colors without ForceBCWToMax keep their own W", "[gpu][texture]") {
  CHECK(GetTextureBorderColor(BorderColor::k_ABGR_Black, false) == Color{0.0f, 0.0f, 0.0f, 0.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ABGR_White, false) == Color{1.0f, 1.0f, 1.0f, 1.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ACBYCR_Black, false) == Color{0.5f, 0.0f, 0.5f, 0.0f});
  CHECK(GetTextureBorderColor(BorderColor::k_ACBCRY_Black, false) == Color{0.0f, 0.5f, 0.5f, 0.0f});
}

REX_TEST_CASE("ForceBCWToMax makes only the W of the border color white", "[gpu][texture]") {
  for (BorderColor border_color : kBorderColors) {
    CAPTURE(std::to_underlying(border_color));
    const Color plain = GetTextureBorderColor(border_color, false);
    const Color forced = GetTextureBorderColor(border_color, true);
    CHECK(forced[0] == plain[0]);
    CHECK(forced[1] == plain[1]);
    CHECK(forced[2] == plain[2]);
    CHECK(forced[3] == 1.0f);
  }
}

REX_TEST_CASE("ABGR border colors map to the built-in host border colors", "[gpu][texture]") {
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_Black, false) ==
        BuiltinTextureBorderColor::kTransparentBlack);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_Black, true) ==
        BuiltinTextureBorderColor::kOpaqueBlack);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_White, false) ==
        BuiltinTextureBorderColor::kOpaqueWhite);
  CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ABGR_White, true) ==
        BuiltinTextureBorderColor::kOpaqueWhite);
}

REX_TEST_CASE("YCbCr border colors need a custom border color and fall back to black",
              "[gpu][texture]") {
  for (bool force_w_to_max : {false, true}) {
    CAPTURE(force_w_to_max);
    CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ACBYCR_Black, force_w_to_max) ==
          BuiltinTextureBorderColor::kNone);
    CHECK(GetBuiltinTextureBorderColor(BorderColor::k_ACBCRY_Black, force_w_to_max) ==
          BuiltinTextureBorderColor::kNone);
  }
  CHECK(GetFallbackTextureBorderColor(false) == BuiltinTextureBorderColor::kTransparentBlack);
  CHECK(GetFallbackTextureBorderColor(true) == BuiltinTextureBorderColor::kOpaqueBlack);
}
