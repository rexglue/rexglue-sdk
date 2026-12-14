/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the vertex fetch range loop out of IssueDraw
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include <rex/bit.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/shader/shader.h"

namespace rex::gpu {

enum class VertexFetchGatherError : u8 {
  kNone,
  /** The constant has the invalid vertex type and invalid constants are not allowed. */
  kInvalidType,
  /** The constant is not a vertex fetch constant. */
  kNotVertex,
};

struct VertexFetchGatherResult {
  VertexFetchGatherError error = VertexFetchGatherError::kNone;
  /** The index of the constant that failed. */
  u32 index = 0;
  /** The constant that failed. */
  xenos::VertexFetch fetch = {};
};

/**
 * Appends the byte ranges of the vertex fetch constants in the bitmaps that are not in sync,
 * without requesting them. Stops at the first vertex shader constant with a bad type. A constant
 * only the pixel shader reads is skipped when it is not a vertex constant, as the pixel shader may
 * not reach the fetch.
 *
 * @param bitmap The vertex fetch constants the vertex shader reads, 32 per word.
 * @param pixel_bitmap The vertex fetch constants the pixel shader reads, 32 per word.
 * @param in_sync The constants whose ranges are already requested, 64 per word.
 * @param allow_invalid True to gather constants with the invalid vertex type, and texture
 *     constants as vertex ones.
 * @param get_fetch Returns the vertex fetch constant of an index.
 * @param narrow Called as narrow(index, start, length) with the byte range of a constant; may
 *     shrink it and returns true if it did. A narrowed constant is not marked as gathered, so the
 *     next draw gathers it again.
 * @param ranges_out The ranges as start and length pairs in bytes, appended to.
 * @param gathered_out The constants whose whole ranges were appended, 64 per word.
 */
template <typename GetFetch, typename Narrow>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3],
                                                const u32 (&pixel_bitmap)[3],
                                                const u64 (&in_sync)[2], bool allow_invalid,
                                                GetFetch&& get_fetch, Narrow&& narrow,
                                                std::vector<std::pair<u32, u32>>& ranges_out,
                                                u64 (&gathered_out)[2]) {
  gathered_out[0] = 0;
  gathered_out[1] = 0;
  for (u32 i = 0; i < 3; ++i) {
    u32 bits_remaining = bitmap[i] | pixel_bitmap[i];
    u32 j;
    while (rex::bit_scan_forward(bits_remaining, &j)) {
      bits_remaining &= ~(static_cast<u32>(1) << j);
      u32 index = i * 32 + j;
      u64 bit = static_cast<u64>(1) << (index & 63);
      if (in_sync[index >> 6] & bit) {
        continue;
      }
      xenos::VertexFetch fetch = get_fetch(index);
      if (fetch.type != xenos::FetchConstantType::kVertex && !(bitmap[i] & (u32{1} << j))) {
        continue;
      }
      switch (fetch.type) {
        case xenos::FetchConstantType::kVertex:
          break;
        case xenos::FetchConstantType::kInvalidVertex:
          if (allow_invalid) {
            break;
          }
          return {VertexFetchGatherError::kInvalidType, index, fetch};
        default:
          // A texture constant is read as a vertex one too when invalid constants are allowed.
          if (allow_invalid) {
            break;
          }
          return {VertexFetchGatherError::kNotVertex, index, fetch};
      }
      // The shaders mask the address too.
      u32 start = ToPhysicalAddressDwords(fetch.address) << 2;
      u32 length = static_cast<u32>(fetch.size) << 2;
      bool narrowed = narrow(index, start, length);
      ranges_out.emplace_back(start, length);
      if (!narrowed) {
        gathered_out[index >> 6] |= bit;
      }
    }
  }
  return {};
}

/** GatherVertexFetchRanges for a draw whose pixel shader fetches no vertices. */
template <typename GetFetch, typename Narrow>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3], const u64 (&in_sync)[2],
                                                bool allow_invalid, GetFetch&& get_fetch,
                                                Narrow&& narrow,
                                                std::vector<std::pair<u32, u32>>& ranges_out,
                                                u64 (&gathered_out)[2]) {
  constexpr u32 kNoPixelFetches[3] = {};
  return GatherVertexFetchRanges(bitmap, kNoPixelFetches, in_sync, allow_invalid,
                                 std::forward<GetFetch>(get_fetch), std::forward<Narrow>(narrow),
                                 ranges_out, gathered_out);
}

