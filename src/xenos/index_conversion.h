/**
 * @file        xenos/index_conversion.h
 * @brief       Index scans, reset index replacement and primitive type conversion
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <deque>
#include <utility>

// 128 bit SSSE3 (SSE2 integer comparison, pshufb from SSSE3), as AVX2 is above the minimum.
#include <simde/x86/ssse3.h>

#include <rex/assert.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

#define REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE 16

namespace rex::gpu {

using SIMDVectorU16 = simde__m128i;
using SIMDVectorU32 = simde__m128i;
inline SIMDVectorU16 ReplicateU16(u16 value) {
  return simde_mm_set1_epi16(static_cast<i16>(value));
}
inline SIMDVectorU32 ReplicateU32(u32 value) {
  return simde_mm_set1_epi32(static_cast<i32>(value));
}
inline SIMDVectorU16 LoadAlignedVectorU16(const u16* source) {
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(source));
}
inline SIMDVectorU32 LoadAlignedVectorU32(const u32* source) {
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(source));
}
inline void StoreUnalignedVectorU16(u16* dest, SIMDVectorU16 source) {
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(dest), source);
}
inline void StoreUnalignedVectorU32(u32* dest, SIMDVectorU32 source) {
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(dest), source);
}
static_assert(sizeof(SIMDVectorU16) == REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE,
              "REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE must reflect the vector size "
              "used");
static_assert(sizeof(SIMDVectorU32) == REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE,
              "REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE must reflect the vector size "
              "used");
inline constexpr u32 kSIMDVectorU16Elements = sizeof(SIMDVectorU16) / sizeof(u16);
inline constexpr u32 kSIMDVectorU32Elements = sizeof(SIMDVectorU32) / sizeof(u32);

/** Reports whether any 16 bit index equals the reset index. */
bool IsResetIndexUsed(const u16* source, u32 count, u16 reset_index_guest_endian);
/**
 * Reports whether the reset index and 0xFFFF occur in 16 bit indices.
 *
 * @param is_reset_index_used_out Receives whether the reset index occurs.
 * @param is_ffff_used_as_vertex_index_out Receives whether 0xFFFF occurs as a vertex index.
 */
void Get16BitResetIndexUsage(const u16* source, u32 count, u16 reset_index_guest_endian,
                             bool& is_reset_index_used_out, bool& is_ffff_used_as_vertex_index_out);
/**
 * Reports whether any 32 bit index equals the reset index after masking.
 *
 * @param low_bits_mask_guest_endian Mask of the low 24 index bits in guest endian.
 * @return True when the reset index occurs.
 */
bool IsResetIndexUsed(const u32* source, u32 count, u32 reset_index_guest_endian,
                      u32 low_bits_mask_guest_endian);
/**
 * Copies 16 bit indices, replacing the reset index with 0xFFFF.
 *
 * @param dest Receives the copied indices with the reset index replaced by 0xFFFF.
 */
void ReplaceResetIndex16To16(u16* dest, const u16* source, u32 count, u16 reset_index_guest_endian);
/**
 * Converts 16 bit indices to 32 bit, replacing the reset index with 0xFFFFFFFF. A real 0xFFFF
 * index becomes 0x0000FFFF. For use when the reset index is not 0xFFFF and 0xFFFF is also valid.
 *
 * @param dest Receives the 32 bit indices.
 */
void ReplaceResetIndex16To32(u32* dest, const u16* source, u32 count, u16 reset_index_guest_endian);
/**
 * Masks 32 bit indices to 24 bits and replaces the reset index with 0xFFFFFFFF.
 *
 * When the host supports 32 bit indices and the vertex shader swaps them, HostSwap is kNone and
 * the reset index and mask are passed swapped to the title endian. When the host supports only 24
 * bit indices, masking and comparison happen first and HostSwap then swaps the result.
 *
 * @tparam HostSwap The endian swap applied for the host.
 * @param dest Receives the masked indices after the HostSwap swap.
 */
