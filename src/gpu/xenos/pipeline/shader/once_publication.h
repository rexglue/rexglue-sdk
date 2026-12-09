/**
 * @file        gpu/xenos/pipeline/shader/once_publication.h
 * @brief       Shader wide data written once by the first of several translating threads.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>

namespace rex::gpu {

/**
 * Modifications of one shader can be translated on different threads, but the shader wide data
 * (bindings, binding layout identifiers) is written by the first one only. The others wait for it
 * before they count as translated, so a translated modification always has that data readable.
 */
class OncePublication {
 public:
  /**
   * Claims the write. The caller that gets true must write the data and then call Publish, on
   * every path; the others call Wait.
   */
  bool Enter() { return !entered_.test_and_set(std::memory_order_relaxed); }

  /** Makes the data written after Enter readable to IsPublished and Wait. */
  void Publish() {
    published_.store(true, std::memory_order_release);
    published_.notify_all();
  }

  /** Blocks until Publish; the data is readable on return. */
  void Wait() const { published_.wait(false, std::memory_order_acquire); }

  bool IsPublished() const { return published_.load(std::memory_order_acquire); }

  /**
   * Enter, or Wait if another caller entered first.
   *
   * @return True if the caller entered and must write and Publish.
   */
  bool EnterOrWait() {
    if (Enter()) {
      return true;
    }
    Wait();
    return false;
  }

 private:
  std::atomic_flag entered_;
  std::atomic<bool> published_{false};
};

}  // namespace rex::gpu
