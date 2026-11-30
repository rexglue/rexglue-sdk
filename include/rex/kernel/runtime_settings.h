/**
 * @file        kernel/runtime_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>

namespace rex::kernel {

/** On by default only where the class matters: Apple silicon, whose efficiency cores it avoids. */
#if REX_PLATFORM_MAC && REX_ARCH_ARM64
inline constexpr bool kGuestThreadQoSDefault = true;
#else
inline constexpr bool kGuestThreadQoSDefault = false;
#endif

class REX_KERNEL_API RuntimeSettings final : public SettingOwner {
 public:
  REX_SETTING(u32, heap_size_mb, 256, "First shim heap segment in MiB", Range{4, 2048},
              kLockedInGame);
  REX_SETTING(u32, title_memory_mb, 480, "Title memory in MiB, 0 removes the cap", Range{0, 512},
              kLockedInGame);
  REX_SETTING(bool, writable_code_segments, false, "Load code and read only data writable",
              kLockedInGame);
  REX_SETTING(bool, protect_zero, true, "The first 64 KiB fault on any access", kLockedInGame);
  REX_SETTING(bool, protect_on_release, false, "Released memory faults on access", kLockedInGame);
  REX_SETTING(bool, scribble_heap, false, "Fill new heap memory with a pattern", kLockedInGame);
  REX_SETTING(bool, ignore_thread_priorities, true, "Ignore guest thread priorities");
  REX_SETTING(bool, ignore_thread_affinities, true, "Ignore guest thread affinities");
  REX_SETTING(bool, guest_thread_qos, kGuestThreadQoSDefault,
              "Start guest threads in the user interactive QoS class on macOS, which keeps them on "
              "the performance cores of Apple silicon",
              kLockedInGame);
  REX_SETTING(bool, ffmpeg_verbose, false, "Log FFmpeg messages for XMA decoding");
  REX_SETTING(u32, terminate_timeout_ms, 2000, "Time Unload waits for guest threads to exit",
              Range{0, 60000});

  RuntimeSettings();
};

}  // namespace rex::kernel