template <xenos::Endian HostSwap>
void ReplaceResetIndex32To24(u32* dest, const u32* source, u32 count, u32 reset_index_guest_endian,
                             u32 low_bits_mask_guest_endian) {
  // The Xenos only uses the low 24 bits of the index.
  while (count &&
         (reinterpret_cast<uintptr_t>(source) & (REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE - 1))) {
    --count;
    u32 index = *(source++) & low_bits_mask_guest_endian;
    *(dest++) = index != reset_index_guest_endian ? xenos::SwapEndian(index, HostSwap) : UINT32_MAX;
  }
  if (count >= kSIMDVectorU32Elements) {
    SIMDVectorU32 reset_index_guest_endian_simd = ReplicateU32(reset_index_guest_endian);
    SIMDVectorU32 low_bits_mask_guest_endian_simd = ReplicateU32(low_bits_mask_guest_endian);
    simde__m128i host_swap_shuffle;
    if constexpr (HostSwap != xenos::Endian::kNone) {
      host_swap_shuffle = simde_mm_set_epi32(
          static_cast<i32>(xenos::SwapEndian(static_cast<u32>(0x0F0E0D0C), HostSwap)),
          static_cast<i32>(xenos::SwapEndian(static_cast<u32>(0x0B0A0908), HostSwap)),
          static_cast<i32>(xenos::SwapEndian(static_cast<u32>(0x07060504), HostSwap)),
          static_cast<i32>(xenos::SwapEndian(static_cast<u32>(0x03020100), HostSwap)));
    }
    while (count >= kSIMDVectorU32Elements) {
      count -= kSIMDVectorU32Elements;
      // The comparison gives 0 or all ones, so the result is index | (index == reset_index).
      SIMDVectorU32 source_simd = LoadAlignedVectorU32(source);
      source += kSIMDVectorU32Elements;
      SIMDVectorU32 result_simd;
      source_simd = simde_mm_and_si128(source_simd, low_bits_mask_guest_endian_simd);
      result_simd = simde_mm_or_si128(
          source_simd, simde_mm_cmpeq_epi32(source_simd, reset_index_guest_endian_simd));
      if constexpr (HostSwap != xenos::Endian::kNone) {
        result_simd = simde_mm_shuffle_epi8(result_simd, host_swap_shuffle);
      }
      StoreUnalignedVectorU32(dest, result_simd);
      dest += kSIMDVectorU32Elements;
    }
  }
  while (count--) {
    u32 index = *(source++) & low_bits_mask_guest_endian;
    *(dest++) = index != reset_index_guest_endian ? xenos::SwapEndian(index, HostSwap) : UINT32_MAX;
  }
}

struct PassthroughIndexTransform {
  u16 operator()(u16 index) const { return index; }
  u32 operator()(u32 index) const { return index; }
};
struct To24NonSwappingIndexTransform {
  u32 operator()(u32 index) const { return index & xenos::kVertexIndexMask; }
};
struct To24Swapping8In16IndexTransform {
  u32 operator()(u32 index) const {
    return xenos::SwapEndian(index, xenos::Endian::k8in16) & xenos::kVertexIndexMask;
  }
};
struct To24Swapping8In32IndexTransform {
  u32 operator()(u32 index) const {
    return xenos::SwapEndian(index, xenos::Endian::k8in32) & xenos::kVertexIndexMask;
  }
};
struct To24Swapping16In32IndexTransform {
  u32 operator()(u32 index) const {
    return xenos::SwapEndian(index, xenos::Endian::k16in32) & xenos::kVertexIndexMask;
  }
};

/** The vertex of each triangle of a fan that comes first, which gives the flat color. */
enum class FanFirstVertex : u8 {
  /** (v1, v2, v0), (v2, v3, v0), the first vertex of the triangle as in Direct3D. */
  kPrevious,
  /** (v2, v0, v1), (v3, v0, v2), the last vertex of the triangle. */
  kCurrent,
  /** (v0, v1, v2), (v0, v2, v3), the first vertex of a polygon. */
  kCenter,
};
constexpr FanFirstVertex GetFanFirstVertex(xenos::PrimitiveType type, bool provoking_vertex_last) {
  if (type == xenos::PrimitiveType::kPolygon) {
    return FanFirstVertex::kCenter;
  }
  return provoking_vertex_last ? FanFirstVertex::kCurrent : FanFirstVertex::kPrevious;
}
template <typename Index>
Index* WriteFanTriangle(Index* dest, Index center, Index previous, Index current,
                        FanFirstVertex first_vertex) {
  switch (first_vertex) {
    case FanFirstVertex::kPrevious:
      *(dest++) = previous;
      *(dest++) = current;
      *(dest++) = center;
      break;
    case FanFirstVertex::kCurrent:
      *(dest++) = current;
      *(dest++) = center;
      *(dest++) = previous;
      break;
    case FanFirstVertex::kCenter:
      *(dest++) = center;
      *(dest++) = previous;
      *(dest++) = current;
      break;
  }
  return dest;
}

