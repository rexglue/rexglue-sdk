/**
 * @file        gpu/xd3d/format.h
 * @brief       Conversions from the values of a title to host formats and states
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/gpu/xd3d.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/shader_cache.h>
#include <rex/xenos/state.h>

#include "gpu/xd3d/nri.h"

namespace rex::gpu::xd3d {

inline constexpr u32 kFormatMask = 0x3F;
inline constexpr u32 kSignShift = 9;
inline constexpr u32 kNumFormatShift = 17;
inline constexpr u32 kSwizzleShift = 18;

inline constexpr u32 kCubeFaces = 6;

xenos::TextureFormat GetTitleFormat(u32 format_word);
u32 GetLevelSize(u32 size, u32 level);
u32 GetLayerCount(const HostTextureInfo& info);
/** Returns the number of layers of a texture, or of slices in a level of a volume. */
u32 GetSliceCount(const HostTextureInfo& info, u32 level);
bool HasStencil(HostFormat format);
nri::Format GetNRIFormat(HostFormat format);
/** Sets `bgra` when the first component of the title is in the blue channel. */
HostFormat GetHostFormat(u32 title_format, bool& bgra);
/** True for a color format of 16 or 32 bits that is expanded for the host, which has no equal. */
bool IsPackedFormat(u32 title_format);
/**
 * Returns the signed format for a sampled view when every component that the title format selects
 * is signed, or `format` without such a format.
 */
nri::Format GetSampledFormat(u32 title_format, nri::Format format);
/**
 * Returns the sRGB format for a sampled view when every color component that the title format
 * selects has the gamma sign mode, or `format` without such a format.
 */
nri::Format GetLinearFormat(u32 title_format, nri::Format format);
/**
 * True for the format k_8 when every component that the title format selects has the gamma sign
 * mode. The host has no sRGB format for it, and a copy of the texels holds the linear values.
 */
bool RequiresLinearCopy(u32 title_format);
/**
 * Returns the linear value in 255ths of an 8 bit code with the gamma sign mode, as a fetch constant
 * slot reads it.
 */
constexpr u8 GetLinearByte(u32 code) {
  const u32 linear = code < 64    ? (code + 2) >> 2
                     : code < 96  ? (code - 31) >> 1
                     : code < 192 ? code - 64
                                  : 2 * code - 255;
  return static_cast<u8>(linear);
}
/**
 * Returns the largest number of an unsigned component of 8 or 16 bits when the title format selects
 * integers, or 0.
 */
u32 GetLargestInteger(u32 title_format);
/**
 * Returns true when a view of `format`, or of the linear copy of the texture, gives the values that
 * the title format selects.
 */
bool HasTitleValues(u32 title_format, nri::Format format);

/** The rows that turn each component of a host sample into the value of the title. */
struct TextureValueRows {
  std::array<f32, 4> scale;
  std::array<f32, 4> offset;
  std::array<f32, 4> limit;
  /** False when a component has a value that the rows do not give. */
  bool is_complete = true;
};

/** What the value rows of a slot are given from. */
struct TextureValueSource {
  /** The fetch constant the slot is written with. */
  xenos::TextureFetch fetch{};
  /** The title format word the view of the slot is selected with. */
  u32 view_format = 0;
  /** The host format of the bound texture. */
  nri::Format format = nri::Format::UNKNOWN;
  /** The exponent bias of the bound texture, which the fetch constant does not hold. */
  i32 exponent = 0;
  /** The host texture holds the numbers, not parts of the largest. */
  bool holds_numbers = false;
  /** The shaders of the draw apply the fetch constant themselves. */
  bool fetch_constant = false;
};

/** What a slot needs from the value rows. */
enum class TextureValueNeed : u8 {
  /** The host sample is the value. */
  kNone,
  /** The rows give the value. */
  kRows,
  /** A component has a value that the rows do not give. */
  kUnsupported,
};

/** Gives the rows of a slot. */
REX_GPU_XD3D_API TextureValueRows GetTextureValueRows(const TextureValueSource& source);
/** Returns what GetTextureValueRows answers for a slot, without the rows. */
REX_GPU_XD3D_API TextureValueNeed GetTextureValueNeed(const TextureValueSource& source);
/** Returns the fetch constant with only the fields that the rows of a slot are given from. */
xenos::TextureFetch GetTextureValueFetch(const xenos::TextureFetch& fetch);
/** The bytes of the value rows of a slot: the scale, the offset and the limit of four floats. */
inline constexpr u32 kTextureValueSlotBytes = 48;
/** Returns the slots that the value rows of a layout hold, 0 without the rows. */
u32 GetTextureValueSlots(const xenos::ShaderLayout& layout);

/** With `bgra`, the first component of the title is in the blue channel of the host format. */
nri::ComponentMapping GetSwizzle(u32 title_format, HostFormat format, bool bgra);
nri::BlendFactor GetNRIBlendFactor(xenos::BlendFactor factor);
nri::BlendOp GetNRIBlendOp(xenos::BlendOp op);
nri::CompareOp GetNRICompareOp(xenos::CompareFunction function);
nri::StencilOp GetNRIStencilOp(xenos::StencilOp op);
bool IsDepth(HostFormat format);
bool IsBlockCompressed(HostFormat format);

}  // namespace rex::gpu::xd3d
