/**
 * @file        tests/unit/gpu/texture_lacking_components_test.cpp
 * @brief       The components 2- and 3-component texture formats lack, filled as on the console.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/settings_registry.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>

#include "gpu/xenos/texture_lacking_components.h"
#include "gpu/xenos/xenos_settings.h"

using rex::gpu::FillLackingComponents;
using rex::xenos::TextureFormat;

REX_TEST_CASE("Two-component textures read their two components twice", "[gpu][texture]") {
  constexpr rex::u32 kRGRG = REXGPU_SWIZZLE(R, G, R, G);
  for (const TextureFormat format :
       {TextureFormat::k_8_8, TextureFormat::k_16_16, TextureFormat::k_16_16_EXPAND,
        TextureFormat::k_16_16_FLOAT, TextureFormat::k_32_32, TextureFormat::k_32_32_FLOAT,
        TextureFormat::k_32_AS_8_8, TextureFormat::k_32_AS_8_8_INTERLACED,
        TextureFormat::k_16_16_MPEG, TextureFormat::k_16_16_MPEG_INTERLACED, TextureFormat::k_DXN,
        TextureFormat::k_CTX1}) {
    CAPTURE(static_cast<int>(format));
    CHECK(FillLackingComponents(format, rex::xenos::REXGPU_SWIZZLE_RGGG) == kRGRG);
  }
}

REX_TEST_CASE("Three-component textures read their first component as the fourth",
              "[gpu][texture]") {
  constexpr rex::u32 kRGBR = REXGPU_SWIZZLE(R, G, B, R);
  for (const TextureFormat format :
       {TextureFormat::k_5_6_5, TextureFormat::k_10_11_11, TextureFormat::k_11_11_10,
        TextureFormat::k_10_11_11_AS_16_16_16_16, TextureFormat::k_11_11_10_AS_16_16_16_16,
        TextureFormat::k_Cr_Y1_Cb_Y0_REP, TextureFormat::k_Y1_Cr_Y0_Cb_REP}) {
    CAPTURE(static_cast<int>(format));
    CHECK(FillLackingComponents(format, rex::xenos::REXGPU_SWIZZLE_RGBB) == kRGBR);
  }
  // 6_5_5 swaps green and blue on the host, and fills from red still.
  CHECK(FillLackingComponents(TextureFormat::k_6_5_5, REXGPU_SWIZZLE(R, B, G, G)) ==
        REXGPU_SWIZZLE(R, B, G, R));
}

REX_TEST_CASE("Other textures keep the host swizzle and the setting starts off", "[gpu][texture]") {
  for (const TextureFormat format : {TextureFormat::k_8_8_8_8, TextureFormat::k_16_16_EDRAM,
                                     TextureFormat::k_32_32_32_FLOAT, TextureFormat::k_8}) {
    CHECK(FillLackingComponents(format, rex::xenos::REXGPU_SWIZZLE_RGGG) ==
          rex::xenos::REXGPU_SWIZZLE_RGGG);
  }
  struct XenosOwner : rex::gpu::XenosSettings {
    XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
    ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
  } settings;
  CHECK_FALSE(settings.fill_lacking_components.Get());
}
