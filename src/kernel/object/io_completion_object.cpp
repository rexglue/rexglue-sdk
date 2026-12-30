/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/kernel/object/io_completion_object.h>

#include <chrono>
#include <cstring>

#include <rex/assert.h>
#include <rex/platform/sync.h>

#include "kernel/thread_wait.h"

namespace rex::kernel {

IOCompletionObject::IOCompletionObject() {
  packet_semaphore = rex::platform::Semaphore::Create(0, kMaxPackets);
  REX_ASSERT(packet_semaphore != nullptr);
}

void IOCompletionObject::Queue(const IOCompletionPacket& packet) {
  std::unique_lock<std::mutex> lock(packet_lock);

  packets.push(packet);
  packet_semaphore->Release(1, nullptr);
}

bool IOCompletionObject::Wait(u64 wait_ticks, IOCompletionPacket* out_packet) {
  auto ms = TimeoutFromTicks(static_cast<i64>(wait_ticks));
  auto res = WaitHostObject(packet_semaphore.get(), ms);
  if (res == rex::platform::WaitResult::kSuccess) {
    std::unique_lock<std::mutex> lock(packet_lock);
    REX_ASSERT(!packets.empty());

    *out_packet = packets.front();
    packets.pop();

    return true;
  }

  return false;
}

}  // namespace rex::kernel
