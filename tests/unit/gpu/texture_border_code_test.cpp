/**
 * @file        tests/unit/gpu/texture_border_code_test.cpp
 * @brief       The shader code steps that select the border color of a texture fetch.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>

#include <rex/types.h>

#include "cpu_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "xenos/shader/texture_border_code.h"

namespace {

using rex::u32;
using rex::test::CPUCodeEmitter;
namespace fetch = rex::gpu::fetch;

}  // namespace

REX_TEST_CASE("The border color steps select the color of the field and force its alpha", "[gpu]") {
  CPUCodeEmitter e;
  for (u32 color = 0; color < 4; ++color) {
    for (u32 component = 0; component < 4; ++component) {
      CAPTURE(color, component);
      CHECK(fetch::EmitBorderColor8(e, color, 0, component) ==
            fetch::kBorderColors8[color][component]);
      CHECK(fetch::EmitBorderColor8(e, color, 1, component) ==
            (component == 3 ? 255 : fetch::kBorderColors8[color][component]));
    }
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The border byte steps give the color of the field and its bytes of 255", "[gpu]") {
  CPUCodeEmitter e;
  for (u32 color = 0; color < 4; ++color) {
    for (u32 force_alpha = 0; force_alpha < 2; ++force_alpha) {
      const auto border = fetch::EmitBorderBytes(e, color, force_alpha);
      for (u32 component = 0; component < 4; ++component) {
        CAPTURE(color, force_alpha, component);
        const bool is_forced = force_alpha && component == 3;
        const u32 expected = is_forced ? 255 : fetch::kBorderColors8[color][component];
        CHECK(((border.color >> (component * 8)) & 0xFF) == expected);
        CHECK(((border.full >> (component * 8)) & 0xFF) == (expected == 255 ? 255 : 0));
      }
    }
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("A fetch whose four taps read the border returns the border color", "[gpu]") {
  // The results of the channel values 0, 16, 128 and 255.
  constexpr u32 kZero = 0;
  constexpr u32 kSixteen = 0x3D808000;
  constexpr u32 kHalf = 0x3F008100;
  constexpr u32 kOne = 0x3F800000;
  CPUCodeEmitter e;
  const std::array<u32, 4> words = {0x12345678, 0x9ABCDEF0, 0x0F1E2D3C, 0x4B5A6978};
  const std::array<u32, 4> is_border = {1, 1, 1, 1};
  const std::array<u32, 4> weights = {1024, 1024, 1024, 1024};
  fetch::Blend8CodeEmitter blend(e);
  CHECK(blend.BlendTexels(words, is_border, weights, 12, 0, 0) ==
        std::array<u32, 4>{kZero, kZero, kZero, kZero});
  CHECK(blend.BlendTexels(words, is_border, weights, 12, 1, 0) ==
        std::array<u32, 4>{kOne, kOne, kOne, kOne});
  CHECK(blend.BlendTexels(words, is_border, weights, 12, 2, 0) ==
        std::array<u32, 4>{kHalf, kSixteen, kHalf, kZero});
  CHECK(blend.BlendTexels(words, is_border, weights, 12, 3, 1) ==
        std::array<u32, 4>{kSixteen, kHalf, kHalf, kOne});
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The border color bits are the results of a fetch whose taps all read the border",
              "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> words = {0x12345678, 0x9ABCDEF0, 0x0F1E2D3C, 0x4B5A6978};
  const std::array<u32, 4> is_border = {1, 1, 1, 1};
  const std::array<u32, 4> weights = {1024, 1024, 1024, 1024};
  fetch::Blend8CodeEmitter blend(e);
  for (u32 color = 0; color < 4; ++color) {
    for (u32 force_alpha = 0; force_alpha < 2; ++force_alpha) {
      CAPTURE(color, force_alpha);
      const std::array<u32, 4> blended =
          blend.BlendTexels(words, is_border, weights, 12, color, force_alpha);
      for (u32 component = 0; component < 4; ++component) {
        CAPTURE(component);
        CHECK(fetch::EmitBorderColorBits(e, color, force_alpha, component) == blended[component]);
      }
    }
    CHECK(fetch::kBorderColorBits[color][0] == fetch::EmitBorderColorBits(e, color, 0, 0));
  }
  CHECK(!e.IsMisused());
}
