/**
 * @file        xenos/shader/texture_format_row.h
 * @brief       The layout of a texel of each Xenos texture format as a texture fetch reads it,
 * written once for the shader translators.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/types.h>
#include <rex/xenos/format.h>

namespace rex::gpu::fetch {

/** The rule that turns the bits of a channel into a result component. */
enum class TextureDecodeClass : u8 {
  /** Fixed point channels of 1 to 11 bits with a rounding grid. */
  kFixed,
  /** Fixed point channels of 2, 10 and 11 bits with no rounding grid. */
  kFixedQuotient,
  /** Fixed point channels of 16 bits. */
  kFixed16,
  /** A fixed point channel of 24 bits. */
  kFixed24,
  /** Fixed point channels of 32 bits. */
  kFixed32,
  /** Float16 channels that are read as 32 bit fixed point values. */
  kExpand,
  /** Float16 channels. */
  kFloat16,
  /** Float32 channels. */
  kFloat32,
  /** A 24 bit float channel with 20 mantissa bits and 4 exponent bits. */
  kDepthFloat,
  /** 16 bit channels of a video format with a limited range. */
  kMPEG,
  /** A pair of texels that share two color difference channels. */
  kVideo,
  kDXT1,
  kDXT3,
  kDXT5,
  kDXN,
  kDXT3A,
  kDXT5A,
  kCTX1,
};

/** The curve that the stored bits of a format take in the gamma sign mode. */
enum class TextureGammaCurve : u8 {
  /** Neither curve. The decode class gives the rule of the gamma sign mode. */
  kNone,
  /** The 8 bit curve on each byte. */
  kByte,
  /** The 16 bit unit curve on each 16 bit unit. */
  kUnit16,
};

/** The bit field of a texel that one result component reads. */
struct TextureFormatChannel {
  /** The 32 bit word of the texel or of its unit, 0 to 3. */
  u8 word;
  /** The lowest bit of the field in the word. */
  u8 offset;
  /** The bit count of the field, 1 to 32. */
  u8 width;
  /**
   * The channel width that gives the rounding grid in fraction mode, 0 for a class with none. A
   * grid above the channel width takes the bits of the channel repeated to the grid width.
   */
  u8 grid;

  bool operator==(const TextureFormatChannel&) const = default;
};

/**
 * How a texture fetch reads one format. A host view holds the stored bits after the endian swap in
 * 32 bit words, a unit for each view element. A unit is one texel, a row of texels that share a
 * word, or a block of 4 by 4 texels.
 */
struct TextureFormatRow {
  TextureDecodeClass decode_class;
  /** The binary logarithm of the texels of a unit along x. */
  u8 unit_shift_x;
  /** The binary logarithm of the texels of a unit along y. */
  u8 unit_shift_y;
  /**
   * The binary logarithm of the bits of one texel in a unit that is a row of texels. The fields of
   * texel p of the unit are p texels above their offsets.
   */
  u8 position_shift;
  /** The bits that are inverted in the position of a texel in its unit before it is used. */
  u8 position_flip;
  /** The fields of result components x to w, before the swizzle of the fetch constant. */
  std::array<TextureFormatChannel, 4> components;
  /** The curve of the gamma sign mode. */
  TextureGammaCurve gamma_curve = TextureGammaCurve::kNone;
  /** The component of the fetch constant, 0 to 3 for x to w, whose sign each component takes. */
  std::array<u8, 4> sign_components = {0, 1, 2, 3};

  bool operator==(const TextureFormatRow&) const = default;
};

