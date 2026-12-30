/**
 * @file        base/core_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>

#include <rex/path_settings.h>
#include <rex/setting.h>

namespace rex {

class ClockSettings final : public SettingOwner {
 public:
  ClockSettings() : SettingOwner("clock") {}

  REX_SETTING(bool, time_scaling, true,
              "The guest clock runs at the guest time scale. When false, it follows host time");
};

class PerfSettings final : public SettingOwner {
 public:
  PerfSettings() : SettingOwner("perf") {}

  REX_SETTING(bool, profiler, false, "Start the Tracy profiler at startup when the build has it",
              kInitOnly);
  REX_SETTING(i32, alloc_stack_depth, 0,
              "Call stack frames Tracy records for each memory allocation, 0 for none",
              Range{0, 32});
  REX_SETTING(std::filesystem::path, counters_csv, "",
              "Write the per frame counters CSV to this file while the title runs. Leave it empty "
              "to write none. Works in Debug and RelWithDebInfo builds",
              kInitOnly, kNoSave, kDebugOnly);
  REX_SETTING(f64, exit_after_seconds, 0.0,
              "End the program with exit code 0 this many seconds after the first frame. Leave "
              "it at 0 for no limit. Works in Debug and RelWithDebInfo builds",
              Range{0.0, 86400.0}, kInitOnly, kNoSave, kDebugOnly);
  REX_SETTING(u32, exit_after_frames, 0,
              "End the program with exit code 0 after this many frames. Leave it at 0 for no "
              "limit. Works in Debug and RelWithDebInfo builds",
              Range{0, 100000000}, kInitOnly, kNoSave, kDebugOnly);
  REX_SETTING(bool, gpu_timing, false,
              "Measure the GPU busy time of each frame with timestamp queries. Works in Debug and "
              "RelWithDebInfo builds",
              kInitOnly, kNoSave, kDebugOnly);
};

REX_API ClockSettings& GetClockSettings();
REX_API PerfSettings& GetPerfSettings();

namespace detail {

inline void RegisterCoreSettings() {
  (void)GetClockSettings();
  (void)GetPerfSettings();
  (void)REX_PATHS();
}

}  // namespace detail

}  // namespace rex
