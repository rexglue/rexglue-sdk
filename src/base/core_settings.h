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

  REX_SETTING(bool, no_scaling, false,
              "Follows host time and ignores the guest time scalar when true");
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
              "Per frame counters CSV written while the title runs, empty for none. Needs a build "
              "with perf counters",
              kInitOnly);
  REX_SETTING(f64, exit_after_seconds, 0.0,
              "Stop the run after this many seconds from the first frame, 0 for no limit. Needs a "
              "build with perf counters",
              Range{0.0, 86400.0}, kInitOnly);
  REX_SETTING(u32, exit_after_frames, 0,
              "Stop the run after this many frames, 0 for no limit. Needs a build with perf "
              "counters",
              Range{0, 100000000}, kInitOnly);
  REX_SETTING(bool, wait_timing, false,
              "Count the time the command processor waits for the title and for the GPU. Needs a "
              "build with perf counters",
              kInitOnly);
  REX_SETTING(bool, gpu_timing, false,
              "Measure GPU busy time per frame with timestamp queries. Needs a build with perf "
              "counters",
              kInitOnly);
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