namespace detail {

/** One texel for each unit, with the channels in component order. */
constexpr TextureFormatRow MakeTexelRow(TextureDecodeClass decode_class,
                                        std::array<TextureFormatChannel, 4> components) {
  return {decode_class, 0, 0, 0, 0, components};
}

/** Channels of a fixed point format whose grid is the channel width. */
constexpr TextureFormatChannel MakeGridChannel(u8 offset, u8 width) {
  return {0, offset, width, width};
}

/** One channel in all four components. */
constexpr std::array<TextureFormatChannel, 4> Repeat(TextureFormatChannel channel) {
  return {channel, channel, channel, channel};
}

/** Two channels as x y x y. */
constexpr std::array<TextureFormatChannel, 4> Repeat(TextureFormatChannel x,
                                                     TextureFormatChannel y) {
  return {x, y, x, y};
}

/** Three channels as x y z x. */
constexpr std::array<TextureFormatChannel, 4> Repeat(TextureFormatChannel x, TextureFormatChannel y,
                                                     TextureFormatChannel z) {
  return {x, y, z, x};
}

/** A row with another decode class. */
constexpr TextureFormatRow WithClass(TextureFormatRow row, TextureDecodeClass decode_class) {
  row.decode_class = decode_class;
  return row;
}

constexpr std::array<TextureFormatRow, 64> MakeTextureFormatRows() {
  using enum TextureDecodeClass;
  const TextureFormatRow row_8 = MakeTexelRow(kFixed, Repeat(MakeGridChannel(0, 8)));
  const TextureFormatRow row_8_8_8_8 =
      MakeTexelRow(kFixed, {MakeGridChannel(0, 8), MakeGridChannel(8, 8), MakeGridChannel(16, 8),
                            MakeGridChannel(24, 8)});
  const TextureFormatRow row_2_10_10_10 = MakeTexelRow(
      kFixedQuotient, {{{0, 0, 10, 0}, {0, 10, 10, 0}, {0, 20, 10, 0}, {0, 30, 2, 0}}});
  const TextureFormatRow row_16 = MakeTexelRow(kFixed16, Repeat({0, 0, 16, 0}));
  const TextureFormatRow row_16_16 = MakeTexelRow(kFixed16, Repeat({0, 0, 16, 0}, {0, 16, 16, 0}));
  const TextureFormatRow row_16_16_16_16 =
      MakeTexelRow(kFixed16, {{{0, 0, 16, 0}, {0, 16, 16, 0}, {1, 0, 16, 0}, {1, 16, 16, 0}}});
  const TextureFormatRow row_32_as_8 = {kFixed, 2, 0, 3, 0, Repeat(MakeGridChannel(0, 8))};
  const TextureFormatRow row_32_as_8_8 = {
      kFixed, 1, 0, 4, 0, Repeat(MakeGridChannel(0, 8), MakeGridChannel(8, 8))};
  const TextureFormatRow row_16_mpeg = MakeTexelRow(kMPEG, Repeat({0, 0, 16, 0}));
  const TextureFormatRow row_16_16_mpeg =
      MakeTexelRow(kMPEG, Repeat({0, 0, 16, 0}, {0, 16, 16, 0}));
  const TextureFormatRow row_32 = MakeTexelRow(kFixed32, Repeat({0, 0, 32, 0}));
  const TextureFormatRow row_32_32 = MakeTexelRow(kFixed32, Repeat({0, 0, 32, 0}, {1, 0, 32, 0}));
  const TextureFormatRow row_32_32_32_32 =
      MakeTexelRow(kFixed32, {{{0, 0, 32, 0}, {1, 0, 32, 0}, {2, 0, 32, 0}, {3, 0, 32, 0}}});
  const auto block = [](TextureDecodeClass decode_class, u8 width) {
    return TextureFormatRow{decode_class, 2, 2, 0, 0, Repeat(MakeGridChannel(0, width))};
  };

  std::array<TextureFormatRow, 64> rows = {};
  const auto at = [&rows](xenos::TextureFormat format) -> TextureFormatRow& {
    return rows[static_cast<u32>(format)];
  };
  using enum xenos::TextureFormat;
  at(k_1_REVERSE) = {kFixed, 5, 0, 0, 7, Repeat(MakeGridChannel(0, 1))};
  at(k_1) = {kFixed, 5, 0, 0, 0, Repeat(MakeGridChannel(0, 1))};
  at(k_8) = row_8;
  at(k_1_5_5_5) = MakeTexelRow(kFixed, {MakeGridChannel(0, 5), MakeGridChannel(5, 5),
                                        MakeGridChannel(10, 5), MakeGridChannel(15, 1)});
  at(k_5_6_5) = MakeTexelRow(
      kFixed, Repeat(MakeGridChannel(0, 5), MakeGridChannel(5, 6), MakeGridChannel(11, 5)));
  at(k_6_5_5) = MakeTexelRow(
      kFixed, Repeat(MakeGridChannel(0, 5), MakeGridChannel(5, 5), MakeGridChannel(10, 6)));
  at(k_8_8_8_8) = row_8_8_8_8;
  at(k_2_10_10_10) = row_2_10_10_10;
  at(k_8_A) = row_8;
  at(k_8_B) = row_8;
  at(k_8_8) = MakeTexelRow(kFixed, Repeat(MakeGridChannel(0, 8), MakeGridChannel(8, 8)));
  // The luma field is the one of the first texel of the pair.
  at(k_Cr_Y1_Cb_Y0_REP) = {
      kVideo, 1, 0,
      4,      0, Repeat(MakeGridChannel(24, 8), MakeGridChannel(0, 8), MakeGridChannel(8, 8))};
  at(k_Y1_Cr_Y0_Cb_REP) = {
      kVideo, 1, 0,
      4,      0, Repeat(MakeGridChannel(16, 8), MakeGridChannel(8, 8), MakeGridChannel(0, 8))};
  // The host binds a view of zero bits for the EDRAM formats.
  at(k_16_16_EDRAM) = row_16_16;
  at(k_8_8_8_8_A) = row_8_8_8_8;
  at(k_4_4_4_4) = MakeTexelRow(kFixed, {{{0, 0, 4, 8}, {0, 4, 4, 8}, {0, 8, 4, 8}, {0, 12, 4, 8}}});
  at(k_10_11_11) =
      MakeTexelRow(kFixedQuotient, Repeat({0, 0, 11, 0}, {0, 11, 11, 0}, {0, 22, 10, 0}));
  at(k_11_11_10) =
      MakeTexelRow(kFixedQuotient, Repeat({0, 0, 10, 0}, {0, 10, 11, 0}, {0, 21, 11, 0}));
  at(k_DXT1) = block(kDXT1, 8);
  at(k_DXT2_3) = block(kDXT3, 8);
  at(k_DXT4_5) = block(kDXT5, 8);
  at(k_16_16_16_16_EDRAM) = row_16_16_16_16;
  at(k_24_8) = MakeTexelRow(kFixed24, Repeat({0, 8, 24, 0}));
  at(k_24_8_FLOAT) = MakeTexelRow(kDepthFloat, Repeat({0, 8, 24, 0}));
  at(k_16) = row_16;
  at(k_16_16) = row_16_16;
  at(k_16_16_16_16) = row_16_16_16_16;
  at(k_16_EXPAND) = WithClass(row_16, kExpand);
  at(k_16_16_EXPAND) = WithClass(row_16_16, kExpand);
  at(k_16_16_16_16_EXPAND) = WithClass(row_16_16_16_16, kExpand);
  at(k_16_FLOAT) = WithClass(row_16, kFloat16);
  at(k_16_16_FLOAT) = WithClass(row_16_16, kFloat16);
  at(k_16_16_16_16_FLOAT) = WithClass(row_16_16_16_16, kFloat16);
  at(k_32) = row_32;
  at(k_32_32) = row_32_32;
  at(k_32_32_32_32) = row_32_32_32_32;
  at(k_32_FLOAT) = WithClass(row_32, kFloat32);
  at(k_32_32_FLOAT) = WithClass(row_32_32, kFloat32);
  at(k_32_32_32_32_FLOAT) = WithClass(row_32_32_32_32, kFloat32);
  at(k_32_AS_8) = row_32_as_8;
  at(k_32_AS_8_8) = row_32_as_8_8;
  at(k_16_MPEG) = row_16_mpeg;
  at(k_16_16_MPEG) = row_16_16_mpeg;
  // The host builds the view of an INTERLACED format from every second row of the memory.
  at(k_8_INTERLACED) = row_8;
  at(k_32_AS_8_INTERLACED) = row_32_as_8;
  at(k_32_AS_8_8_INTERLACED) = row_32_as_8_8;
  at(k_16_INTERLACED) = row_16;
  at(k_16_MPEG_INTERLACED) = row_16_mpeg;
  at(k_16_16_MPEG_INTERLACED) = row_16_16_mpeg;
  at(k_DXN) = block(kDXN, 8);
  at(k_8_8_8_8_AS_16_16_16_16) = row_8_8_8_8;
  at(k_DXT1_AS_16_16_16_16) = block(kDXT1, 8);
  at(k_DXT2_3_AS_16_16_16_16) = block(kDXT3, 8);
  at(k_DXT4_5_AS_16_16_16_16) = block(kDXT5, 8);
  at(k_2_10_10_10_AS_16_16_16_16) = MakeTexelRow(
      kFixed,
      {MakeGridChannel(0, 10), MakeGridChannel(10, 10), MakeGridChannel(20, 10), {0, 30, 2, 10}});
  at(k_10_11_11_AS_16_16_16_16) = MakeTexelRow(
      kFixed, Repeat(MakeGridChannel(0, 11), MakeGridChannel(11, 11), MakeGridChannel(22, 10)));
  at(k_11_11_10_AS_16_16_16_16) = MakeTexelRow(
      kFixed, Repeat(MakeGridChannel(0, 10), MakeGridChannel(10, 11), MakeGridChannel(21, 11)));
  // The host widens a texel of three words to four, and no component reads the fourth.
  at(k_32_32_32_FLOAT) =
      MakeTexelRow(kFloat32, {{{0, 0, 32, 0}, {1, 0, 32, 0}, {2, 0, 32, 0}, {2, 0, 32, 0}}});
  at(k_DXT3A) = block(kDXT3A, 8);
  at(k_DXT5A) = block(kDXT5A, 8);
  at(k_CTX1) = block(kCTX1, 8);
  at(k_DXT3A_AS_1_1_1_1) = block(kDXT3A, 1);
  at(k_8_8_8_8_GAMMA_EDRAM) = row_8_8_8_8;
  at(k_2_10_10_10_FLOAT_EDRAM) = row_2_10_10_10;
  const xenos::TextureFormat byte_curve[] = {k_1_REVERSE,
                                             k_1,
                                             k_8,
                                             k_1_5_5_5,
                                             k_5_6_5,
                                             k_6_5_5,
                                             k_8_8_8_8,
                                             k_2_10_10_10,
                                             k_8_A,
                                             k_8_B,
                                             k_8_8,
                                             k_Cr_Y1_Cb_Y0_REP,
                                             k_Y1_Cr_Y0_Cb_REP,
                                             k_16_16_EDRAM,
                                             k_8_8_8_8_A,
                                             k_4_4_4_4,
                                             k_10_11_11,
                                             k_11_11_10,
                                             k_DXT1,
                                             k_DXT2_3,
                                             k_DXT4_5,
                                             k_24_8,
                                             k_16,
                                             k_16_16,
                                             k_16_FLOAT,
                                             k_16_16_FLOAT,
                                             k_32,
                                             k_32_32_32_32,
                                             k_32_FLOAT,
                                             k_32_32_32_32_FLOAT,
                                             k_32_AS_8,
                                             k_32_AS_8_8,
                                             k_8_INTERLACED,
                                             k_32_AS_8_INTERLACED,
                                             k_32_AS_8_8_INTERLACED,
                                             k_16_INTERLACED,
                                             k_10_11_11_AS_16_16_16_16,
                                             k_11_11_10_AS_16_16_16_16,
                                             k_32_32_32_FLOAT,
                                             k_DXT3A_AS_1_1_1_1,
                                             k_8_8_8_8_GAMMA_EDRAM,
                                             k_2_10_10_10_FLOAT_EDRAM};
  for (const xenos::TextureFormat format : byte_curve) {
    at(format).gamma_curve = TextureGammaCurve::kByte;
  }
  const xenos::TextureFormat unit_curve[] = {k_16_16_16_16_EDRAM,
                                             k_16_16_16_16,
                                             k_16_16_16_16_FLOAT,
                                             k_32_32,
                                             k_32_32_FLOAT,
                                             k_DXN,
                                             k_8_8_8_8_AS_16_16_16_16,
                                             k_DXT1_AS_16_16_16_16,
                                             k_DXT2_3_AS_16_16_16_16,
                                             k_DXT4_5_AS_16_16_16_16,
                                             k_2_10_10_10_AS_16_16_16_16,
                                             k_DXT3A,
                                             k_DXT5A,
                                             k_CTX1};
  for (const xenos::TextureFormat format : unit_curve) {
    at(format).gamma_curve = TextureGammaCurve::kUnit16;
  }
  const xenos::TextureFormat xyxy_signs[] = {k_16_16_EDRAM,
                                             k_16,
                                             k_16_16,
                                             k_16_16_EXPAND,
                                             k_32_32,
                                             k_16_MPEG,
                                             k_16_16_MPEG,
                                             k_16_INTERLACED,
                                             k_16_MPEG_INTERLACED,
                                             k_16_16_MPEG_INTERLACED,
                                             k_DXN,
                                             k_DXT3A,
                                             k_DXT5A,
                                             k_CTX1,
                                             k_16_FLOAT,
                                             k_16_16_FLOAT,
                                             k_32_32_FLOAT};
  for (const xenos::TextureFormat format : xyxy_signs) {
    at(format).sign_components = {0, 1, 0, 1};
  }
  for (const xenos::TextureFormat format : {k_24_8, k_24_8_FLOAT, k_16_EXPAND, k_32, k_32_FLOAT}) {
    at(format).sign_components = {0, 0, 0, 0};
  }
  for (const xenos::TextureFormat format : {k_10_11_11, k_11_11_10}) {
    at(format).sign_components = {0, 1, 2, 0};
  }
  return rows;
}

}  // namespace detail

/** The row of each texture format by its number. */
inline constexpr std::array<TextureFormatRow, 64> kTextureFormatRows =
    detail::MakeTextureFormatRows();

}  // namespace rex::gpu::fetch