/** GatherVertexFetchRanges requesting the whole range of every constant. */
template <typename GetFetch>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3],
                                                const u32 (&pixel_bitmap)[3],
                                                const u64 (&in_sync)[2], bool allow_invalid,
                                                GetFetch&& get_fetch,
                                                std::vector<std::pair<u32, u32>>& ranges_out,
                                                u64 (&gathered_out)[2]) {
  return GatherVertexFetchRanges(
      bitmap, pixel_bitmap, in_sync, allow_invalid, std::forward<GetFetch>(get_fetch),
      [](u32, u32&, u32&) { return false; }, ranges_out, gathered_out);
}

/** GatherVertexFetchRanges requesting the whole range of every constant. */
template <typename GetFetch>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3], const u64 (&in_sync)[2],
                                                bool allow_invalid, GetFetch&& get_fetch,
                                                std::vector<std::pair<u32, u32>>& ranges_out,
                                                u64 (&gathered_out)[2]) {
  return GatherVertexFetchRanges(
      bitmap, in_sync, allow_invalid, std::forward<GetFetch>(get_fetch),
      [](u32, u32&, u32&) { return false; }, ranges_out, gathered_out);
}

/** Inclusive range of the vertex indices the vertex shaders of a draw start with. */
struct VertexIndexRange {
  u32 first = 0;
  u32 last = 0;
};

/**
 * Returns the range of the vertex indices of a draw. The shaders compute an index as
 * clamp((index + offset) & 0xFFFFFF, min, max). Auto generated indices are 0 to count - 1, so where
 * they do not wrap the range is the clamped first and last index.
 *
 * @param min_index VGT_MIN_VTX_INDX as the shaders get it.
 * @param max_index VGT_MAX_VTX_INDX as the shaders get it.
 * @param index_offset VGT_INDX_OFFSET.
 * @param auto_index Whether the indices are generated rather than read.
 * @param index_count The number of indices of the draw.
 * @param range_out The range, written only when the function returns true.
 * @return False when the clamp gives no usable range: the minimum above the maximum (undefined for
 *     the Vulkan clamp) or out of the 24 bit index range.
 */
inline bool GetDrawVertexIndexRange(u32 min_index, u32 max_index, u32 index_offset, bool auto_index,
                                    u32 index_count, VertexIndexRange& range_out) {
  constexpr u32 kIndexMask = xenos::kVertexIndexMask;
  if (min_index > max_index || min_index > kIndexMask) {
    return false;
  }
  // The masked index is at most 0xFFFFFF, so a larger maximum does not apply.
  const u32 clamp_max = std::min(max_index, kIndexMask);
  VertexIndexRange range{min_index, clamp_max};
  if (auto_index && index_count) {
    const u64 first = index_offset & kIndexMask;
    const u64 last = first + index_count - 1;
    if (last <= kIndexMask) {
      range.first = std::clamp(static_cast<u32>(first), min_index, clamp_max);
      range.last = std::clamp(static_cast<u32>(last), min_index, clamp_max);
    }
  }
  range_out = range;
  return true;
}

/** Whether the host vertex shader starts with the clamped guest vertex index in r0.x. */
constexpr bool IsVertexIndexInR0X(Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kVertex ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kRectangleListAsTriangleStrip;
}

/**
 * Returns the range of the vertex indices of the draw in the registers, see
 * GetDrawVertexIndexRange.
 *
 * @param range_out The range, written only when the function returns true.
 * @return False also when VGT_MIN_VTX_INDX or VGT_MAX_VTX_INDX has bits above the 24 bit index:
 *     Vulkan passes the whole registers and D3D12 the 24 bit fields, which agree only without them.
 */
inline bool GetRegisterVertexIndexRange(const xenos::RegisterFile& regs,
                                        VertexIndexRange& range_out) {
  const u32 min_index = regs.Get<u32>(xenos::Register::VGT_MIN_VTX_INDX);
  const u32 max_index = regs.Get<u32>(xenos::Register::VGT_MAX_VTX_INDX);
  if ((min_index | max_index) > xenos::kVertexIndexMask) {
    return false;
  }
  const auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  return GetDrawVertexIndexRange(
      min_index, max_index, regs.Get<xenos::reg::VGT_INDX_OFFSET>().indx_offset,
      vgt_draw_initiator.source_select == xenos::SourceSelect::kAutoIndex,
      vgt_draw_initiator.num_indices, range_out);
}

/**
 * Gets the vertex indices for bounding the memory export ranges of the vertex shader of a draw,
 * from the registers before primitive processing. A tessellated draw starts its vertex shader with
 * other values in r0.
 *
 * @param enabled The memexport_index_ranges setting.
 * @param range_out The range, written only when the function returns true.
 * @return False when not enabled, for a tessellated draw, or when the registers give no usable
 *     range.
 */
