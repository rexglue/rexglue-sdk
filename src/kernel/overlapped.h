/**
 * @file        kernel/overlapped.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <mutex>
#include <utility>
#include <vector>

#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/types.h>

namespace rex::kernel {

/** Returns the lock that orders overlapped completion against its observers. */
std::mutex& GetOverlappedMutex();

/**
 * Runs the writes that complete an overlapped block. An observer sees both the result and the event
 * write, or neither.
 *
 * @tparam Publish A callable taking no arguments.
 * @param publish Stores the result and sets the event.
 */
template <typename Publish>
void PublishOverlapped(Publish&& publish) {
  std::lock_guard lock(GetOverlappedMutex());
  publish();
}

/**
 * Runs the reads that observe an overlapped block.
 *
 * @tparam Observe A callable taking no arguments.
 * @param observe Reads the result.
 * @return What observe returns.
 */
template <typename Observe>
auto ObserveOverlapped(Observe&& observe) {
  std::lock_guard lock(GetOverlappedMutex());
  return observe();
}

/**
 * Queues a packet on each IO completion port of a file. A packet with an APC context of 0 queues
 * nothing, and a failed one queues only for an asynchronous file of an STFS device.
 *
 * @param objects The table that holds the port handles.
 * @param file The file whose ports receive the packet.
 * @param packet The result of the request. Its key is replaced by the key of each port.
 */
inline void NotifyIOCompletionPorts(IObjectTable& objects, FileObject& file,
                                    IOCompletionPacket& packet) {
  const bool failed = (packet.status & 0xC0000000) == 0xC0000000;
  const bool pending_failure = file.is_stfs && !file.is_synchronous;
  if (packet.apc_context == 0 || (failed && !pending_failure)) {
    return;
  }

  std::vector<std::pair<u32, X_HANDLE>> ports;
  {
    std::lock_guard<std::mutex> lock(file.completion_port_lock);
    ports = file.completion_ports;
  }

  for (const auto& port : ports) {
    auto pin = objects.Get<IOCompletionObject>(port.second);
    if (pin) {
      packet.key = port.first;
      pin->Queue(packet);
    }
  }
}

}  // namespace rex::kernel