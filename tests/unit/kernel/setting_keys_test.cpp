/**
 * @file        tests/unit/kernel/setting_keys_test.cpp
 * @brief       Setting keys and defaults
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include <rex/settings_registry.h>

#include "kernel/title_fixture.h"
#include "temp_folder.h"

namespace {

struct Expected {
  const char* key;
  const char* default_text;
};

constexpr Expected kSettings[] = {
    {"app.name", ""},
    {"app.root", ""},
    {"app.config_file", "{app.root}/{app.name}.toml"},
    {"app.log_root", "{app.root}/logs"},
    {"app.user_root", "{app.root}/user"},
    {"app.cache_root", "{app.user_root}/cache"},
    {"app.instance_lock", ""},
    {"apu.driver", ""},
    {"apu.mute", "false"},
    {"apu.mute_unfocused", "false"},
    {"apu.gain", "1"},
    {"apu.center_gain", "1"},
    {"apu.surround_gain", "1"},
    {"apu.lfe_gain", "1"},
    {"apu.peak_mute_threshold", "0"},
    {"apu.max_queued_frames", "8"},
    {"gpu.driver", ""},
    {"gpu.vsync", "true"},
    {"gpu.frame_limit", "0"},
    {"gpu.resolution_scale_x", "1"},
    {"gpu.resolution_scale_y", "1"},
    {"gpu.anisotropic_override", "3"},
    {"hid.drivers", ""},
    {"hid.all_pads_as_user_0", "false"},
    {"hid.vibration", "true"},
    {"hid.guide_button", "false"},
    {"hid.left_stick_deadzone", "0"},
    {"hid.right_stick_deadzone", "0"},
    {"hid.keyboard_as_pad", "false"},
    {"hid.mouse_as_right_stick", "false"},
    {"hid.mouse_sensitivity", "1"},
    {"hid.keystroke_passthrough", "false"},
    {"title.game_root", ""},
    {"title.game_writable", "false"},
    {"title.update_root", ""},
    {"title.metadata_root", ""},
    {"title.entry", "default.xex"},
    {"title.imports", ""},
    {"runtime.shim_heap_segment_mb", "256"},
    {"runtime.title_memory_mb", "480"},
    {"runtime.writable_code_segments", "false"},
    {"runtime.protect_null_page", "true"},
    {"runtime.protect_on_release", "false"},
    {"runtime.scribble_heap", "false"},
    {"runtime.ignore_thread_priorities", "true"},
    {"runtime.ignore_thread_affinities", "true"},
    {"runtime.ffmpeg_verbose", "false"},
    {"runtime.terminate_timeout_ms", "2000"},
    {"kernel.headless", "false"},
    {"kernel.user_language", "1"},
    {"kernel.user_country", "103"},
    {"kernel.license_mask", "0"},
    {"kernel.command_line", ""},
    {"log.level", "info"},
    {"log.flush_level", "warn"},
    {"log.flush_interval", "1"},
    {"log.console", "true"},
    {"log.debugger", "true"},
    {"log.file", "true"},
    {"log.file_name", ""},
    {"log.max_old_log_bytes", "0"},
    {"log.pattern", "%^%Y-%m-%d %H:%M:%S.%e %Q %-10n %j %v%$"},
    {"log.color", "false"},
    {"ui.driver", ""},
    {"ui.window_title", ""},
    {"ui.window_width", "0"},
    {"ui.window_height", "0"},
    {"ui.fullscreen", "true"},
    {"ui.fullscreen_exclusive", "false"},
    {"ui.monitor", "0"},
    {"ui.min_width", "0"},
    {"ui.min_height", "0"},
    {"ui.aspect_ratio", "stretch"},
    {"ui.resolution", ""},
    {"ui.video_mode_width", "1280"},
    {"ui.video_mode_height", "720"},
    {"ui.video_mode_refresh_rate", "60"},
    {"ui.cursor_hide_delay", "0"},
    {"clock.time_scaling", "true"},
    {"perf.profiler", "false"},
    {"perf.alloc_stack_depth", "0"},
};

}  // namespace

REX_TEST_CASE("every setting keeps its key after the owners moved", "[kernel][settings]") {
  rex::test::TempFolder folder("rex_setting_keys_");
  rex::test::KernelHost host(folder.path);
  for (const Expected& expected : kSettings) {
    INFO(expected.key);
    auto found = REX_SETTINGS().Find(expected.key);
    REQUIRE(found.has_value());
    CHECK((*found)->GetDefaultText() == expected.default_text);
  }
}
