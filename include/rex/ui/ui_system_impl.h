/**
 * @file        ui/ui_system_impl.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>

#include <rex/module.h>
#include <rex/platform/native_window.h>
#include <rex/result.h>
#include <rex/title.h>
#include <rex/types.h>

namespace rex {
class IAchievementRegistry;
}  // namespace rex

namespace rex::ui {

/**
 * The UI calls of the title runtime and the app. The kernel attaches and detaches the title. The
 * app runs the frame loop and sets the window handlers. A module can serve it. Only the app and
 * the kernel find it.
 */
REX_DECLARE_PRIVATE_INTERFACE(IUISystemImpl, 3)
/**
 * @param achievements The achievements the overlays show.
 * @return Ok, or the error that stops the launch.
 */
  [[nodiscard]] virtual Result<void> AttachTitle(const TitleInfo& info,
                                                 IAchievementRegistry& achievements) = 0;

  virtual void DetachTitle() = 0;

  /**
   * Sets whether a title unloads. While it does, DrawOverlays builds no frame, to prevent a thread
   * that draws overlays from waiting on a UI thread that waits for it. A DrawOverlays call that
   * waits for its frame when the flag is set returns without one, and its posted work does not
   * run.
   *
   * @param unloading True from before the guest threads stop until the unload ends.
   */
  virtual void SetTitleUnloading(bool unloading) = 0;

  /** Ends the UI frame loop and wakes it. */
  virtual void EndFrameLoop() = 0;

  /**
   * Sets the function the UI calls when the user closes the window or the driver ends. The app
   * turns it into a shutdown request.
   *
   * @param handler The function, or an empty one for none. Set and cleared on the UI thread.
   */
  virtual void SetCloseHandler(MoveOnlyFunction<void()> handler) = 0;

  /**
   * Sets the function the UI calls when the window changed size, was minimized or was restored. The
   * app points it at the graphics system.
   *
   * @param handler The function, or an empty one for none. It receives the client width and
   *        height, which are 0 while the window is minimized.
   */
  virtual void SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) = 0;

  /**
   * Sets the function the UI calls when the native window changed, as when an Android app goes to
   * the background and returns with a new window surface. The app points it at the graphics
   * system.
   *
   * @param handler The function, or an empty one for none. It receives the new window, of type
   *        kNone while the window has no surface.
   */
  virtual void SetNativeWindowChangedHandler(
      MoveOnlyFunction<void(const NativeWindow&)> handler) = 0;

  /**
   * Runs the posted work, then waits for more. UI thread only.
   *
   * @param timeout The longest wait for new work.
   * @return False when this is not the UI thread or the system is not started.
   */
  virtual bool RunTasks(std::chrono::milliseconds timeout) = 0;

  /** Begins shutdown on the UI thread. The prompts close and DrawOverlays builds no more frames. */
  virtual void BeginShutdown() = 0;

  /**
   * Runs one frame of the loop.
   *
   * @param timeout_ms The longest wait for events.
   * @return False when the loop ended.
   */
  virtual bool RunFrame(u32 timeout_ms) = 0;
};

}  // namespace rex::ui
