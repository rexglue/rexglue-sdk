/**
 * @file        gpu/xenos/zero_copy_policy.h
 * @brief       Choices for a shared memory buffer that aliases guest physical memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <bit>
#include <cstdint>

#include <rex/types.h>
#include "gpu/xenos/readback_policy.h"

namespace rex::gpu::zero_copy {

/**
 * True when a host range can back the whole shared memory buffer: it covers the buffer, and its
 * start and the buffer size are multiples of the import alignment (0 or 1 means any).
 */
constexpr bool CanImportHostRange(uintptr_t address, u64 size, u64 alignment, u64 buffer_size) {
  if (!address || !buffer_size || size < buffer_size) {
    return false;
  }
  if (alignment <= 1) {
    return true;
  }
  return address % alignment == 0 && buffer_size % alignment == 0;
}

inline constexpr u32 kNoMemoryType = UINT32_MAX;

/**
 * Picks the memory type of an imported host range: allowed by the buffer and the host pointer,
 * host visible and coherent so the guest and the GPU see the same bytes without flushes, device
 * local first.
 *
 * @return The type index, or kNoMemoryType.
 */
constexpr u32 SelectImportMemoryType(u32 buffer_types, u32 host_pointer_types, u32 host_visible,
                                     u32 host_coherent, u32 device_local) {
  const u32 usable = buffer_types & host_pointer_types & host_visible & host_coherent;
  const u32 preferred = usable & device_local;
  const u32 types = preferred ? preferred : usable;
  return types ? static_cast<u32>(std::countr_zero(types)) : kNoMemoryType;
}

/** When GPU output, which lands in guest memory by itself, must be there for the guest. */
enum class OutputAwait : u8 {
  /** Whenever the GPU gets there. */
  kNone,
  /** Before the command processor next writes guest memory, signals or raises an interrupt. */
  kAtSync,
  /** Before the command processor goes on. */
  kNow,
};

/**
 * The readback mode of a resolve as an await: full waits at the resolve, some at the next sync
 * point, fast and none never wait.
 */
constexpr OutputAwait GetResolveAwait(ReadbackResolveMode mode) {
  switch (mode) {
    case ReadbackResolveMode::kFull:
      return OutputAwait::kNow;
    case ReadbackResolveMode::kSome:
      return OutputAwait::kAtSync;
    case ReadbackResolveMode::kDisabled:
    case ReadbackResolveMode::kFast:
      break;
  }
  return OutputAwait::kNone;
}

/**
 * The memexport readback settings as an await. The export writes only its own bytes, so the
 * changed bytes setting needs nothing here.
 *
 * @param readback gpu.xenos.readback_memexport, or the driver's setting.
 * @param await_at_sync gpu.xenos.readback_memexport_await_at_sync.
 * @param fast gpu.xenos.readback_memexport_fast.
 * @param sync_vertex gpu.xenos.readback_memexport_sync_vertex_exports.
 */
constexpr OutputAwait GetMemexportAwait(bool readback, bool await_at_sync, bool fast,
                                        bool used_vertex, bool used_pixel, bool sync_vertex) {
  if (!readback || (!used_vertex && !used_pixel)) {
    return OutputAwait::kNone;
  }
  if (await_at_sync) {
    return readback::IsDeferredExportAwaited(used_vertex, used_pixel, sync_vertex)
               ? OutputAwait::kAtSync
               : OutputAwait::kNone;
  }
  return fast ? OutputAwait::kNone : OutputAwait::kNow;
}

/** The stronger of two awaits, for a command whose output has several sources. */
constexpr OutputAwait CombineAwaits(OutputAwait a, OutputAwait b) {
  return static_cast<u8>(a) >= static_cast<u8>(b) ? a : b;
}

/**
 * True when a sync point awaits the queued completion work. The frame end is no guest-visible
 * event, so it never waits.
 */
constexpr bool AwaitsCompletionsAtSync(readback::GuestSync sync) {
  return sync != readback::GuestSync::kFrameEnd;
}

/**
 * True when a sync point also awaits every recorded GPU command. The GPU reads guest memory when
 * its commands run, not when they are recorded, so data the guest reuses after a fence may still
 * be read.
 *
 * @param await_reads gpu.xenos.zero_copy_await_gpu_reads.
 */
constexpr bool AwaitsRecordedWorkAtSync(readback::GuestSync sync, bool await_reads) {
  return await_reads && AwaitsCompletionsAtSync(sync);
}

/**
 * True when a memory wait submits the open submission once, so GPU output it polls for can land
 * in guest memory.
 */
constexpr bool SubmitsForMemoryWait(bool is_memory, u32 attempt, bool submission_open) {
  return is_memory && attempt == 0 && submission_open;
}

}  // namespace rex::gpu::zero_copy
