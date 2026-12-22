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
#include <cstddef>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "cpu_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::u32;
using rex::test::CPUCodeEmitter;
namespace fetch = rex::gpu::fetch;

/** The blend of four taps of 8_8_8_8 texels that all read the border. */
std::array<u32, 4> BlendBorder(CPUCodeEmitter& e, u32 color, u32 force_alpha) {
  using Blender = fetch::BilinearBlendCodeEmitter<CPUCodeEmitter>;
  const fetch::TextureFormatRow& row =
      fetch::kTextureFormatRows[static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8)];
  std::array<Blender::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& channel = row.components[component];
    fields[component] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  Blender::Taps taps;
  taps.texels = {
      {{0x12345678, 0, 0, 0}, {0x9ABCDEF0, 0, 0, 0}, {0x0F1E2D3C, 0, 0, 0}, {0x4B5A6978, 0, 0, 0}}};
  taps.is_border = {1, 1, 1, 1};
  taps.weights = {1024, 1024, 1024, 1024};
  const std::array<u32, 4> zero = {};
  return Blender(e).Blend(row.decode_class, taps, zero, fields, static_cast<u32>(row.gamma_curve),
                          zero, 0, color, force_alpha);
}

}  // namespace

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
  CHECK(BlendBorder(e, 0, 0) == std::array<u32, 4>{kZero, kZero, kZero, kZero});
  CHECK(BlendBorder(e, 1, 0) == std::array<u32, 4>{kOne, kOne, kOne, kOne});
  CHECK(BlendBorder(e, 2, 0) == std::array<u32, 4>{kHalf, kSixteen, kHalf, kZero});
  CHECK(BlendBorder(e, 3, 1) == std::array<u32, 4>{kSixteen, kHalf, kHalf, kOne});
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The border color bits are the results of a fetch whose taps all read the border",
              "[gpu]") {
  CPUCodeEmitter e;
  for (u32 color = 0; color < 4; ++color) {
    for (u32 force_alpha = 0; force_alpha < 2; ++force_alpha) {
      CAPTURE(color, force_alpha);
      const std::array<u32, 4> blended = BlendBorder(e, color, force_alpha);
      for (u32 component = 0; component < 4; ++component) {
        CAPTURE(component);
        CHECK(fetch::EmitBorderColorBits(e, color, force_alpha, component) == blended[component]);
      }
    }
    CHECK(fetch::kBorderColorBits[color][0] == fetch::EmitBorderColorBits(e, color, 0, 0));
  }
  CHECK(!e.IsMisused());
}