/** Returns the index count of a triangle fan as a triangle list. */
constexpr u32 GetTriangleFanListIndexCount(u32 fan_index_count) {
  return fan_index_count > 2 ? (fan_index_count - 2) * 3 : 0;
}
template <typename Index, typename IndexTransform>
void TriangleFanToList(Index* dest, const Index* source, u32 source_index_count,
                       const IndexTransform& index_transform, FanFirstVertex first_vertex) {
  if (source_index_count <= 2) {
    // To match GetTriangleFanListIndexCount.
    return;
  }
  Index index_first = index_transform(source[0]);
  Index index_previous = index_transform(source[1]);
  for (u32 i = 2; i < source_index_count; ++i) {
    Index index_current = index_transform(source[i]);
    dest = WriteFanTriangle(dest, index_first, index_previous, index_current, first_vertex);
    index_previous = index_current;
  }
}

/**
 * Returns the index count of a triangle strip as a triangle list, ordered as (v0, v1, v2),
 * (v2, v1, v3), (v2, v3, v4) in Direct3D, so every other triangle swaps its first two vertices.
 */
constexpr u32 GetTriangleStripListIndexCount(u32 strip_index_count) {
  return strip_index_count > 2 ? (strip_index_count - 2) * 3 : 0;
}
template <typename Index, typename IndexTransform>
void TriangleStripToList(Index* dest, const Index* source, u32 source_index_count,
                         const IndexTransform& index_transform) {
  for (u32 i = 2; i < source_index_count; ++i) {
    Index index_first = index_transform(source[i - 2]);
    Index index_second = index_transform(source[i - 1]);
    if (i & 1) {
      std::swap(index_first, index_second);
    }
    *(dest++) = index_first;
    *(dest++) = index_second;
    *(dest++) = index_transform(source[i]);
  }
}

/**
 * Loops draw n lines for n input vertices, so two vertices draw two lines, and a loop of one
 * vertex is ignored.
 */
constexpr u32 GetLineLoopStripIndexCount(u32 loop_index_count) {
  return loop_index_count > 1 ? loop_index_count + 1 : 0;
}
template <typename Index, typename IndexTransform>
void LineLoopToStrip(Index* dest, const Index* source, u32 source_index_count,
                     const IndexTransform& index_transform) {
  if (source_index_count <= 1) {
    // To match GetLineLoopStripIndexCount.
    return;
  }
  Index index_first = index_transform(source[0]);
  dest[0] = index_first;
  for (u32 i = 1; i < source_index_count; ++i) {
    dest[i] = index_transform(source[i]);
  }
  dest[source_index_count] = index_first;
}
inline void LineLoopToStrip(u16* dest, const u16* source, u32 source_index_count,
                            [[maybe_unused]] const PassthroughIndexTransform& index_transform) {
  if (source_index_count <= 1) {
    // To match GetLineLoopStripIndexCount.
    return;
  }
  std::memcpy(dest, source, sizeof(*source) * source_index_count);
  dest[source_index_count] = source[0];
}
inline void LineLoopToStrip(u32* dest, const u32* source, u32 source_index_count,
                            [[maybe_unused]] const PassthroughIndexTransform& index_transform) {
  if (source_index_count <= 1) {
    // To match GetLineLoopStripIndexCount.
    return;
  }
  std::memcpy(dest, source, sizeof(*source) * source_index_count);
  dest[source_index_count] = source[0];
}

/** Returns the index count of a line strip as a line list of (vi, vi+1). */
constexpr u32 GetLineStripListIndexCount(u32 strip_index_count) {
  return strip_index_count > 1 ? (strip_index_count - 1) * 2 : 0;
}
template <typename Index, typename IndexTransform>
void LineStripToList(Index* dest, const Index* source, u32 source_index_count,
                     const IndexTransform& index_transform) {
  if (source_index_count <= 1) {
    // To match GetLineStripListIndexCount.
    return;
  }
  Index index_previous = index_transform(source[0]);
  for (u32 i = 1; i < source_index_count; ++i) {
    Index index_current = index_transform(source[i]);
    *(dest++) = index_previous;
    *(dest++) = index_current;
    index_previous = index_current;
  }
}

/**
 * Writes the triangles of a quad list's quad, split as GetQuadStripOrder, with the vertex that
 * gives the flat color first.
 */
