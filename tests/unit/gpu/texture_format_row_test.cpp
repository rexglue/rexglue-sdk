/**
 * @file        tests/unit/gpu/texture_format_row_test.cpp
 * @brief       The rows of the texture format table against the format info table.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "xenos/shader/texture_format_row.h"

namespace {

using rex::u32;
using rex::xenos::FormatInfo;
using rex::xenos::TextureFormat;
namespace fetch = rex::gpu::fetch;
using fetch::TextureDecodeClass;
using fetch::TextureFormatRow;
using fetch::TextureGammaCurve;

const fetch::TextureFormatRow& GetRow(TextureFormat format) {
  return fetch::kTextureFormatRows[static_cast<u32>(format)];
}

bool IsBlockOrVideo(TextureDecodeClass decode_class) {
  return decode_class >= TextureDecodeClass::kVideo;
}

}  // namespace

REX_TEST_CASE("A format row has the unit and the channel widths of the format info", "[gpu]") {
  for (u32 format = 0; format < 64; ++format) {
    CAPTURE(format);
    const FormatInfo& info = *FormatInfo::Get(format);
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    CHECK((u32{1} << row.unit_shift_x) == info.block_width);
    CHECK((u32{1} << row.unit_shift_y) == info.block_height);
    const bool is_texel_row = info.block_width > 1 && info.block_height == 1;
    if (is_texel_row) {
      CHECK((u32{1} << row.position_shift) == info.bits_per_pixel);
    } else {
      CHECK(row.position_shift == 0);
      CHECK(row.position_flip == 0);
    }
    for (u32 component = 0; component < 4; ++component) {
      CAPTURE(component);
      const fetch::TextureFormatChannel& field = row.components[component];
      CHECK(field.word < 4);
      CHECK(field.width != 0);
      CHECK(field.offset + field.width <= 32);
      if (!IsBlockOrVideo(row.decode_class)) {
        CHECK(field.word * 32 + field.offset + field.width <=
              info.bits_per_pixel * info.block_width);
      }
      if (info.fixed && info.component_bits[component] != 0 && !IsBlockOrVideo(row.decode_class)) {
        CHECK(field.width == info.component_bits[component]);
      }
      const bool has_grid =
          row.decode_class == TextureDecodeClass::kFixed || IsBlockOrVideo(row.decode_class);
      CHECK((field.grid != 0) == has_grid);
    }
  }
}

REX_TEST_CASE("The formats that read as another format have its row", "[gpu]") {
  using enum TextureFormat;
  constexpr std::pair<TextureFormat, TextureFormat> kSameRows[] = {
      {k_8_A, k_8},
      {k_8_B, k_8},
      {k_8_8_8_8_A, k_8_8_8_8},
      {k_8_INTERLACED, k_8},
      {k_32_AS_8_INTERLACED, k_32_AS_8},
      {k_32_AS_8_8_INTERLACED, k_32_AS_8_8},
      {k_16_INTERLACED, k_16},
      {k_16_MPEG_INTERLACED, k_16_MPEG},
      {k_16_16_MPEG_INTERLACED, k_16_16_MPEG},
      {k_16_16_EDRAM, k_16_16},
      {k_16_16_16_16_EDRAM, k_16_16_16_16},
      {k_8_8_8_8_GAMMA_EDRAM, k_8_8_8_8},
      {k_2_10_10_10_FLOAT_EDRAM, k_2_10_10_10},
  };
  for (const auto& [format, same] : kSameRows) {
    CAPTURE(static_cast<u32>(format));
    CHECK(GetRow(format) == GetRow(same));
  }
  // 8_8_8_8_AS_16_16_16_16 reads as 8_8_8_8 with the gamma curve of 16 bit units.
  TextureFormatRow row = GetRow(k_8_8_8_8_AS_16_16_16_16);
  CHECK(row.gamma_curve == TextureGammaCurve::kUnit16);
  row.gamma_curve = TextureGammaCurve::kByte;
  CHECK(row == GetRow(k_8_8_8_8));
}

REX_TEST_CASE("The fixed point formats of one layout differ in their decode class and grid",
              "[gpu]") {
  using enum TextureFormat;
  CHECK(GetRow(k_2_10_10_10).decode_class == TextureDecodeClass::kFixedQuotient);
  CHECK(GetRow(k_10_11_11).decode_class == TextureDecodeClass::kFixedQuotient);
  CHECK(GetRow(k_11_11_10).decode_class == TextureDecodeClass::kFixedQuotient);
  CHECK(GetRow(k_2_10_10_10_AS_16_16_16_16).decode_class == TextureDecodeClass::kFixed);
  CHECK(GetRow(k_2_10_10_10_AS_16_16_16_16).components[3] ==
        fetch::TextureFormatChannel{0, 30, 2, 10});
  CHECK(GetRow(k_4_4_4_4).components[1] == fetch::TextureFormatChannel{0, 4, 4, 8});
  CHECK(GetRow(k_10_11_11_AS_16_16_16_16).components[2] ==
        fetch::TextureFormatChannel{0, 22, 10, 10});
  CHECK(GetRow(k_32_32_32_FLOAT).components[3] == GetRow(k_32_32_32_FLOAT).components[2]);
  CHECK(GetRow(k_1_REVERSE).position_flip == 7);
  CHECK(GetRow(k_1).position_flip == 0);
}
