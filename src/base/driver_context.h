/**
 * @file        base/driver_context.h
 * @brief       The context an app hands every driver it starts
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

#include <rex/driver_context.h>
#include <rex/ui_thread.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/utility.h>

namespace rex {

/**
 * The host object for the UI thread. It serves IUIThread to every module and IDriverContext to
 * drivers, and forwards both to the UI system that SetUI gives.
 *
 * Without a UI, the UI thread is the thread that created the object. On it RunSynchronous,
 * RunOnUIThread, PostTask and PostToUIThread run the function immediately. From another thread
 * RunSynchronous and RunOnUIThread fail, and PostTask and PostToUIThread discard the function.
 * GetSurface fails without a UI.
 */
class REX_API AppDriverContext final : public IDriverContext, public IUIThread {
 public:
  AppDriverContext(ISettingsRegistry& settings, ILogger& logger);

  ISettingsRegistry& GetSettingsRegistry() override;
  ILogger& GetLogger() override;
  [[nodiscard]] Result<void> RunOnUIThread(MoveOnlyFunction<void()> fn) override;
  void PostToUIThread(MoveOnlyFunction<void()> fn) override;

  bool IsUIThread() const override;
  void PostTask(MoveOnlyFunction<void()> fn) override;
  [[nodiscard]] bool RunSynchronous(MoveOnlyFunction<void()> fn) override;

  /**
   * Sets the UI that the calls go to. Any thread.
   *
   * @param ui The UI system, or null for none.
   */
  void SetUI(IUIThread* ui);

 private:
  /** Returns the UI that SetUI gave, or null. */
  IUIThread* GetUI() const;

  ISettingsRegistry& settings_;
  ILogger& logger_;
  mutable std::mutex mutex_;
  IUIThread* ui_ = nullptr;
  std::thread::id init_thread_;
};

}  // namespace rex
