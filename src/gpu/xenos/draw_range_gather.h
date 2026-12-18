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

#include <utility>
#include <vector>

#include <rex/bit.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/physical_memory.h"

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
 * @param ranges_out The ranges as start and length pairs in bytes, appended to.
 * @param gathered_out The constants whose ranges were appended, 64 per word.
 */
template <typename GetFetch>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3],
                                                const u32 (&pixel_bitmap)[3],
                                                const u64 (&in_sync)[2], bool allow_invalid,
                                                GetFetch&& get_fetch,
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
      u32 address = ToPhysicalAddressDwords(fetch.address);
      u32 size = fetch.size;
      ranges_out.emplace_back(address << 2, size << 2);
      gathered_out[index >> 6] |= bit;
    }
  }
  return {};
}

/** GatherVertexFetchRanges for a draw whose pixel shader fetches no vertices. */
template <typename GetFetch>
VertexFetchGatherResult GatherVertexFetchRanges(const u32 (&bitmap)[3], const u64 (&in_sync)[2],
                                                bool allow_invalid, GetFetch&& get_fetch,
                                                std::vector<std::pair<u32, u32>>& ranges_out,
                                                u64 (&gathered_out)[2]) {
  constexpr u32 kNoPixelFetches[3] = {};
  return GatherVertexFetchRanges(bitmap, kNoPixelFetches, in_sync, allow_invalid,
                                 std::forward<GetFetch>(get_fetch), ranges_out, gathered_out);
}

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
