/**
 * @file        gpu/xenos/pipeline/shader/translation_threads.h
 * @brief       Runs groups of shader translations on several threads.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>

namespace rex::gpu {

/**
 * Runs work(state, group) once for every group in [0, group_count), and returns when all are done.
 * Each worker thread calls make_state() once and passes the state it returns to all of its groups.
 * A group runs on one thread only, so the translations of one shader belong in one group.
 *
 * @param thread_count Clamped to [1, group_count]. One thread runs the groups in order on the
 *                     caller.
 * @param make_state Returns a std::unique_ptr to the state of one thread.
 */
template <typename MakeState, typename Work>
void RunTranslationGroups(size_t group_count, size_t thread_count, MakeState&& make_state,
                          Work&& work) {
  if (!group_count) {
    return;
  }
  thread_count = std::clamp<size_t>(thread_count, 1, group_count);
  std::atomic<size_t> next_group{0};
  const auto worker = [&] {
    auto state = make_state();
    for (size_t group = next_group.fetch_add(1, std::memory_order_relaxed); group < group_count;
         group = next_group.fetch_add(1, std::memory_order_relaxed)) {
      work(*state, group);
    }
  };
  if (thread_count == 1) {
    worker();
    return;
  }
  std::vector<std::unique_ptr<platform::Thread>> threads;
  threads.reserve(thread_count);
  for (size_t i = 0; i < thread_count; ++i) {
    std::unique_ptr<platform::Thread> thread = platform::Thread::Create({}, worker);
    REX_ASSERT(thread != nullptr);
    if (thread) {
      thread->SetName("Shader Translation");
      threads.push_back(std::move(thread));
    }
  }
  if (threads.empty()) {
    worker();
  }
  // The join orders the work of the threads before the caller's later reads.
  for (const std::unique_ptr<platform::Thread>& thread : threads) {
    platform::Wait(thread.get(), false);
  }
}

}  // namespace rex::gpu