template <typename Index>
Index* WriteQuadListTriangles(Index* dest, Index index_0, Index index_1, Index index_2,
                              Index index_3, bool provoking_vertex_last) {
  *(dest++) = provoking_vertex_last ? index_3 : index_0;
  *(dest++) = provoking_vertex_last ? index_0 : index_1;
  *(dest++) = provoking_vertex_last ? index_1 : index_2;
  *(dest++) = provoking_vertex_last ? index_3 : index_0;
  *(dest++) = provoking_vertex_last ? index_1 : index_2;
  *(dest++) = provoking_vertex_last ? index_2 : index_3;
  return dest;
}
constexpr u32 GetQuadListTriangleListIndexCount(u32 quad_list_index_count) {
  return (quad_list_index_count / 4) * 6;
}
template <typename Index, typename IndexTransform>
void QuadListToTriangleList(Index* dest, const Index* source, u32 source_index_count,
                            const IndexTransform& index_transform, bool provoking_vertex_last) {
  u32 quad_count = source_index_count / 4;
  for (u32 i = 0; i < quad_count; ++i) {
    dest = WriteQuadListTriangles(dest, index_transform(source[size_t{4} * i]),
                                  index_transform(source[4 * i + 1]),
                                  index_transform(source[4 * i + 2]),
                                  index_transform(source[4 * i + 3]), provoking_vertex_last);
  }
}

/** Writes the triangles of a quad strip's quad, the vertex that gives the flat color first. */
template <typename Index>
Index* WriteQuadStripTriangles(Index* dest, Index index_0, Index index_1, Index index_2,
                               Index index_3, bool provoking_vertex_last) {
  if (provoking_vertex_last) {
    *(dest++) = index_3;
    *(dest++) = index_0;
    *(dest++) = index_1;
    *(dest++) = index_3;
    *(dest++) = index_2;
    *(dest++) = index_0;
    return dest;
  }
  *(dest++) = index_0;
  *(dest++) = index_1;
  *(dest++) = index_3;
  *(dest++) = index_0;
  *(dest++) = index_3;
  *(dest++) = index_2;
  return dest;
}

/**
 * Returns the index count of a quad strip as a triangle list. Quad i is (v2i, v2i+1, v2i+3,
 * v2i+2), split between v2i and v2i+3, and a trailing odd vertex is ignored.
 */
constexpr u32 GetQuadStripTriangleListIndexCount(u32 quad_strip_index_count) {
  return quad_strip_index_count >= 4 ? (quad_strip_index_count - 2) / 2 * 6 : 0;
}
template <typename Index, typename IndexTransform>
void QuadStripToTriangleList(Index* dest, const Index* source, u32 source_index_count,
                             const IndexTransform& index_transform, bool provoking_vertex_last) {
  if (source_index_count < 4) {
    // To match GetQuadStripTriangleListIndexCount.
    return;
  }
  u32 quad_count = (source_index_count - 2) / 2;
  Index index_0 = index_transform(source[0]);
  Index index_1 = index_transform(source[1]);
  for (u32 i = 0; i < quad_count; ++i) {
    Index index_2 = index_transform(source[2 * i + 2]);
    Index index_3 = index_transform(source[2 * i + 3]);
    dest = WriteQuadStripTriangles(dest, index_0, index_1, index_2, index_3, provoking_vertex_last);
    index_0 = index_2;
    index_1 = index_3;
  }
}

/** Returns the index count of a quad strip as a quad list of (v2i, v2i+1, v2i+3, v2i+2). */
constexpr u32 GetQuadStripQuadListIndexCount(u32 quad_strip_index_count) {
  return quad_strip_index_count >= 4 ? (quad_strip_index_count - 2) / 2 * 4 : 0;
}
template <typename Index, typename IndexTransform>
void QuadStripToQuadList(Index* dest, const Index* source, u32 source_index_count,
                         const IndexTransform& index_transform) {
  if (source_index_count < 4) {
    // To match GetQuadStripQuadListIndexCount.
    return;
  }
  u32 quad_count = (source_index_count - 2) / 2;
  Index index_0 = index_transform(source[0]);
  Index index_1 = index_transform(source[1]);
  for (u32 i = 0; i < quad_count; ++i) {
    Index index_2 = index_transform(source[2 * i + 2]);
    Index index_3 = index_transform(source[2 * i + 3]);
    *(dest++) = index_0;
    *(dest++) = index_1;
    *(dest++) = index_3;
    *(dest++) = index_2;
    index_0 = index_2;
    index_1 = index_3;
  }
}

/**
 * Gathering the ranges first lets the same functions convert with and without reset, and keeps
 * the post conversion index count in sync if the guest changes reset indices meanwhile.
 */
