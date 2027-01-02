/**
 * @file        kernel/title_exit.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string_view>

#include <rex/types.h>

namespace rex::kernel {

/** Why a title exited on its own. */
enum class TitleExitReason : u8 {
  kNormalExit,     /**< The title's main thread returned. */
  kHardExit,       /**< The title called HalReturnToFirmware. */
  kTitleDataError, /**< XAM reported that title data could not be read from the disc. */
  kBugCheck,       /**< The title called KeBugCheck or KeBugCheckEx. */
};

/**
 * Returns the lowercase name of a title exit reason, for logs.
 *
 * @param reason The reason.
 * @return normal_exit, hard_exit, title_data_error or bug_check, or unknown for a value outside
 * the enum.
 */
[[nodiscard]] constexpr std::string_view GetTitleExitReasonName(TitleExitReason reason) {
  switch (reason) {
    case TitleExitReason::kNormalExit:
      return "normal_exit";
    case TitleExitReason::kHardExit:
      return "hard_exit";
    case TitleExitReason::kTitleDataError:
      return "title_data_error";
    case TitleExitReason::kBugCheck:
      return "bug_check";
  }
  return "unknown";
}

/** Why a title unloads. */
enum class TitleUnloadReason : u8 {
  kTitleExit,    /**< The program unloaded the title, such as after the title exited. */
  kRestart,      /**< The title restarts in the same process. */
  kReload,       /**< The modules above core unload for a reload. */
  kAppStop,      /**< The app stops, or a loaded runtime is destroyed. */
  kLaunchFailed, /**< The launch of the title failed. */
  kModuleUnload, /**< The module unloads and the title keeps running. */
};

/**
 * Returns the lowercase name of a title unload reason, for logs.
 *
 * @param reason The reason.
 * @return title_exit, restart, reload, app_stop, launch_failed or module_unload, or unknown for a
 * value outside the enum.
 */
[[nodiscard]] constexpr std::string_view GetTitleUnloadReasonName(TitleUnloadReason reason) {
  switch (reason) {
    case TitleUnloadReason::kTitleExit:
      return "title_exit";
    case TitleUnloadReason::kRestart:
      return "restart";
    case TitleUnloadReason::kReload:
      return "reload";
    case TitleUnloadReason::kAppStop:
      return "app_stop";
    case TitleUnloadReason::kLaunchFailed:
      return "launch_failed";
    case TitleUnloadReason::kModuleUnload:
      return "module_unload";
  }
  return "unknown";
}

/** What XAM calls to end the title. */
class ITitleExit {
 public:
  virtual ~ITitleExit() = default;

  /**
   * Terminates the title, running the terminate notifications and stopping every guest thread.
   * Does not return on a guest thread.
   */
  virtual void TerminateTitle() = 0;

  /** Reports a title exit, then terminates the title from the calling thread. */
  virtual void ExitTitle(TitleExitReason reason) = 0;
};

}  // namespace rex::kernel
