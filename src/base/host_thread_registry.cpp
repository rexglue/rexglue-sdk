/**
 * @file        base/host_thread_registry.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>

#include <rex/platform/thread.h>

namespace rex::platform::detail {
namespace {

constinit std::atomic<u64> g_live_count{0};

}  // namespace

void AddThread() {
  g_live_count.fetch_add(1, std::memory_order_acq_rel);
}

void RemoveThread() {
  g_live_count.fetch_sub(1, std::memory_order_acq_rel);
}

u64 GetThreadCount() {
  return g_live_count.load(std::memory_order_acquire);
}

}  // namespace rex::platform::detail