struct SinglePrimitiveRange {
  SinglePrimitiveRange(u32 guest_offset, u32 guest_index_count, u32 host_index_count)
      : guest_offset(guest_offset),
        guest_index_count(guest_index_count),
        host_index_count(host_index_count) {}
  u32 guest_offset;
  u32 guest_index_count;
  u32 host_index_count;
};
template <std::invocable<u32> F>
u32 GetMultiPrimitiveHostIndexCountAndRanges(const F& single_primitive_guest_to_host_count,
                                             const u16* source, u32 source_index_count,
                                             u16 reset_index_guest_endian,
                                             std::deque<SinglePrimitiveRange>& ranges_append_out) {
  u32 host_total_index_count = 0;
  u32 guest_index_offset = 0;
  for (;;) {
    u32 guest_primitive_offset = guest_index_offset;
    while (guest_index_offset < source_index_count) {
      if (source[guest_index_offset] == reset_index_guest_endian) {
        break;
      }
      ++guest_index_offset;
    }
    u32 guest_primitive_index_count = guest_index_offset - guest_primitive_offset;
    u32 host_primitive_index_count =
        single_primitive_guest_to_host_count(guest_primitive_index_count);
    if (host_primitive_index_count) {
      ranges_append_out.emplace_back(guest_primitive_offset, guest_primitive_index_count,
                                     host_primitive_index_count);
      host_total_index_count += host_primitive_index_count;
    }
    if (guest_index_offset >= source_index_count) {
      break;
    }
    ++guest_index_offset;
  }
  return host_total_index_count;
}

template <std::invocable<u32> F>
u32 GetMultiPrimitiveHostIndexCountAndRanges(const F& single_primitive_guest_to_host_count,
                                             const u32* source, u32 source_index_count,
                                             u32 reset_index_guest_endian,
                                             u32 low_bits_mask_guest_endian,
                                             std::deque<SinglePrimitiveRange>& ranges_append_out) {
  u32 host_total_index_count = 0;
  u32 guest_index_offset = 0;
  for (;;) {
    u32 guest_primitive_offset = guest_index_offset;
    while (guest_index_offset < source_index_count) {
      if ((source[guest_index_offset] & low_bits_mask_guest_endian) == reset_index_guest_endian) {
        break;
      }
      ++guest_index_offset;
    }
    u32 guest_primitive_index_count = guest_index_offset - guest_primitive_offset;
    u32 host_primitive_index_count =
        single_primitive_guest_to_host_count(guest_primitive_index_count);
    if (host_primitive_index_count) {
      ranges_append_out.emplace_back(guest_primitive_offset, guest_primitive_index_count,
                                     host_primitive_index_count);
      host_total_index_count += host_primitive_index_count;
    }
    if (guest_index_offset >= source_index_count) {
      break;
    }
    ++guest_index_offset;
  }
  return host_total_index_count;
}

template <typename Index, typename IndexTransform, typename PrimitiveRangeIterator>
void ConvertSinglePrimitiveRanges(Index* dest, const Index* source,
                                  xenos::PrimitiveType source_primitive_type,
                                  xenos::PrimitiveType host_primitive_type,
                                  bool provoking_vertex_last, const IndexTransform& index_transform,
                                  const PrimitiveRangeIterator& ranges_beginning,
                                  const PrimitiveRangeIterator& ranges_end) {
  Index* dest_write_ptr = dest;
  switch (source_primitive_type) {
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kPolygon:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        TriangleFanToList(dest_write_ptr, source + range_it->guest_offset,
                          range_it->guest_index_count, index_transform,
                          GetFanFirstVertex(source_primitive_type, provoking_vertex_last));
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    case xenos::PrimitiveType::kTriangleStrip:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        TriangleStripToList(dest_write_ptr, source + range_it->guest_offset,
                            range_it->guest_index_count, index_transform);
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    case xenos::PrimitiveType::kLineLoop:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        LineLoopToStrip(dest_write_ptr, source + range_it->guest_offset,
                        range_it->guest_index_count, index_transform);
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    case xenos::PrimitiveType::kLineStrip:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        LineStripToList(dest_write_ptr, source + range_it->guest_offset,
                        range_it->guest_index_count, index_transform);
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    case xenos::PrimitiveType::kQuadList:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        QuadListToTriangleList(dest_write_ptr, source + range_it->guest_offset,
                               range_it->guest_index_count, index_transform, provoking_vertex_last);
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    case xenos::PrimitiveType::kQuadStrip:
      for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end; ++range_it) {
        if (host_primitive_type == xenos::PrimitiveType::kQuadList) {
          QuadStripToQuadList(dest_write_ptr, source + range_it->guest_offset,
                              range_it->guest_index_count, index_transform);
        } else {
          QuadStripToTriangleList(dest_write_ptr, source + range_it->guest_offset,
                                  range_it->guest_index_count, index_transform,
                                  provoking_vertex_last);
        }
        dest_write_ptr += range_it->host_index_count;
      }
      break;
    default:
      REX_UNHANDLED_CASE(source_primitive_type);
  }
}

}  // namespace rex::gpu
