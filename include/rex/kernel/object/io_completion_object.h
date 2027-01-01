/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        kernel/object/io_completion_object.h
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @remarks     Parts derived from Xenia (Ben Vanik, 2022).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2015).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2020).
 */

#pragma once

#include <memory>
#include <mutex>
#include <queue>

#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/types/memory.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/types/thread.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/platform/timer.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::kernel {

/** A completed request queued on an IO completion port. */
struct IOCompletionPacket {
  u32 key;         /**< Completion key of the port registration the file was bound with. */
  u32 apc_context; /**< APC context the title passed to the IO call. */
  u32 status;      /**< X_STATUS result of the IO call. */
  u32 num_bytes;
};

struct IOCompletionObject {
  /** Maximum count of the packet semaphore, so the queue holds at most this many entries. */
  static constexpr u32 kMaxPackets = 1024;

  REX_KERNEL_API IOCompletionObject();

  std::mutex packet_lock;
  /** Completed requests in arrival order, one per release of packet_semaphore. */
  std::queue<IOCompletionPacket> packets;
  /** Counts the queued packets, waited on to receive the next one. */
  std::unique_ptr<rex::platform::Semaphore> packet_semaphore;

  /** Queues a packet and wakes one waiter. */
  void Queue(const IOCompletionPacket& packet) {
    std::lock_guard<std::mutex> lock(packet_lock);
    packets.push(packet);
    packet_semaphore->Release(1, nullptr);
  }

  /**
   * Waits for a packet and dequeues it.
   *
   * @param wait_ticks The timeout in 100 nanosecond ticks, negative for relative.
   * @param out_packet Receives the packet when one arrived.
   * @return True when the wait ended because a packet was received.
   */
  REX_KERNEL_API bool Wait(u64 wait_ticks, IOCompletionPacket* out_packet);
};

}  // namespace rex::kernel