inline bool GetMemExportVertexIndexRange(const xenos::RegisterFile& regs, bool enabled,
                                         VertexIndexRange& range_out) {
  if (!enabled) {
    return false;
  }
  // As in the primitive processor.
  const auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  if (xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type) &&
      regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
          xenos::VGTOutputPath::kTessellationEnable) {
    return false;
  }
  return GetRegisterVertexIndexRange(regs, range_out);
}

/**
 * Narrows the byte range of a vertex fetch constant to the elements a binding's fetches can read
 * when every fetch from it is at the vertex index. Leaves the range unchanged otherwise.
 *
 * @param binding The vertex shader's fetches from the constant.
 * @param indices The vertex indices of the draw.
 * @param start The start of the constant's buffer in bytes, updated.
 * @param length The length of the constant's buffer in bytes, updated.
 * @return Whether the range became smaller.
 */
inline bool NarrowVertexFetchRange(const Shader::VertexBinding& binding,
                                   const VertexIndexRange& indices, u32& start, u32& length) {
  if (!length || binding.attributes.empty()) {
    return false;
  }
  i64 first_word = INT64_MAX;
  i64 end_word = INT64_MIN;
  for (const Shader::VertexBinding::Attribute& attribute : binding.attributes) {
    if (!attribute.fetched_with_vertex_index) {
      return false;
    }
    const i64 stride = attribute.fetch_instr.attributes.stride;
    const i64 offset = attribute.fetch_instr.attributes.offset;
    first_word = std::min(first_word, i64{indices.first} * stride + offset);
    // An element is up to 4 words.
    end_word = std::max(end_word, i64{indices.last} * stride + offset + 4);
  }
  const i64 buffer_start = start;
  const i64 buffer_end = buffer_start + length;
  const i64 read_start = std::clamp(buffer_start + first_word * 4, buffer_start, buffer_end);
  const i64 read_end = std::clamp(buffer_start + end_word * 4, read_start, buffer_end);
  if (read_start == buffer_start && read_end == buffer_end) {
    return false;
  }
  start = static_cast<u32>(read_start);
  length = static_cast<u32>(read_end - read_start);
  return true;
}

/**
 * Narrows the vertex fetch ranges of a draw to the indices it fetches, for GatherVertexFetchRanges.
 * A default constructed one narrows nothing.
 */
class VertexFetchRangeNarrower {
 public:
  VertexFetchRangeNarrower() = default;
  /**
   * @param vertex_shader The analyzed vertex shader.
   * @param pixel_shader The analyzed pixel shader, or null. Constants it also fetches from are not
   *     narrowed.
   * @param indices The vertex indices of the draw.
   */
  VertexFetchRangeNarrower(const Shader& vertex_shader, const Shader* pixel_shader,
                           const VertexIndexRange& indices)
      : vertex_shader_(&vertex_shader), pixel_shader_(pixel_shader), indices_(indices) {}

  bool operator()(u32 fetch_constant, u32& start, u32& length) const {
    if (!vertex_shader_) {
      return false;
    }
    if (pixel_shader_ &&
        (pixel_shader_->GetConstantRegisterMap().vertex_fetch_bitmap[fetch_constant >> 5] &
         (u32{1} << (fetch_constant & 31)))) {
      return false;
    }
    const Shader::VertexBinding* binding = vertex_shader_->GetVertexBinding(fetch_constant);
    return binding && NarrowVertexFetchRange(*binding, indices_, start, length);
  }

 private:
  const Shader* vertex_shader_ = nullptr;
  const Shader* pixel_shader_ = nullptr;
  VertexIndexRange indices_;
};

/**
 * Clears the in sync bits when guest memory was invalidated since they were set, so the next gather
 * requests the ranges again. A CPU write under a vertex buffer whose fetch constant is not
 * rewritten otherwise leaves stale data on the host until the frame ends.
 *
 * @param in_sync The constants whose ranges are already requested, 64 per word.
 * @param synced_generation The invalidation generation the bits were set under, updated.
 * @param generation The current invalidation generation of the shared memory, read before the
 *     ranges of the draw are requested.
 * @return True when the bits were cleared.
 */
inline bool RevalidateVertexFetchSync(u64 (&in_sync)[2], u64& synced_generation, u64 generation) {
  if (synced_generation == generation) {
    return false;
  }
  synced_generation = generation;
  in_sync[0] = 0;
  in_sync[1] = 0;
  return true;
}

}  // namespace rex::gpu
