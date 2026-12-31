/**
 * @file        base/ui_thread.h
 * @brief       The IUIThread that every module gets
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <mutex>
#include <thread>

#include <rex/platform.h>
#include <rex/ui_thread.h>
#include <rex/utility.h>

namespace rex {

/**
 * The host object for the UI thread. It serves IUIThread to every module and forwards to the UI
 * system that SetUI gives.
 *
 * Without a UI, the UI thread is the thread that created the object. On it RunSynchronous and
 * PostTask run the function immediately. From another thread RunSynchronous fails and PostTask
 * discards the function.
 */
class REX_EXPORT_TYPE_INFO HostUIThread final : public IUIThread {
 public:
  REX_API HostUIThread();

  REX_API bool IsUIThread() const override;
  REX_API void PostTask(MoveOnlyFunction<void()> fn) override;
  [[nodiscard]] REX_API bool RunSynchronous(MoveOnlyFunction<void()> fn) override;

  /**
   * Sets the UI that the calls go to. Any thread.
   *
   * @param ui The UI system, or null for none.
   */
  REX_API void SetUI(IUIThread* ui);

 private:
  /** Returns the UI that SetUI gave, or null. */
  IUIThread* GetUI() const;

  mutable std::mutex mutex_;
  IUIThread* ui_ = nullptr;
  std::thread::id init_thread_;
};

}  // namespace rex
