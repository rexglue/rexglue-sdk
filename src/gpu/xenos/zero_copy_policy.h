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

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>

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

/** How imported host memory is bound to the buffer. */
enum class HostImportBinding : u8 {
  /** The import cannot back this buffer, so guest memory is copied. */
  kUnavailable,
  kShared,
  /** The import must be a dedicated allocation of the buffer. */
  kDedicated,
};

/**
 * The binding of a host allocation import from the external buffer properties of the buffer's
 * usage: the handle type must be importable and compatible with itself.
 *
 * @param dedicated_required The import is dedicated only, or the buffer requires dedicated memory.
 * @param dedicated_available A dedicated allocation can be requested.
 */
constexpr HostImportBinding GetHostImportBinding(bool importable, bool handle_type_compatible,
                                                 bool dedicated_required,
                                                 bool dedicated_available) {
  if (!importable || !handle_type_compatible) {
    return HostImportBinding::kUnavailable;
  }
  if (dedicated_required) {
    return dedicated_available ? HostImportBinding::kDedicated : HostImportBinding::kUnavailable;
  }
  return HostImportBinding::kShared;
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
 * point, fast, on_access and none never wait.
 */
constexpr OutputAwait GetResolveAwait(ReadbackResolveMode mode) {
  switch (mode) {
    case ReadbackResolveMode::kFull:
      return OutputAwait::kNow;
    case ReadbackResolveMode::kSome:
      return OutputAwait::kAtSync;
    case ReadbackResolveMode::kDisabled:
    case ReadbackResolveMode::kFast:
    case ReadbackResolveMode::kOnAccess:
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
 * The await of output that writes imported guest memory. Even with readback off or fast it must
 * land before the next sync point, or it may overwrite what the guest wrote there after a fence.
 *
 * @param readback_await GetResolveAwait or GetMemexportAwait.
 * @param unordered gpu.xenos.zero_copy_unordered_output.
 */
constexpr OutputAwait GetZeroCopyOutputAwait(OutputAwait readback_await, bool unordered) {
  return unordered ? readback_await : CombineAwaits(readback_await, OutputAwait::kAtSync);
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

/**
 * Guest ranges that recorded GPU commands write through the buffer, kept until their submission
 * completes. Nothing watches those writes, so data converted from the old bytes in the meantime is
 * dropped once they land.
 */
class PendingGuestWrites {
 public:
  bool empty() const { return writes_.empty(); }
  size_t size() const { return writes_.size(); }

  /** Adds a range, merged into the last one when both are in one submission and touch. */
  void Add(u64 submission, u32 address, u32 length) {
    if (!length) {
      return;
    }
    if (!writes_.empty()) {
      Write& last = writes_.back();
      // Retirement follows the queue order, as the completion queue does.
      submission = std::max(submission, last.submission);
      const u64 end = u64(address) + length;
      const u64 last_end = u64(last.address) + last.length;
      if (last.submission == submission && address <= last_end && end >= last.address) {
        const u32 start = std::min(address, last.address);
        last.length = static_cast<u32>(std::max(end, last_end) - start);
        last.address = start;
        return;
      }
    }
    writes_.push_back({submission, address, length});
  }

  /** Calls written(address, length) for, and drops, each range whose submission completed. */
  template <typename Written>
  size_t Retire(u64 completed_submission, Written&& written) {
    size_t count = 0;
    while (!writes_.empty() && writes_.front().submission <= completed_submission) {
      const Write write = writes_.front();
      writes_.pop_front();
      written(write.address, write.length);
      ++count;
    }
    return count;
  }

  void Clear() { writes_.clear(); }

 private:
  struct Write {
    u64 submission;
    u32 address;
    u32 length;
  };
  std::deque<Write> writes_;
};

}  // namespace rex::gpu::zero_copy
