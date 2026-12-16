# Settings Reference

This page lists every setting that the SDK registers, and the old setting names that the SDK accepts in their place.

A setting has a full name made of a scope and a name, such as `gpu.vsync`. Set it in the config file, in the environment or on the command line as `--gpu.vsync=false`, or from code. See [Settings](../app/settings.md) for how settings are declared and which source wins. The `title.*` settings use [title](../reference/glossary.md#title), the Xbox 360 term for a game.

## Columns

| Column | Meaning |
|---|---|
| Type | In the config file, `bool` is `true` or `false`, `i32`, `u32` and `i64` are whole numbers, `f64` is a number that can have a fraction, and `string` and `path` are quoted text. On the command line the value follows `=`, as in `--ui.window_width=1280`. |
| Default | A path default can contain another setting in braces, such as `{app.root}`, which takes the current value of that setting. |
| Restriction | See [Restriction](#restriction). |
| Meaning | Includes the range or the allowed values. Values outside them are rejected. |

### Restriction

A setting with an empty Restriction can change at any time, and the new value applies when the code that uses it next reads it.

| Restriction | Meaning |
|---|---|
| requires restart | Writable at any time. The new value takes effect at the next start. |
| init only | Set in the config file, the environment, the command line or `App::OnConfigure`. Fixed once the systems have started, right before `App::OnInit`. |
| locked in game | Writable while no game runs. Fixed from the launch of the game until it unloads. |

See [When a Setting Can Change](../app/settings.md#when-a-setting-can-change) for the exact points.

### Availability

- A setting exists while its [settings class](../app/settings.md#declaring-settings) exists. Each table gives its settings class.
- A value can be given for a setting before its settings class is registered, for example for a driver setting. The SDK keeps the value and applies it when the class registers.
- A name that no class has declared by the end of startup logs a warning when it came from the config file or the command line.
- The SDK reads an environment variable only for a registered setting.

See [Unknown Names](../app/settings.md#unknown-names).

## Settings

### app

Every program has these settings. `App` declares `app.name`, `app.root`, `app.log_root` and `app.single_instance`, and `PathSettings` declares the other three. See [Folders and Storage](../filesystem/folders-and-storage.md) for how the defaults resolve.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `app.name` | `string` | `""` | init only | Base name of the default config file and the log file. Passed to the `App` constructor and never written to the config file. |
| `app.root` | `path` | `""` | init only | Base folder that the other default paths start from. When empty, it is the [app folder](../filesystem/folders-and-storage.md#app-folder). |
| `app.config_file` | `path` | `"{app.root}/{app.name}.toml"` | init only | Config file loaded at startup. |
| `app.log_root` | `path` | `"{app.root}/logs"` | init only | Log folder. |
| `app.user_root` | `path` | `"{app.root}/user"` | init only | Saves, content packages and profile data. |
| `app.cache_root` | `path` | `"{app.user_root}/cache"` | init only | Shader and pipeline caches, and the folder `game_writes` that takes the writes to a package or disc image game until exit. When empty, the SDK keeps neither. |
| `app.single_instance` | `string` | `""` | init only | A lock name. A second copy with the same name fails to start. When empty, the app takes no lock. |

### clock

Every program has this setting. Declared by `ClockSettings` in `rexbase`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `clock.no_scaling` | `bool` | `false` |  | The guest clock follows host time and ignores the guest time scale. |

### log

Every program has these settings. Declared by [`Logger`](../app/logging.md). Each log category adds one more setting, such as [`log.categories.gpu`](#logcategories).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `log.level` | `string` | `"info"` |  | Level for categories without their own. `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` or `off`. |
| `log.flush_level` | `string` | `"warn"` | init only | Lowest level that flushes every sink immediately. Same values as `log.level`. |
| `log.flush_interval` | `i32` | `1` | init only | Seconds between flushes. 0 to 60. |
| `log.console` | `bool` | `true` | init only | Log to the terminal. |
| `log.debugger` | `bool` | `true` | init only | Log to an attached debugger, on Windows only. |
| `log.file` | `bool` | `true` | init only | Log to a file under `app.log_root`. |
| `log.file_name` | `string` | `""` | init only | Name of the log file. When empty, the file has the name of the program. See [Logging](../app/logging.md#settings). |
| `log.folder_budget` | `i64` | `0` | init only | Bytes of old log files to keep. When 0, the logger keeps all of them. 0 to 9007199254740992. |
| `log.pattern` | `string` | `"%^%Y-%m-%d %H:%M:%S.%e %Q %-10n %j %v%$"` | init only | Layout of each line, an spdlog pattern. `%Q` is the level letter, `%j` the thread and `%w` the frame number, the guest swaps so far, written as `f` and six digits. |
| `log.color` | `bool` | `false` | init only | Color the terminal output. |

### log.categories

Each log category adds a string setting named after it, such as `log.categories.gpu` for the `gpu` category, that sets the level of that category. Declared by `Logger`. See [Log Categories](../appendix/log-categories-and-macros.md#built-in-categories) for the categories of the SDK.

- The default is empty. When empty, the category follows `log.level`.
- Allowed values are `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` and `off`.
- The categories depend on the loaded SDK modules.

### perf

Every program has these settings. Declared by `PerfSettings` in `rexbase`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `perf.profiler` | `bool` | `false` | init only | Start Tracy at startup. Needs a build with Tracy. |
| `perf.alloc_stack_depth` | `i32` | `0` |  | Stack frames Tracy captures per allocation. 0 to 32. |
| `perf.counters_csv` | `path` | `""` | init only | Write the per frame counters CSV to this file while the title runs. Leave it empty to write none. Works in Debug and RelWithDebInfo builds. Never written to the config file. See [Counters CSV](../running-benchmarks.md#counters-csv). |
| `perf.exit_after_seconds` | `f64` | `0.0` | init only | End the program with exit code 0 this many seconds after the first frame. Leave it at 0 for no limit. 0.0 to 86400.0. Works in Debug and RelWithDebInfo builds. Never written to the config file. |
| `perf.exit_after_frames` | `u32` | `0` | init only | End the program with exit code 0 after this many frames. Leave it at 0 for no limit. 0 to 100000000. Works in Debug and RelWithDebInfo builds. Never written to the config file. |
| `perf.gpu_timing` | `bool` | `false` | init only | Measure the GPU busy time of each frame with timestamp queries. Works in Debug and RelWithDebInfo builds. Never written to the config file. See [Counters](../running-benchmarks.md#counters). |

### apu

Every program has these settings. Declared by [`AudioSettings`](../devices/audio.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `apu.driver` | `string` | `"sdl3"` | init only | Audio driver, `sdl3` or `none`. The driver loads only for an app that requires audio. `none` plays no sound and fails in an app that requires audio, such as a `TitleApp`. |
| `apu.mute` | `bool` | `false` |  | Mute. |
| `apu.mute_unfocused` | `bool` | `false` |  | Mute while the window has no focus. |
| `apu.gain` | `f64` | `1.0` |  | Output gain as a factor. 0.0 to 4.0. |
| `apu.center` | `f64` | `1.0` |  | Center level on a surround device. 0.0 to 2.0. |
| `apu.surround` | `f64` | `1.0` |  | Surround level on a surround device. 0.0 to 2.0. |
| `apu.lfe` | `f64` | `1.0` |  | LFE level on a surround device. 0.0 to 2.0. |
| `apu.force_stereo` | `bool` | `false` | init only | Open the device with 2 channels and fold the mix to stereo, even when the device offers more. |
| `apu.peak_limit` | `f64` | `0.0` |  | Silences a stream whose peak stays above it. When 0, the limit is off. 0.0 to 8.0. |
| `apu.max_queued_frames` | `u32` | `8` | locked in game | Frames one stream may queue. 4 to 64. |

### hid

Every program has these settings. Declared by [`InputSettings`](../devices/input.md).

- A keybind is a comma separated list of key chords such as `Shift+Up`, used while `hid.mnk_mode` is on.
- The settings overlay captures a keybind value from the keyboard.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `hid.drivers` | `string` | `"sdl3"` | init only | The input drivers to start, as names separated by commas, such as `sdl3,xinput`. Every listed driver runs. When two drivers see the same pad, the driver listed first wins. |
| `hid.shared_pads` | `bool` | `false` | init only | Every input device goes to user 0. |
| `hid.vibration` | `bool` | `true` |  | Allow vibration. |
| `hid.guide_button` | `bool` | `false` |  | Pass the guide button to the game. |
| `hid.background_input` | `bool` | `false` |  | Gamepads deliver input while the window does not have focus. When off, every gamepad reads neutral without focus and its presses are discarded. The keyboard and mouse gamepad reads neutral without focus at either value. |
| `hid.left_stick_deadzone` | `f64` | `0.0` |  | Stick movement inside this fraction of full travel is ignored. 0.0 to 0.99. |
| `hid.right_stick_deadzone` | `f64` | `0.0` |  | Stick movement inside this fraction of full travel is ignored. 0.0 to 0.99. |
| `hid.mnk_mode` | `bool` | `false` |  | Keyboard and mouse act as a gamepad. |
| `hid.mnk_mouse` | `bool` | `false` |  | The mouse moves the right stick. |
| `hid.mnk_sensitivity` | `f64` | `1.0` |  | Mouse to stick scale. 0.01 to 100.0. |
| `hid.mnk_passthrough` | `bool` | `false` |  | Keys reach the game as keystrokes. |
| `hid.keybind_a` | `string` | `"Semicolon,Space"` |  | A button. |
| `hid.keybind_b` | `string` | `"Quote,Backspace"` |  | B button. |
| `hid.keybind_x` | `string` | `"L"` |  | X button. |
| `hid.keybind_y` | `string` | `"P"` |  | Y button. |
| `hid.keybind_left_trigger` | `string` | `"Q,I"` |  | Left trigger. |
| `hid.keybind_right_trigger` | `string` | `"E,O"` |  | Right trigger. |
| `hid.keybind_left_shoulder` | `string` | `"1"` |  | Left shoulder. |
| `hid.keybind_right_shoulder` | `string` | `"3"` |  | Right shoulder. |
| `hid.keybind_lstick_up` | `string` | `"W"` |  | Left stick up. |
| `hid.keybind_lstick_down` | `string` | `"S"` |  | Left stick down. |
| `hid.keybind_lstick_left` | `string` | `"A"` |  | Left stick left. |
| `hid.keybind_lstick_right` | `string` | `"D"` |  | Left stick right. |
| `hid.keybind_lstick_press` | `string` | `"F"` |  | Left stick press. |
| `hid.keybind_rstick_up` | `string` | `"Up"` |  | Right stick up. |
| `hid.keybind_rstick_down` | `string` | `"Down"` |  | Right stick down. |
| `hid.keybind_rstick_left` | `string` | `"Left"` |  | Right stick left. |
| `hid.keybind_rstick_right` | `string` | `"Right"` |  | Right stick right. |
| `hid.keybind_rstick_press` | `string` | `"K"` |  | Right stick press. |
| `hid.keybind_dpad_up` | `string` | `"Shift+Up"` |  | D pad up. |
| `hid.keybind_dpad_down` | `string` | `"Shift+Down"` |  | D pad down. |
| `hid.keybind_dpad_left` | `string` | `"Shift+Left"` |  | D pad left. |
| `hid.keybind_dpad_right` | `string` | `"Shift+Right"` |  | D pad right. |
| `hid.keybind_back` | `string` | `"Z,Tab"` |  | Back button. |
| `hid.keybind_start` | `string` | `"X,Return"` |  | Start button. |
| `hid.keybind_guide` | `string` | `""` |  | Guide button. |

### hid.sdl

These settings exist while the SDL3 input driver is selected. Declared by `SDL3InputDriver` in `rexhid-sdl3`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `hid.sdl.mappings_file` | `path` | `"{app.root}/gamecontrollerdb.txt"` | init only | SDL gamepad mappings file. |

### gpu

Every program has these settings. Declared by [`GraphicsSettings`](../devices/graphics.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.driver` | `string` | `"any"` | init only | `d3d12`, `vulkan`, `null`, `none` or `any`. `any` is `d3d12` on Windows and `vulkan` elsewhere. `null` runs the graphics commands of the game and shows no picture. `none` fails in an app that requires graphics, such as a `TitleApp`. |
| `gpu.vsync` | `bool` | `true` |  | Wait for vblank when presenting. Vulkan then presents with mailbox, else immediate, and uses FIFO only when both are disallowed. D3D12 waits for vblank. |
| `gpu.frame_limit` | `f64` | `0.0` |  | Most presents per second. When 0, there is no limit. 0.0 to 1000.0. |
| `gpu.precise_pacing` | `bool` | `false` |  | Wake the guest vblank thread and the `gpu.frame_limit` wait on time: they sleep until a quarter millisecond before the deadline (`mach_wait_until` on macOS, an absolute `clock_nanosleep` on Linux, the high resolution timer on Windows) and spin the rest. A plain sleep on macOS and Linux can wake hundreds of microseconds late. Costs some CPU on those two threads. |
| `gpu.vblank_rate` | `f64` | `0.0` |  | Guest vblank rate in Hz. When 0, it is the refresh rate of the video mode. A game that presents on vblank is capped to this rate, and the refresh rate the game reads does not change. Ignored when `gpu.vsync` is off. 0.0 to 1000.0, and a value above 0 and below 1.0 counts as 1.0. |
| `gpu.resolution_scale_x` | `i32` | `1` | requires restart | Horizontal draw resolution scale. 1 to 8. |
| `gpu.resolution_scale_y` | `i32` | `1` | requires restart | Vertical draw resolution scale. 1 to 8. |
| `gpu.anisotropic_override` | `i32` | `3` |  | Anisotropic filter. When -1, the game chooses the filter. When 0, the filter is off. Values 1 to 5 select 1x to 16x. |

### gpu.xenos

These settings exist while a Xenos driver is initialized, with any host API. Declared by `XenosSettings`, a base class of `XenosGraphicsDriverBase`.

#### Presentation

How the finished frame is shown in the window.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.present_letterbox` | `bool` | `true` |  | Keep the aspect ratio of the game with bars. |
| `gpu.xenos.present_aspect` | `string` | `""` |  | Aspect ratio of the presented image as `W:H`, such as `16:9`. When empty or invalid, the image has the ratio of the video mode. Each term is 1 to 4095, and the ratio is 16:1 to 1:16. Never written to the config file. See [Picture and Frame Rate](../devices/graphics.md#picture-and-frame-rate). |
| `gpu.xenos.present_safe_area_x` | `i32` | `90` |  | The horizontal safe area as a percent of the screen. 50 to 100. |
| `gpu.xenos.present_safe_area_y` | `i32` | `90` |  | The vertical safe area as a percent of the screen. 50 to 100. |
| `gpu.xenos.present_allow_overscan_cutoff` | `bool` | `false` |  | Allow the presented image to cut off the overscan area. |
| `gpu.xenos.present_dither` | `bool` | `false` |  | Dither when presenting to an 8 bit swap chain. |
| `gpu.xenos.swap_post_effect` | `string` | `"none"` | requires restart | Antialiasing filter applied to the final image. `none`, `fxaa` or `fxaa_extreme`. |

#### Readback

Copies of GPU results back to guest memory, for games that read what they rendered. See [Readback Settings](#readback-settings).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.readback_resolve` | `string` | `"none"` |  | Copies the result of each render to texture resolve back to guest memory, for games that read it. `none` is off. `fast` copies the previous result of the same resolve, and waits only when the GPU has not finished copying that result yet. `some` copies only the first result of each resolve and never waits after that. `full` waits for the GPU and copies every resolve, which is slow. `on_access` leaves each result in GPU memory and copies it to guest memory when the CPU first reads or writes its destination, from the accessing thread, waiting for the GPU only then; a result whose commands were not yet submitted is copied at a later access, and the commands are submitted before the next fence, interrupt, coherency request or other command processor write to guest memory. A release or allocation of the memory, or a file read into it, drops the result instead, and a file write from it copies it first. Scaled resolves are scaled down into the GPU copy of guest memory first. With `gpu.xenos.zero_copy_shared_memory` the access only waits for the resolve. See [Readback Settings](#readback-settings). |
| `gpu.xenos.readback_memexport` | `bool` | `true` |  | Copies data that shaders write with memory export back to guest memory, which keeps guest memory coherent and costs GPU and CPU synchronization. See [Readback Settings](#readback-settings). |
| `gpu.xenos.readback_memexport_fast` | `bool` | `true` |  | Use the fast double buffered memexport readback when possible. It falls back to the full synchronous readback. |
| `gpu.xenos.readback_memexport_changed_bytes` | `bool` | `false` |  | Memexport readback writes to guest memory only the bytes a draw changed, instead of each whole export range, so CPU writes to the rest of a range made after the draw are kept. Each such draw also copies its export ranges on the GPU before it runs, and readback slots are twice as large. A byte the draw wrote with the value it already had is not written back. With `gpu.xenos.readback_memexport_fast`, a draw's changes are written at a later memexport draw once its copy completed; changes of all draws are written in draw order, and before any whole range readback or staged export writes guest memory. The `memexport_readback_changed_bytes` counter counts the bytes written. |
| `gpu.xenos.readback_memexport_await_at_sync` | `bool` | `false` |  | Memexport readback records the copy of each export at the draw but writes guest memory only at the next guest sync point: a fence, an interrupt, a coherency request or the end of the frame. One wait for the GPU there covers every export since the last one, instead of a wait per draw. Replaces `gpu.xenos.readback_memexport_fast` and the full readback while on. Works with `gpu.xenos.readback_memexport_changed_bytes`, which then keeps the snapshot from before the first draw of the same ranges since the last sync point. CPU writes to an export range between the draw and the sync point are overwritten unless changed bytes is on. A resolve read back to guest memory first writes the staged exports. A draw or copy also writes them first when its indices, which the CPU may read, overlap an export range, or when a CPU write since the export made the GPU copy of an export range stale, so it is not reloaded from guest memory without the output. A CPU write racing with the draw that follows it can still miss this. Keeping the snapshot is skipped when a later export overlaps the same ranges, and that draw's output is staged whole. |
| `gpu.xenos.readback_memexport_sync_vertex_exports` | `bool` | `true` |  | With `gpu.xenos.readback_memexport_await_at_sync`, exports from vertex shaders are also written at fences, interrupts and coherency requests. Off leaves them for the next sync point that writes a pixel shader export, or the end of the frame, which saves a GPU wait when vertex exports only feed later draws. |
| `gpu.xenos.readback_resolve_mirror` | `bool` | `false` |  | With draw resolution scaling and `gpu.xenos.readback_resolve` on, also write each resolve, scaled down, to the GPU copy of guest memory. A CPU write into part of such a resolve then makes textures over any of it load that copy with the write, instead of the scaled data without it. |
| `gpu.xenos.readback_resolve_half_pixel_offset` | `bool` | `false` |  | With draw resolution scaling active, sample from the center of each scaled block when a resolve readback scales down. |
| `gpu.xenos.zero_copy_shared_memory` | `bool` | `false` | requires restart | Imports guest memory as the GPU shared memory buffer when the device can: Vulkan with `VK_EXT_external_memory_host`, Direct3D 12 with heaps opened from an existing address. Nothing is uploaded, and resolve and memory export output lands in guest memory by itself once the GPU runs it, so readback waits instead of copying. `gpu.xenos.readback_resolve` `full` and the full memexport readback wait at the command, `some`, `gpu.xenos.readback_memexport_await_at_sync`, `none` and `fast` wait at the next fence, interrupt, coherency request or other command processor write to guest memory (`none` and `fast` never wait with `gpu.xenos.zero_copy_unordered_output`). With readback off the output still lands in guest memory. A scaled resolve also writes its scaled down copy into guest memory. A memory wait submits the recorded commands once, so output it polls for can land. Fast on unified memory GPUs such as Apple silicon, slow on discrete GPUs, where every GPU access to guest memory crosses the bus. Falls back to the copied buffer when the import fails. |
| `gpu.xenos.zero_copy_await_gpu_reads` | `bool` | `false` |  | With `gpu.xenos.zero_copy_shared_memory`, fences, interrupts and coherency requests also wait for every recorded GPU command. The GPU reads guest memory when its commands run, not when they are recorded, while fences are stored when the command processor reads them, so a game that reuses vertex, index or texture data after a fence may change it before the GPU read it. Costs one GPU round trip per such point. |
| `gpu.xenos.zero_copy_unordered_output` | `bool` | `false` |  | With `gpu.xenos.zero_copy_shared_memory`, resolves with `gpu.xenos.readback_resolve` `none` or `fast`, and memory exports with their readback off, fast, or not awaited for vertex exports, are not awaited at the next fence, interrupt, coherency request or command processor write to guest memory. Saves a GPU wait there, but the output may land after the guest was told the work is done and overwrite what it wrote to that memory since. |

#### Shaders and Caches

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.store_shaders` | `bool` | `true` |  | Cache compiled shaders on disk. |
| `gpu.xenos.async_shader_compilation` | `bool` | `true` |  | Compile shaders and pipelines on background threads. Brief artifacts can appear until compilation finishes. |
| `gpu.xenos.async_memexport_sync` | `bool` | `false` |  | With `gpu.xenos.async_shader_compilation`, create the pipeline of a draw whose vertex or pixel shader uses memory export at the draw, instead of skipping the draw until a background thread has created it. A skipped memory export draw loses its writes to guest memory, which later frames may not redo. The first draw of each such pipeline can hitch. A draw that needs a pipeline already queued for a background thread waits for the queued pipelines to finish, unless `gpu.xenos.async_expedite` is on. |
| `gpu.xenos.async_expedite` | `bool` | `false` |  | When a draw that must not be skipped needs a pipeline still queued for a background thread, create that pipeline at the draw, or wait only for the thread already building it, instead of waiting for every queued pipeline. The other queued pipelines keep building in the background. Today this applies to the draws `gpu.xenos.async_memexport_sync` keeps. |
| `gpu.xenos.async_await_kept_targets` | `bool` | `true` |  | With `gpu.xenos.async_shader_compilation`, a draw into a render target that keeps its contents past the frame waits for its pipeline instead of being skipped while a background thread creates it: a render target at most 2 EDRAM tiles (160 pixels without MSAA) wide, which holds generated data such as simulation state or lookup tables, or one not drawn in any of the 4 frames before, such as a one-off render to a texture. A skipped draw there leaves its output out of what the title resolves, and no later frame draws it again. The first draw of each pipeline into such a render target can hitch, and every render target is new in the first frames. With `gpu.vulkan.late_bind_awaited_pipelines`, the creation threads create those pipelines and the submission binds them late. A draw whose shaders `gpu.vulkan.async_shader_translation` would translate in the background translates them at the draw instead. |
| `gpu.xenos.pipeline_storage_background_warmup` | `bool` | `false` | requires restart | Create the pipelines loaded from the shader storage on background threads while the title starts, instead of before the first draw. A draw waits for its stored pipeline if that one is not created yet, and no draw is skipped while the warm-up runs. On Vulkan the stored shaders are also translated on those threads. When off, the storage is loaded in full before the command processor goes on. |
| `gpu.xenos.dump_shaders` | `string` | `""` |  | Shader dump folder. When empty, the driver dumps no shaders. |
| `gpu.xenos.texture_cache_memory_limit_render_to_texture` | `i32` | `24` | requires restart | The texture cache memory limit for render to texture, in MB. 1 to 256. |
| `gpu.xenos.texture_cache_memory_limit_soft` | `i32` | `384` | requires restart | The soft texture cache memory limit in MB. 64 to 4096. |
| `gpu.xenos.texture_cache_memory_limit_hard` | `i32` | `768` | requires restart | The hard texture cache memory limit in MB. 128 to 8192. |
| `gpu.xenos.texture_cache_memory_limit_soft_lifetime` | `i32` | `30` |  | How many seconds a texture may exceed the soft limit before it is removed. 1 to 3600. |
| `gpu.xenos.texture_compare_texels` | `bool` | `false` |  | When a CPU write outdates a texture, hash its texels in guest memory and keep the loaded texture if they hash as the loaded ones. A write to a page outdates every texture over that page, also when it changes only other data there, such as the padding of small mips. The base level and the mips are compared separately, and their texels are hashed from their second load on, so the first such write after a texture is created still loads it. Ranges that hold data the GPU wrote, by a resolve or memory export, now or since the last load, and scaled resolves always load. Has no effect with `gpu.xenos.zero_copy_shared_memory`, where the GPU reads guest memory when its commands run. Both drivers. |
| `gpu.xenos.primitive_processor_cache_min_indices` | `i32` | `0` |  | The smallest index count for which the primitive processor caches a result. 0 to 1000000. |

#### Compatibility Switches

Leave these at the default. Change one only to test whether it removes a rendering fault in one game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.query_occlusion_fake_sample_count` | `i32` | `1000` |  | The sample count that the game receives for an occlusion query that the host does not run, such as while `gpu.xenos.occlusion_query_enable` is off. 1 to 100000. |
| `gpu.xenos.allow_invalid_fetch_constants` | `bool` | `false` |  | Use a fetch constant of the invalid type, and read a texture fetch constant a vertex fetch names as a vertex one. When off, the fetch or the draw is skipped with a warning. |
| `gpu.xenos.mrt_edram_used_range_clamp_to_min` | `bool` | `true` |  | Clamp the used EDRAM range of multiple render targets to the minimum. |
| `gpu.xenos.render_target_ranges_from_scissor_top` | `bool` | `false` |  | Start the EDRAM range that a draw takes in each render target at the window scissor top, rather than at the render target's base, when the scissor starts below the top row, and don't clamp it to the base of the next render target. Fixes resolves copying stale data from surfaces placed so that only the rows past their scissor top are in EDRAM, such as a predicated tile drawn without a window offset under a scissor that starts partway down. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` | `bool` | `true` |  | Run the vertex shader of an unclipped draw on the CPU when render targets use pixel shader interlock, which is the `rov` path on Direct3D 12 and the `fsi` path on Vulkan. |
| `gpu.xenos.pre_mask_resolve_l2_block` | `bool` | `true` |  | Mask scaled resolve L2 blocks to the write range before iterating. |
| `gpu.xenos.force_convert_line_loops_to_strips` | `bool` | `false` |  | Convert line loops to line strips. |
| `gpu.xenos.force_convert_quad_lists_to_triangle_lists` | `bool` | `false` |  | Convert quad lists to triangle lists. |
| `gpu.xenos.force_convert_triangle_fans_to_lists` | `bool` | `false` |  | Convert triangle fans to triangle lists. |
| `gpu.xenos.convert_2d_strips` | `bool` | `false` |  | Draw the 2D line strip and 2D triangle strip primitive types as line and triangle strips, through the vertex shader and with primitive reset as other strips. Neither is polygonal, so 2D triangle strips are not culled and are always filled. The XDK documentation does not say how the console draws them, so this is unverified. The 2D copy and fill rectangle lists are still dropped. Both drivers. |
| `gpu.xenos.convert_quad_strips_and_polygons` | `bool` | `false` |  | Draw quad strips and polygons, which Direct3D on the console never draws, as triangle lists. Quad `i` of a strip is vertices `2i`, `2i + 1`, `2i + 3` and `2i + 2`, split into triangles as quad lists are, and a trailing odd vertex is dropped. A polygon is drawn as a triangle fan, and its edge flags are ignored. With discrete or continuous tessellation, a quad strip is tessellated as the quad list of the same quads. Off, such draws are dropped with an error. Both drivers. |
| `gpu.xenos.half_pixel_offset` | `bool` | `true` |  | Apply the half pixel offset. |
| `gpu.xenos.resolve_resolution_scale_fill_half_pixel_offset` | `bool` | `true` |  | Fill the half pixel offset during a resolve with resolution scaling. Not done with `gpu.xenos.cover_whole_guest_pixels`. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu` | `bool` | `true` |  | Run the vertex shader of an unclipped draw on the CPU. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` | `bool` | `false` |  | Run the vertex shader of an unclipped draw on the CPU, with the scissor applied. |
| `gpu.xenos.clear_memory_page_state` | `bool` | `true` |  | Refresh page valid state from GPU written memory each frame. Turning it off can break coherency. |
| `gpu.xenos.exact_write_invalidation` | `bool` | `false` | requires restart | Invalidate only the pages a CPU write touches, instead of widening up to the nearest GPU written pages within 64 pages. Fewer texture reloads and uploads, more write faults. |
| `gpu.xenos.vertex_buffer_cpu_write_sync` | `bool` | `false` |  | Request the vertex buffers of a draw from the shared memory again after any CPU write has invalidated guest memory since the previous draw, even when their vertex fetch constants are unchanged. Off requests each vertex fetch constant once per frame until a register write changes it, so a title that writes a vertex buffer between draws without resending its fetch constant draws the old data until the frame ends. On costs a range request per vertex fetch constant for draws after such a write. Both drivers. |
| `gpu.xenos.index_range_requests` | `bool` | `false` |  | Request only the part of a vertex buffer a draw can fetch: the elements from its lowest to its highest vertex index (the `VGT_MIN_VTX_INDX`/`VGT_MAX_VTX_INDX` clamp for indexed draws, the first and last generated index for auto-indexed ones), when every fetch the vertex shader makes from that buffer uses the vertex index it starts with. Buffers fetched any other way, also fetched by the pixel shader, or drawn through tessellation are still requested whole. A title that fills a buffer draw by draw then takes fewer write faults and uploads on pages only later draws read. On costs a range request per narrowed buffer per draw, since a narrowed buffer is not marked as requested for the frame. Off requests the whole buffer of each vertex fetch constant. Both drivers. |
| `gpu.xenos.memexport_unknown_streams` | `bool` | `false` | requires restart | Do the memory exports of a shader whose eA is not a MAD with a stream constant addend, such as an eA from a relatively addressed constant. The driver cannot know where these write, so each draw that may do one marks all of guest memory as GPU written, which can reload many textures. Off drops those exports. The `memexport_whole_memory_draws` counter counts such draws. |
| `gpu.xenos.memexport_console_conversion` | `bool` | `false` | requires restart | Convert the data of memory exports with the console model instead of the Direct3D rules: a NaN saturates like an infinity of its sign instead of becoming 0, normalized channels are truncated to 23 bit fixed point and rounded half up, integer channels round half up (a negative value steps away from zero only from a fraction of 0.5 + 2^(n-24) for an n bit channel), and with swap_rb set `32_FLOAT` exports alpha and `32_32_FLOAT` red and alpha. Both drivers. |
| `gpu.xenos.memexport_index_ranges` | `bool` | `false` |  | Bound the memory export ranges of a vertex shader by the vertex indices of the draw. When the shader computes the export index from the vertex index it starts with, outside conditions and loops, the driver follows that computation from the lowest to the highest vertex index of the draw (found as for `gpu.xenos.index_range_requests`) with the float constants, rounding outward as the GPU may round, so each range covers only the elements the draw can write. Ranges that overlap or touch are merged. An index computed any other way, a pixel shader export or a tessellated draw still gets the whole stream. Less guest memory is requested, marked as GPU written and read back per draw. Off uses the whole stream of each export. Vulkan only. |
| `gpu.xenos.occlusion_query_enable` | `bool` | `true` |  | Handle occlusion queries on the host. |
| `gpu.xenos.zpd_query_lifecycle` | `bool` | `false` |  | Measure each occlusion query from its begin report to its end report with host queries, even when the two reports are at different addresses or the query spans submissions. A query whose host measurement fails gets `gpu.xenos.query_occlusion_fake_sample_count`, and a host failure turns host queries off for the session. When off, one host query runs per report address and the first mismatch turns host queries off. |
| `gpu.xenos.zpd_async_retire` | `bool` | `false` |  | With `gpu.xenos.zpd_query_lifecycle`, an occlusion query end report no longer waits for the GPU: the end marker stays in the report until the GPU finishes the query, then the result is written, as on hardware. The command processor submits the pending work when it runs out of commands, and waits for it before a later command writes guest memory (a fence, memory write or scratch register) or raises an interrupt, so the result still lands before them; a title that ends its queries just before such a command waits about as long as with the setting off. On Vulkan with host query reset (Vulkan 1.2 or `VK_EXT_host_query_reset`), finished queries are reset on the host. When off, each end report ends the submission and waits for the GPU. |
| `gpu.xenos.zpd_await_pending_pipelines` | `bool` | `true` |  | With `gpu.xenos.zpd_query_lifecycle`, a draw inside an occlusion query whose pipeline `gpu.xenos.async_shader_compilation` is still creating waits for that pipeline (creating it on the command processor thread when no creation thread has started it) instead of being skipped, so the query counts it. Draws outside queries are still skipped. When off, such draws are skipped and add nothing to the query. |
| `gpu.xenos.zpd_running_counter` | `bool` | `false` |  | With `gpu.xenos.zpd_query_lifecycle`, occlusion reports work like a running sample counter: host queries measure the samples between one report and the next while any guest query is open, and every report, begin or end, gets the running sum, written in report order. Overlapping queries (a second begin before the first end) then each get their own end minus begin, and a query issued again before its end, while no other query is open, restarts. The sum restarts at 0 whenever no query is open, so a query that overlaps no other gets 0 at its begin and its count at its end, as with the setting off. If host queries stop or fail while queries are open, later reports keep the running sum and add the fake sample count for each end and each interval not measured, so end minus begin stays a count. Turning this setting off takes effect once the open queries end, or at the next begin. A begin while another query is open waits for the GPU like an end does, unless `gpu.xenos.zpd_async_retire` is on. When off, a begin during an open query restarts the lifecycle query and the earlier query's end gets the later query's partial count. |
| `gpu.xenos.zpd_interlock_counter` | `bool` | `false` | requires restart | On the interlock render target path (`gpu.vulkan.render_target_path=fsi` or `gpu.d3d12.render_target_path=rov`), measure occlusion queries (`EVENT_WRITE_ZPD`) by counting, in the pixel shader, the samples that pass its depth and stencil test, instead of with host occlusion queries, which on this path count every covered sample whatever the test. Each host query index gets a counter slot of 16 copies in separate 128-byte lines; a pixel adds to the copy of its position in a 4x4 tile, after its last EDRAM access, and the readback sums the copies. A query begins by clearing its slot and ends by copying it back, outside render passes, and keeps counting across render passes, so `gpu.vulkan.zpd_in_pass_segments` does not apply. Works with and without `gpu.xenos.zpd_query_lifecycle`. Visibility surveys (`gpu.xenos.viz_predication`) still use host occlusion queries. |
| `gpu.xenos.viz_predication` | `bool` | `false` |  | Visibility queries (`PM4_VIZ_QUERY`, Direct3D conditional surveys and conditional rendering) skip the conditional draws of an ID its survey found not visible. Each survey, the draws between its begin and end with `PA_SC_VIZ_QUERY` enabled for the ID, runs in a host occlusion query whose result stays on the GPU and predicates the later draws that name the ID (UseVizQuery: bit 8 of the draw packet's first dword with DMA indices, bit 6 with auto indices), so nothing waits for the GPU. Survey draws that kill their pixels after hierarchical Z are drawn depth-only without depth or stencil writes, where before they were dropped. An ID stays visible, as with the setting off, when its survey was not measured exactly: an occlusion query was open or began during it, a submission ended inside it, a survey draw was skipped (for example while `gpu.xenos.async_shader_compilation` creates its pipeline), or its end named another ID. Draws that export to memory are never skipped. `PA_SC_VIZ_QUERY_STATUS` keeps reading visible. Needs `VK_EXT_conditional_rendering` on Vulkan; Direct3D 12 uses `SetPredication`. When off, every conditional draw is drawn and killed survey draws are dropped. |
| `gpu.xenos.screen_extent_init_empty` | `bool` | `false` |  | Screen extent queries (`D3DQUERYTYPE_SCREENEXTENT`, the `SCREEN_EXT_INIT` event and the `PM4_EVENT_WRITE_EXT` report) report the empty box, min above max on every axis with X and Y at tile 1023 to 0 and Z at 2047 to 0, when no draw packet came since the last `SCREEN_EXT_INIT`. After a draw, and before the first `SCREEN_EXT_INIT`, they report the whole screen (tiles 0 to 1024) and the whole Z range (0 to 2047), as draw positions are not tracked without `gpu.xenos.screen_extent_draw_bounds`. When off, every report is the whole screen with Z 0 to 1. |
| `gpu.xenos.screen_extent_draw_bounds` | `bool` | `false` |  | Screen extent queries (`D3DQUERYTYPE_SCREENEXTENT`) report a box around the draws since the last `SCREEN_EXT_INIT`, in tiles of 8 pixels with the max side exclusive, and the empty box when there were none. Where the vertex shader can run on the CPU (no texture fetches, no tessellation, and up to 65536 shader instructions each frame, about 1 ms) the box is that of the vertices, with the size of points and lines. Other draws, draws with a vertex behind the camera and draws of vertices the GPU wrote count as the viewport with its guard band. The box ends at the scissor unless the title asked for extents before the surface clip (`D3DSEQM_PRECLIP`, the default on the console). Hidden and culled pixels are not left out, so the box is never too small but may be larger than the one of the console. Replaces `gpu.xenos.screen_extent_init_empty` when on. |
| `gpu.xenos.fill_lacking_components` | `bool` | `false` | requires restart | Read the components that 2- and 3-component texture formats lack from their own, as the console does: 8_8, 16_16, 32_32, DXN, CTX1 and the other 2-component formats as RGRG, and 5_6_5, 6_5_5, 10_11_11, 11_11_10 and the other 3-component formats as RGBR. Off, they read as RGGG and RGBB. |
| `gpu.xenos.depth_bias_decal_clamp` | `f64` | `0.0` |  | Smallest positive polygon offset on host render targets, so projected decals with tiny offsets don't fight with the surface under them. A negative slope scale becomes 0 when the offset is raised. 0 leaves the offset as the title sets it. 0 to 1. |
| `gpu.xenos.cp_counter_vblank_only` | `bool` | `false` |  | Advance the command processor counter, which event writes with the use counter bit store, only on vblank. When off, each swap advances it too, so it counts both vblanks and swaps. |
| `gpu.xenos.v_counter_scanout` | `bool` | `false` |  | Make the display line counter register (D1MODE_V_COUNTER) run through the lines of each frame, blanking included, at the vblank rate in effect, with the blank starting on the line past the last active one. When off, every read returns that first blank line. |
| `gpu.xenos.register_reset_defaults` | `bool` | `false` | requires restart | When a title attaches, set the context registers that the console resets to non-zero values (maximum vertex index, primitive reset index, screen scissor, back face stencil masks, point and line size, vertex reuse depth, guard band adjust, AA mask) to those values. When off, they start at 0 until the title writes them. Tessellation levels stay at 0. |
| `gpu.xenos.native_2x_msaa` | `bool` | `true` |  | Use native 2x MSAA. |
| `gpu.xenos.depth_float24_round` | `bool` | `false` |  | Round float24 depth values. |
| `gpu.xenos.depth_float24_convert_in_pixel_shader` | `bool` | `false` |  | Convert float24 depth in the pixel shader. |
| `gpu.xenos.depth_float24_guest_precision` | `bool` | `false` | requires restart | Track the EDRAM ranges whose float24 depth has only the guest's precision, loaded from bits another render target wrote, such as color, and convert the depth of draws testing only such ranges to float24 in the pixel shader, loading the guest's depth there instead of the host depth, so the same geometry compares equal. Draws overwriting the depth without testing it, draws testing ranges that still have the host precision, and depth clears go back to the host precision. Has no effect with `gpu.xenos.depth_float24_convert_in_pixel_shader` on. On Vulkan, only on devices with sample rate shading. |
| `gpu.xenos.window_offset_in_edram_base` | `bool` | `false` | requires restart | Move a whole tile negative window offset (`PA_SC_WINDOW_OFFSET`), which predicated tiling sets to move each tile to the EDRAM base, into the EDRAM bases of the render targets, and draw at window offset 0, so the viewport, scissor, extent estimate and rasterization of every tile match a pass over the whole surface, such as a depth prepass. The pixel shader position (`PsParamGen`) gets the offset back. With pixel shader interlock (`fsi`, `rov`) every such offset moves. On host render targets an x offset stays in the viewport, as do tiles whose rows would end more than one EDRAM addressing period (2048 tiles) past the moved base, and tiles with 64bpp color rows that cross into the next period. Rows of 64bpp color wholly in the next period use a separate render target. Once a draw keeps a tile's offset in the viewport, later draws of that tile (same offset, surface pitch and MSAA) do too until a frame passes without one. |
| `gpu.xenos.aliased_depth_read_only` | `bool` | `false` | requires restart | Keep the depth render target bound, read-only, for draws that test depth without writing it or testing stencil while color render targets at its EDRAM base write none of its depth bits (8 to 31), such as data written to the stencil byte through the red channel of an `8_8_8_8` target. Such draws otherwise drop the depth test, letting sprites show through geometry. With host render targets, the cache tracks which render target holds the latest depth bits of each EDRAM range, and drops the depth as before where another render target wrote them, where float24 depth has only the guest's precision under `gpu.xenos.depth_float24_guest_precision`, or when the color is 64bpp or writes any depth bit. With `rov` and `fsi`, the shaders keep the depth test of the same draws. |
| `gpu.xenos.depth_transfer_not_equal_test` | `bool` | `true` |  | Use the not equal test for depth transfer. |
| `gpu.xenos.gamma_render_target_as_unorm16` | `bool` | `true` |  | Use R16G16B16A16_UNORM for gamma render targets. |
| `gpu.xenos.resolve_pwl_gamma_decode` | `bool` | `false` |  | Full resolves of `8_8_8_8_GAMMA` render targets decode the samples from piecewise linear gamma to linear before MSAA averaging, exponent bias and format conversion, then encode back to gamma only for unsigned `8_8_8_8` destinations; other destinations get linear values. Off keeps averaging and copying the gamma bytes as they are. Single sample copies to unsigned `8_8_8_8` stay bitwise either way. |
| `gpu.xenos.snorm16_render_target_full_range` | `bool` | `true` |  | Use the full range for SNORM16 render targets. |
| `gpu.xenos.float16_render_target_bits` | `bool` | `false` | requires restart | Draws that write a 16-bit float (`k_16_16_FLOAT`, `k_16_16_16_16_FLOAT`) host render target without blending bind it through a 16-bit unorm view, and the pixel shader writes the float16 bits of its color divided by 65535, which the view stores exactly. The color is converted as on the interlock path: NaN becomes 0 and magnitudes above 65504 become 65504, or, with `gpu.xenos.float16_extended_range_render_targets`, exponent 31 holds the Xenos values up to 131008. Off, the host's float16 conversion turns values above 65504 into infinity, and its rounding differs between drivers. Blended draws keep the float16 view and the host conversion, and turning blending on or off for such a target starts a new render pass on Vulkan. Vulkan needs `R16G16_UNORM` and `R16G16B16A16_UNORM` color attachments. Does not change `fsi` and `rov`. |
| `gpu.xenos.fixed16_render_target_s5_10` | `bool` | `false` | requires restart | Store the components of 16-bit fixed (`k_16_16`, `k_16_16_16_16`) render targets in the EDRAM with 10 fraction bits: the value times 1024, rounded half up and saturated, so the range is -32 (`0x8000`) to 32767/1024 (`0x7FFF`). `fsi` and `rov` pack, unpack and clamp them so. Host render targets with `gpu.xenos.snorm16_render_target_full_range` store the value times 1024/32767 instead of divided by 32, so the SNORM bits are the EDRAM ones, apart from -32, which becomes -32767/1024; the dual-source blending settings and the MIN and MAX source alpha pre-multiply undo that scale. Resolves that convert the format read the components divided by 1024. Off, -32 to 32 is scaled to -32767 to 32767 and rounded half away from zero. |
| `gpu.xenos.fixed16_remap_per_channel` | `bool` | `false` | requires restart | With `gpu.xenos.snorm16_render_target_full_range`, remap the color and the alpha of 16-bit fixed (`k_16_16`, `k_16_16_16_16`) host render targets into -1 to 1 separately. An alpha that the target doesn't store (`k_16_16`) or the draw doesn't write is only a blend factor and keeps the guest scale, so `SRC_ALPHA` factors are no longer 32 times too small. A color or alpha whose source blend factor is `DST_COLOR` or `DST_ALPHA` also keeps the guest scale, as the destination it is multiplied by is stored remapped. Dual-source blending then takes the second output only where a source factor reads a remapped channel, and the MIN and MAX source alpha pre-multiply undoes the remap only of a remapped alpha. Off, the color and the alpha are remapped together. Does not change `fsi` and `rov`. |
| `gpu.xenos.direct_host_resolve` | `bool` | `false` |  | Resolve from host render targets to shared memory when possible. |
| `gpu.xenos.direct_host_resolve_scaled` | `bool` | `false` |  | With `gpu.xenos.direct_host_resolve` on and draw resolution scaling, also resolve from host render targets straight into the resolution-scaled resolve memory, in the layout the scaled resolve copies write, including the half pixel offset fill. Off keeps scaled resolves on the EDRAM round trip. |
| `gpu.xenos.draw_resolution_scale_threshold` | `u32` | `0` | requires restart | With draw resolution scaling, keep the host render targets of surfaces whose pitch, aligned to EDRAM tiles (80 pixels, 40 at 4x MSAA), is at most this many pixels at 1x, such as the small surfaces of bloom, blur and depth of field chains, which often break when upscaled. All render targets of a draw share the pitch, so they are all at 1x or all scaled, and a render target at 1x and a scaled one at the same EDRAM base are separate, with ownership transfers between them taking the center host pixel of each guest pixel or repeating each guest pixel. Draws into render targets at 1x use 1x viewports, scissors, point sizes, depth bias and pixel shader positions (`PsParamGen`, memory export and alpha to coverage), and are not snapped by `gpu.xenos.cover_whole_guest_pixels`. A resolve only from render targets at 1x copies at 1x into shared memory, where textures and readback take it without a downscale, and skips `gpu.xenos.direct_host_resolve`; a resolve also from scaled render targets repeats the guest pixels of those at 1x. A texture over both memory resolved at 1x and memory resolved scaled loads all of it as scaled. Render targets at 1x keep no separate host depth, and their float24 depth is not tracked for `gpu.xenos.depth_float24_guest_precision`. Occlusion query sample counts are still divided by the full scale. Prefer the lowest value that fixes the broken effects. 0 scales every render target. Host render targets only, ignored on the pixel shader interlock path. 0 to 8192. |
| `gpu.xenos.draw_resolution_scale_learn_volumes` | `bool` | `false` | requires restart | With draw resolution scaling, once a resolve from scaled render targets fills two or more slices of a 3D or stacked texture loaded from scaled resolve data, keep the host render targets of the pitch and sample count of its source at 1x from then on, as `gpu.xenos.draw_resolution_scale_threshold` does for narrow ones. A table built in slices, such as a color grading one, only has the console's values when the passes building it draw at 1x. A resolve fills two or more slices when it starts at the base of such a texture, is at most as wide as its largest slice and at least twice as tall; a resolve into one slice is a screen image and keeps scaling. The texture must have been fetched over scaled resolve data before, so the first frames building it still draw scaled. Each class learned is logged. Host render targets only, ignored on the pixel shader interlock path. |
| `gpu.xenos.draw_resolution_scale_learn_downsamples` | `bool` | `false` | requires restart | With draw resolution scaling, once a draw's pixel shader fetches a texture loaded scaled from color resolve data that is at least 1.5 times as wide and as tall as the draw's scissor, keep the host render targets of the draw's pitch and sample count at 1x from the next draw on, as `gpu.xenos.draw_resolution_scale_threshold` does for narrow ones. Such a draw downsamples an image, as in blur, bloom and luminance chains, with taps placed for guest texels, which alias into blocky or striped bands over scaled ones. Only surfaces narrower than half of the widest surface drawn with color writes so far, as wider ones also hold effects that gain from scaling, like ambient occlusion and shadows. Depth textures (`k_24_8`, `k_24_8_FLOAT`) do not count. The first downsampling draw still draws scaled. Each class learned is logged. Host render targets only, ignored on the pixel shader interlock path. |
| `gpu.xenos.texture_3d_to_2d` | `bool` | `true` |  | Sample 3D textures as 2D textures. |
| `gpu.xenos.draw_resolution_scaled_texture_offsets` | `bool` | `true` | requires restart | With draw resolution scaling, fetches of a texture loaded from resolution scaled resolves take their instruction offsets (`OffsetX`, `OffsetY`) in host texels, so a blur or shadow filter kernel samples neighboring host texels, and `getWeights` returns the weights between host texels, which matches those offsets in the manual bilinear filters of the XDK's shadow map samples. Off, both are in guest texels. Both drivers; formerly `gpu.d3d12.draw_resolution_scaled_texture_offsets`. |
| `gpu.xenos.texture_fetch_2d_as_3d` | `bool` | `false` | requires restart | Fetch a 3D texture, or a stacked texture of more than one slice, through a 2D texture fetch (`tfetch2D`, `getCompTexLOD2D`) as a 3D fetch, with Z from the third component of the source swizzle: the depth of a 3D texture, normalized, or the slice of a stacked texture. Shaders then bind 3D textures for their 2D fetches too, and draws whose 2D fetches read a 3D or stacked texture take a shader variant that fetches all of its 2D fetches as 3D. Those 3D textures then skip the slice 0 copy of `gpu.xenos.texture_3d_to_2d`, still made for 1D fetches and, on Vulkan, for pixel shaders on the fragment shader interlock path, which keep fetching slice 0 of a 3D texture and the first slice of a stacked texture. Off, 2D fetches read slice 0 of a 3D texture through the copy of `gpu.xenos.texture_3d_to_2d` and the first slice of a stacked texture. |
| `gpu.xenos.texture_fixed_guest_values` | `bool` | `false` | requires restart | Convert the results of fixed-point texture fetches to the values the console returns instead of the host's. Point sampled unsigned components of 4 to 6 bits, with a normalized `num_format`, expand by repeating their bits twice, n × (2^w + 1) / 2^2w for a stored n of w bits, rather than the host's n / (2^w − 1); virtual texture page tables read this way floor to the stored value. Unsigned normalized results round to 16 fractional bits. Unsigned-biased components decode as signed offset binary, (n − 2^(w−1)) / (2^(w−1) − 1), so the middle code is 0 rather than the 1 / 255 of 2u − 1 for 8 bits; normalized ones clamp to −1, and with an integer `num_format` they give n − 2^(w−1), where off they give twice that. Point sampled integer results round to integers. Point sampled means that the fetch constant has point mag, min and mip (or base map) filters and no anisotropy, and that the instruction overrides none of them to linear or anisotropic. The 4 bit expansion and the 16 fractional bit rounding are not confirmed on the console. |
| `gpu.xenos.texture_point_snap` | `bool` | `false` | requires restart | Fetch normalized 2D textures (`tfetch2D` without `UnnormalizedTextureCoords`) whose fetch constant and instruction both point sample at the center of the texel their coordinates fall in, a host texel for textures loaded from resolution scaled resolves, instead of adding 1.5/1024 of a texel so the host's rounding picks the texel the console's truncation does. Near a texel edge that offset can pick the next texel, which shows as seams where a title reads its own coordinates back from a texture, as virtual texture page tables do. Other titles are known to render worse with it. Other fetches keep the offset. |
| `gpu.xenos.texture_gamma_before_filter` | `bool` | `false` | requires restart | Convert gamma texture components to linear before filtering, as the console does, instead of after it. Textures whose fetch constant has a gamma component and any linear filter are loaded as linear values with 16 bits per component, for the 8, 8_8, 8_8_8_8, 5_6_5, 6_5_5, 1_5_5_5, 4_4_4_4, 2_10_10_10, DXT, DXN and CTX1 formats, which takes 2 times the memory of 8_8_8_8, 8 times that of DXT5 and 16 times that of DXT1. |
| `gpu.xenos.texture_tri_clamp` | `bool` | `false` | requires restart | Apply the trilinear threshold of the fetch constant, its `tri_clamp` field (`D3DSAMP_TRILINEARTHRESHOLD`), to texture fetches whose mip filter is linear: with a threshold t of 1/6, 1/4 or 3/8, an LOD within t of a level samples only that level, and between level + t and level + 1 − t the levels blend by the LOD fraction remapped linearly from [t, 1 − t] to [0, 1], as `GetTriClampLOD` in `gpu/xenos/texture_tri_clamp.h`. The XDK documents the ranges but not the weight inside them; the linear remap is continuous at both ends. Fetches with an explicit LOD (`UseComputedLOD` off, and vertex shaders without register gradients) take the remapped LOD, as do the anisotropic taps of `gpu.xenos.texture_register_gradient_aniso`. Fetches with a computed LOD keep the host's anisotropic filtering: their gradients are scaled by 2 to the change the threshold makes to the host's LOD of them, so the host lands on the remapped LOD. That LOD is the one the host reports for the implicit derivatives of the coordinates (`OpImageQueryLod`, `lod` on Direct3D 12), moved by what the LOD and gradient exponent biases change in the isotropic LOD, or for register gradients the isotropic LOD, log2 of the longer gradient in texels, which differs from the host's under anisotropic filtering, `gpu.anisotropic_override` included. The threshold of `normal` (0) keeps the LOD. An LOD the threshold takes from just above 0 to 0 selects the magnification filter on the host. |
| `gpu.xenos.resolution_scale_mips` | `bool` | `false` |  | With draw resolution scaling, generate the mips of a scaled texture from its base level where the title did not resolve into them, instead of loading memory no resolve wrote. Levels the title resolved still load, and each generated level is made from the one above it. A texture that is also fetched signed in a different host format loads its mips instead, as they are made in the unsigned format. Only on hosts whose format supports it (Vulkan blits, D3D12 typed unordered access stores). |
| `gpu.xenos.resolution_scale_unfit_textures_at_1x` | `bool` | `false` |  | With draw resolution scaling, load at 1x the textures over scaled resolve data that the scaled layout does not fit, from the center sample of each resolved pixel written over a copy of their memory, instead of loading them scaled or from memory the resolve did not write: textures of packed-block formats, whose blocks a guest encoder derives from pixel positions, linear textures, 3D textures, which hold data indexed by something else than screen position, like a color grading table, stacked textures whose first two slices one resolve wrote, a table built in slices, and textures whose element size differs from the pixels of the newest resolve under them, as the scaled layout groups the data by the resolved pixel size. Older resolves past the end of a narrower newer one do not count. |
| `gpu.xenos.cover_whole_guest_pixels` | `bool` | `false` |  | With draw resolution scaling, move the edges of screen-aligned rectangle lists and, where the device has geometry shaders, of draws of a single quad (4 vertices of a triangle strip, triangle fan or quad list, or 6 of a triangle list) to guest pixel boundaries, so they cover whole guest pixels. Full-screen passes drawn at whole pixel coordinates have their edges on guest pixel centers with the half pixel offset; scaled, they leave the first host row and column of the first guest pixel unwritten and draw the first ones past the end. The vertices of a rectangle or triangle with a horizontal and a vertical edge, equal and positive W and, for a rectangle, a fourth vertex completing it are moved to the first guest pixel boundary at or past each edge, and their interpolators, depth and clip distances are extrapolated so they stay the same at every point. Rectangle lists are covered with geometry shaders and when expanded in the vertex shader (MoltenVK); single quads need geometry shaders. Resolves then skip the fill of `gpu.xenos.resolve_resolution_scale_fill_half_pixel_offset`, which copies the second host row and column over the first and overwrites what is drawn there, such as saved depth. Off, or without resolution scaling, they are drawn and resolved as before. |
| `gpu.xenos.resolution_scale_wide_lines` | `bool` | `false` | requires restart | With draw resolution scaling, draw lines (line lists, strips and loops) one guest pixel wide, as quads from a geometry shader centered on each line, instead of the one host pixel that host lines are. Only for draws at the draw resolution scale, not those kept at 1x by `gpu.xenos.draw_resolution_scale_threshold`. The guest line width (`PA_SU_LINE_CNTL`) is not applied, and the quads, as triangles, take the polygon offset that host lines skip. Needs geometry shaders, which MoltenVK lacks; there lines stay one host pixel wide. |
| `gpu.xenos.resolution_scale_param_gen_guest_pixel` | `bool` | `false` | requires restart | With draw resolution scaling, give pixel shaders whose PsParamGen position X or Y may reach a `floor`, `frc` or `trunc`, an address register load, a vertex fetch index or memory export data the guest pixel's whole position, so rounding it gives the same result in every host pixel of the guest pixel, as when taking its parity to rearrange multisampled data. Off, those shaders get the host pixel's place within the guest pixel, and only memory exporting shaders get the guest pixel's position. 2D fetches at coordinates calculated only from that position, from a scaled resolve texture the guest size of the scissor, add back the host pixel's place within the guest texel, keeping the scaled detail: point sampled ones take the host texel at that place within the guest texel the console picks, filtered ones move by the host pixel's offset from the guest pixel center. |
| `gpu.xenos.resolution_scale_param_gen_texel_fraction` | `bool` | `false` | requires restart | With draw resolution scaling, in pixel shaders that keep the host pixel's place within the guest pixel in the PsParamGen position, keep a fraction of a guest texel added to the position, such as half a texel for the texel center, within the host texel in 2D fetches at coordinates calculated only from that position that step by one host texel per host pixel, as their texture offsets are. Off, the fraction is scaled to host texels with the rest of the coordinate, and in a one to one mapping the last host pixels of a guest pixel sample the next guest texel. |
| `gpu.xenos.resolution_scale_vertex_fetch_guest_center` | `bool` | `false` | requires restart | With draw resolution scaling, take the pixel shader interpolant components that may reach the address of a vertex fetch, such as a vertex index stepping by more than one per pixel, at the guest pixel center, moved there along their screen space derivatives, so every host pixel of a guest pixel fetches the vertex the console's single sample at the center does. Off, they are taken at the host pixel and the index may land on another vertex. |
| `gpu.xenos.texture_packed_mip_2x1_along_x` | `bool` | `false` | requires restart | Place the packed mip tail levels of 2x1 textures along X like square textures, instead of along Y where the XDK's XGraphics library puts them. Off matches XGraphics. |
| `gpu.xenos.texture_register_gradient_aniso` | `bool` | `false` | requires restart | Filter 2D texture fetches with register gradients (`setGradientH` and `setGradientV`, `UseRegisterGradients` with a computed LOD) as the console does, in the shader. The LOD is log2 of the major axis minus log2 of the anisotropy, at least log2 of the minor axis (the height of the gradients' parallelogram over the major axis) plus the fetch constant's `aniso_bias` unless that is above log2 of the major axis, in 1/64 steps, plus the LOD biases; the gradient exponent biases are not applied. When the fetch constant's aniso walk bit for that LOD is set (`mag_aniso_walk` at an LOD of at most 0, `min_aniso_walk` above), the fetch averages taps with that explicit LOD along the major axis: the axis ratio rounded up to a power of two of them, at most the anisotropy and the major axis in texels rounded up to a power of two, spread over the major axis or twice the axis difference rounded up to a power of two, whichever is shorter. Otherwise it takes one tap. Off, the host filters these fetches with the gradients and its own anisotropic filtering. The model follows console measurements that are not in this repository; `aniso_bias` is read as unsigned. |
| `gpu.xenos.host_render_target_exact_unorm` | `bool` | `false` | requires restart | On the host render target path, convert the colors written to `8_8_8_8`, `2_10_10_10` and `2_10_10_10_AS_10_10_10_10` render targets to their unorm value in the pixel shader: clamped, NaN by its sign, truncated to 23 fraction bits and rounded half up, then written as that value over the format's maximum, which the host converts back exactly. Host conversions round some values just below a half up. `2_10_10_10_AS_10_10_10_10` converts its alpha to 10 bits, which the 2-bit host alpha then rounds. The source then blends quantized, as on the console. `8_8_8_8_GAMMA` and the other formats are left to the host. |
| `gpu.xenos.interlock_fixed_point_blend` | `bool` | `false` | requires restart | On the interlock render target path (`gpu.vulkan.render_target_path=fsi` or `gpu.d3d12.render_target_path=rov`), blend `8_8_8_8`, `8_8_8_8_GAMMA`, `2_10_10_10` and `2_10_10_10_AS_10_10_10_10` render targets in 10-bit integers, as the console's render backend does, instead of in floats. The source is converted to what the format stores (clamped, truncated to 23 fraction bits, rounded half up, NaN by its sign), and every operand is widened to 10 bits: 8-bit fields by bit replication, gamma through the piecewise linear curve to linear, the 2-bit alpha times 341. `2_10_10_10_AS_10_10_10_10` keeps a 10-bit source alpha, as the XDK's `D3DRS_HIGHPRECISIONBLENDENABLE` describes. Each factor x applies as x + (x >> 9), so 1023 is 1.0, factors apply before `MIN` and `MAX`, `SRC_ALPHA_SATURATE` is min(source alpha, 1 - destination alpha) for the alpha too, and the sum is shifted right by 10 once, which truncates. Unblended writes to these formats use the same conversion. Off, these formats blend in floats and round to nearest, which differs by one in many products. |
| `gpu.xenos.scalar_b_from_z_with_3src_vector` | `bool` | `false` | requires restart | In an ALU instruction whose vector operation reads three sources (`mad`, `cndeq`, `cndge`, `cndgt`, `dp2add`), read the second component of a two component scalar operation (such as `adds`, `muls`, `maxs`) from the Z swizzle of the shared third source instead of X. Not confirmed on the console, and the XDK compiler does not emit this pairing. |
| `gpu.xenos.alu_exact_scalar_estimates` | `bool` | `false` | requires restart | Compute `rcp`, `rsq`, `sqrt`, `exp` and `log` (and their `c`/`f` forms) in vertex shaders as the console's per-segment cubic estimate, with its own results for zeros, denormals, infinities and out of range inputs, instead of the host result rounded to 21 mantissa bits. Pixel shaders keep the host result. The estimate tables are fitted to console captures that are not in this repository. |
| `gpu.xenos.alu_round_toward_zero` | `bool` | `false` | requires restart | Round vertex shader sums and products (`add`, `mul`, `mad`, `dp4`, `dp3`, `dp2add`, `dst`, the scalar adds, subs and muls, `frc`) toward zero, with no fused multiply-add and with overflow from finite operands saturating to the largest float, instead of to nearest even. Each result is stepped in the shader, on Vulkan and Direct3D 12 alike, so fetch normalization and the viewport transform keep rounding to nearest. Pixel shaders keep rounding to nearest. Not confirmed on the console. |
| `gpu.xenos.alu_precision_all_vertex_results` | `bool` | `false` | requires restart | By default the two settings above change only vertex shader results that may reach a vertex fetch index, the address register, a memory export, a `floor`, `trunc` or `frc` operand, or the position's Z or W. This applies them to every vertex shader result, at a higher shader cost. The CPU draw extent estimate applies them to every result either way. |
| `gpu.xenos.float16_extended_range` | `bool` | `false` | requires restart | Convert 16 bit floats with the Xenos extended range, where exponent 31 holds finite values up to 131008 instead of infinity and NaN, in memory exports (`k_16_FLOAT`, `k_16_16_FLOAT`, `k_16_16_16_16_FLOAT`) and vertex fetches (`k_16_16_FLOAT`, `k_16_16_16_16_FLOAT`). NaN becomes 0 and larger magnitudes saturate to 131008. Render targets keep the IEEE float16 range unless `gpu.xenos.float16_extended_range_render_targets` is also on; resolves and textures always do. The XDK's own float16 conversions use this encoding; the GPU behavior is not confirmed on the console. |
| `gpu.xenos.float16_extended_range_render_targets` | `bool` | `false` | requires restart | With `gpu.xenos.float16_extended_range` on, also use the extended range in the pack, unpack and blending clamp of float16 render targets on the pixel shader interlock path. Known gap: resolves that average MSAA samples, apply an exponent bias or convert the format still read exponent 31 as infinity or NaN, so values above 65504 can resolve to infinity or NaN. Host render targets are not affected, apart from the draws that `gpu.xenos.float16_render_target_bits` writes as float16 bits. For testing only. |
| `gpu.xenos.guard_band` | `bool` | `false` |  | Clip X and Y at the guest guard band (`PA_CL_GB_HORZ_CLIP_ADJ`, `PA_CL_GB_VERT_CLIP_ADJ` times W) rather than at the viewport, cull primitives wholly past the discard band (`PA_CL_GB_*_DISC_ADJ`), clip Z before `PA_CL_VTE_CNTL` converts the position, and draw rectangle lists unclipped with their depth clamped to 0...1. The raw position is clipped and culled with host clip and cull distances where they fit next to the user clip planes. When a title starts with the setting on, the `PA_CL_GB_*` registers start at 2.0 (clip) and 1.0 (discard) instead of 0. |
| `gpu.xenos.point_size_by_export_mode` | `bool` | `false` |  | Size point sprites from the vertex shader (`oPts.x`, clamped to `PA_SU_POINT_MINMAX`) only when `SQ_PROGRAM_CNTL` selects the sprite or sprite-kill export mode, as the XDK documents, and from `PA_SU_POINT_SIZE` in the other modes. When off, a vertex shader that writes `oPts.x` sizes the points in any mode. |
| `gpu.xenos.tessellate_lines` | `bool` | `false` | init only | Draw tessellated line lists, line strips and line patches as isolines, in discrete or continuous mode, and line patches also with per-edge factors: each line is split into the segments of its tessellation factor. The vertex shader gets `u` in `r0.x` and the line's two vertex indices in `r0.yz`, or for a line patch 0 in `r0.y` and the patch index in `r0.z`, as the XDK documents. A line strip is drawn as the line list of its lines. Needs a device that tessellates isolines: every Direct3D 12 device does, MoltenVK does not (its `tessellationIsolines` is false). Off, or without isolines, such draws are dropped with an error as before. |
| `gpu.xenos.vertex_gen_index` | `bool` | `false` |  | For draws that set `gen_index_vtx` in `SQ_PROGRAM_CNTL` (VsGenIndex), write a vertex serial number to `r2.x` of the vertex shader, which games use to read and write data of each vertex shader instance in memory. The console writes a 24-bit number that starts at an undefined value and grows as vertices are shaded, different for each vertex shader run even where the index repeats. The host writes the vertex index before `VGT_INDX_OFFSET` is added, masked to 24 bits: the position in the draw for auto-indexed draws, and the index for indexed draws, so host runs share a number only where they share their index, as when the console reuses a shaded vertex. Expanded points and rectangles take the number of their guest vertex. Tessellation domain shaders keep `r2.x` at 0. Off, `r2.x` starts at 0, as before.
| `gpu.xenos.flat_interpolation` | `bool` | `false` |  | Flat shade the pixel shader inputs that the game marks with a clear `param_shade` bit in `SQ_INTERPOLATOR_CNTL` (HLSL `nointerpolation`), so every pixel of a primitive gets the value of its first vertex. Rectangles, quads and wide lines take their first vertex for all corners. Points, whose corners share their values, keep interpolation. Off, flat inputs are interpolated as before. On Direct3D 12, the pixel shader declares the inputs constant; if only a part of the other inputs of a draw with flat ones is sampled at the centroid, they are all sampled at the pixel center. On Vulkan, the vertex shader writes a copy of every interpolator, which the pixel shader reads with the Flat decoration, so a draw with flat inputs uses twice the interpolator locations, and keeps interpolating where they would not fit, as do rectangle and quad lists that geometry shaders expand and draws on the fragment shader interlock path. Where the Vulkan device supports VK_EXT_provoking_vertex with a mode per pipeline (not MoltenVK), `provoking_vtx_last` in `PA_SU_SC_MODE_CNTL` takes the last vertex, but for triangle fans, quads and rectangles. |
| `gpu.xenos.screen_space_interpolation` | `bool` | `false` |  | For draws that set `persp_corr_dis` in `PA_SU_SC_MODE_CNTL`, which turns off perspective correction for all attributes, interpolate the pixel shader inputs linearly in screen space. The vertex shader divides the position and the clip distances of each vertex by the absolute value of its W, so every W becomes 1 or -1 and the host has nothing to correct for, while the positive scale keeps the primitive, its clipping and its depth where they were, also for primitives crossing W = 0. Inputs of a primitive with a vertex behind the eye, whose screen space plane is undefined, keep some correction near the clipped edge. A vertex with a W of 0, a denormal, infinite or NaN W keeps its position. Depth and positions come from a division in the shader, which can round differently from the host's by a unit in the last place. Draws without interpolators are not changed. Off, the inputs are interpolated with perspective correction as before.

### gpu.vulkan

These settings exist while the Vulkan driver is initialized. Declared by `VulkanSettings`, a member of `VulkanXenosGraphicsDriver`. The two `require_` settings default to `false` on macOS and `true` elsewhere.

#### Vulkan Device and Presentation

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.device` | `i32` | `-1` | init only | Physical device index. When -1, the driver chooses the device. -1 to 15. |
| `gpu.vulkan.prefer_geometry_shader` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support geometryShader. |
| `gpu.vulkan.prefer_fragment_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support fragmentStoresAndAtomics. |
| `gpu.vulkan.prefer_vertex_pipeline_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support vertexPipelineStoresAndAtomics. |
| `gpu.vulkan.prefer_fill_mode_non_solid` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support fillModeNonSolid. |
| `gpu.vulkan.require_geometry_shader` | `bool` | `true` | init only | Require geometryShader support. Turn it off to allow the fallback primitive emulation paths. |
| `gpu.vulkan.require_fill_mode_non_solid` | `bool` | `true` | init only | Require fillModeNonSolid support. Turn it off to fall back to solid fill for line and point polygon modes. |
| `gpu.vulkan.allow_present_mode_immediate` | `bool` | `true` |  | Allow the immediate present mode, which does not wait for vsync and can tear. With `gpu.vsync` on, it is used when mailbox is unavailable. Turn off this setting and `gpu.vulkan.allow_present_mode_mailbox` to present with FIFO. |
| `gpu.vulkan.allow_present_mode_mailbox` | `bool` | `true` |  | Allow the mailbox present mode, which gives triple buffering. |
| `gpu.vulkan.allow_present_mode_fifo_relaxed` | `bool` | `true` |  | Allow the FIFO relaxed present mode. |
| `gpu.vulkan.pipeline_creation_threads` | `i32` | `-1` | requires restart | Pipeline creation threads. When -1, the driver chooses the count. -1 to 32. |
| `gpu.vulkan.early_submission_draws` | `i32` | `0` |  | End the submission being recorded once it holds this many draws (checked every 16 draws) and at most one earlier submission is still queued on the GPU, so the GPU executes those draws while the rest of a long ring buffer burst is recorded. A guest waiting for memory export output or a query result then waits for less GPU work. Each early end costs a submission. 0 turns it off; 128 is a starting point. 0 to 4096. |
| `gpu.vulkan.pipeline_cache_storage` | `bool` | `false` | requires restart | Keep the driver's Vulkan pipeline cache (`VkPipelineCache` data) next to the shader storage, as `<title>.<fbo or fsi>.vk.pcache`, loaded when the storage opens and written when it closes. Pipelines an earlier run created, such as those of the storage warm-up, are then created faster. The driver ignores data from another driver or device. |
| `gpu.vulkan.late_bind_awaited_pipelines` | `bool` | `false` |  | A draw that cannot be skipped (inside a measured occlusion query, a memory export draw, without `gpu.xenos.async_shader_compilation`, or during the storage warm-up) and whose pipeline doesn't exist yet queues it first for the pipeline creation threads and binds it when the submission is executed, instead of creating it on the draw thread. The submission waits for all of them before it is executed, so a burst of new pipelines is created in parallel and no draw is skipped. A draw of a pipeline already bound late in the submission binds it late too. Needs `gpu.vulkan.pipeline_creation_threads` other than 0. |
| `gpu.vulkan.async_shader_translation` | `bool` | `false` |  | Translate the shaders of a new pipeline on the pipeline creation threads instead of the draw thread. Its draws are skipped until the pipeline exists. Needs `gpu.xenos.async_shader_compilation`; draws without a pixel shader still translate on the draw thread unless `gpu.vulkan.async_vertex_only_pipelines` is on. |
| `gpu.vulkan.async_vertex_only_pipelines` | `bool` | `false` |  | With `gpu.xenos.async_shader_compilation`, create the pipeline of a draw without a pixel shader (depth-only draws, and draws whose pixel shader the render state leaves unused) on the pipeline creation threads, as for draws with a pixel shader, and skip its draws until the pipeline exists, so what they draw appears a few frames late. With `gpu.vulkan.async_shader_translation`, its vertex shader is translated there too. A draw whose vertex shader exports to memory still creates its pipeline at the draw, whatever `gpu.xenos.async_memexport_sync` says, as a skipped draw would lose its writes to guest memory. When off, the pipelines of draws without a pixel shader are always created at the draw. |

#### Vulkan Readback

See [Readback Settings](#readback-settings).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.readback_resolve` | `bool` | `false` |  | When true, the driver copies render to texture results back to guest memory as `fast` does for `gpu.xenos.readback_resolve`. See [Readback Settings](#readback-settings). |
| `gpu.vulkan.readback_memexport` | `bool` | `false` |  | Copies data that shaders write with memory export back to guest memory. See [Readback Settings](#readback-settings). |
| `gpu.vulkan.readback_transfer_queue` | `bool` | `false` | init only | With `gpu.xenos.readback_resolve` `fast` or `some`, or `on_access` read back like `fast`, copy each result into host memory on a queue apart from the graphics queue: the first transfer only queue family of the device, otherwise a compute family, otherwise another graphics family. The graphics queue copies the result into a device local buffer, and once its submission is submitted the other queue copies that into host memory while rendering goes on. A read of a result whose copy has not finished waits for that copy only. `some` copies nothing after the first result of each resolve, where the graphics queue would still copy every result. A result read at once (`full`, the first result of a resolve, or a result whose copy was not submitted yet) is still copied on the graphics queue. Off, or on a device with a single queue family, every copy is made on the graphics queue as before. Does not apply to `gpu.xenos.zero_copy_shared_memory`. |

#### Vulkan Switches

Compatibility and debugging switches. Leave these at the default. Change one only to test whether it removes a rendering fault in one game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.async_skip_incomplete_frames` | `bool` | `true` |  | Skip presenting frames that skipped draws whose pipelines were still being created. |
| `gpu.vulkan.submit_on_primary_buffer_end` | `bool` | `true` |  | Submit the command buffer when a PM4 primary buffer ends. |
| `gpu.vulkan.dynamic_rendering` | `bool` | `true` |  | Use VK_KHR_dynamic_rendering when supported. |
| `gpu.vulkan.zpd_in_pass_segments` | `bool` | `false` |  | With `gpu.xenos.zpd_query_lifecycle`, an occlusion query no longer ends the render pass at its begin and end reports. Its host queries begin and end inside each render pass of guest draws, using query slots reset before the render pass began, and their results are copied when the submission ends. EDRAM transfer draws between render passes are not counted. A query that sees no guest render pass reports 0 samples. When a render pass runs out of reset slots it ends once and the next render pass resets more. Every render pass end inside a query, including ends for barriers and EDRAM transfers, closes one host query; after 192 of them the rest of the query begins outside render passes and spans them, as when off, and also counts EDRAM transfer draws. When off, each lifecycle query ends the render pass at its begin and end reports and its host query spans render passes. |
| `gpu.vulkan.tessellation_wireframe` | `bool` | `false` |  | Render tessellation as wireframe. |
| `gpu.vulkan.force_expand_point_sprites_in_vs` | `bool` | `false` | init only | Expand point sprites in the vertex shader even when geometry shaders are available. |
| `gpu.vulkan.force_expand_rectangle_lists_in_vs` | `bool` | `false` | init only | Expand rectangle lists in the vertex shader even when geometry shaders are available. |
| `gpu.vulkan.force_convert_quad_lists_to_triangle_lists` | `bool` | `false` | init only | Convert quad lists to triangle lists in primitive processing even when geometry shaders are available. |
| `gpu.vulkan.render_target_path` | `string` | `""` | init only | How render targets are emulated, not a folder. `fsi` uses fragment shader interlock, and `fbo` uses framebuffer objects. When empty, the driver uses framebuffer objects. Any other value is refused. |
| `gpu.vulkan.moltenvk_interlock_workarounds` | `bool` | `false` | init only | On MoltenVK, draw the `fsi` render target path with render passes rather than dynamic rendering, with one render pass for 1x draws and one for 2x and 4x. MoltenVK rasterizes dynamic rendering without attachments at 1 sample, so `fsi` draws with MSAA lose samples, and show stripes or darkened colors. Also keeps all four pixels of a 2x2 quad running after the early depth test with subgroup quad swaps rather than fine derivatives, which on MoltenVK let pixels of a quad stop, so textures at triangle edges are sampled at their smallest mip. Without quad swaps in fragment shaders, a warning says so and quads stay as before. Off, `fsi` on MoltenVK draws as before and logs a warning. Other drivers and `fbo` are not affected. |
| `gpu.vulkan.sparse_shared_memory` | `bool` | `true` | requires restart | Use sparse shared memory. |
| `gpu.vulkan.depth_bias_control` | `bool` | `false` |  | Apply the polygon offset of the game in constant depth units with VK_EXT_depth_bias_control, where the device supports its force UNORM and exact depth bias features. With float depth, the usual bias unit shrinks at lower depths, so decals can Z-fight far from the near plane, mostly with reversed depth. Off, or without the features, the bias is applied as before. |
| `gpu.vulkan.sample_locations` | `bool` | `false` | init only | Rasterize 2x and 4x MSAA framebuffer objects at the sample positions of the console with VK_EXT_sample_locations, where the device supports them for the sample count. The host positions differ from the console ones, so depth that a game resolves from one sample and tests again can miss. With dynamic rendering, the device must also support variable sample locations, or render passes are used. Off, or without support, the host's standard positions are used as before. Does not change `fsi`. |
| `gpu.vulkan.center_sample_locations` | `bool` | `false` | init only | Draws that clear `msaa_enable` in `PA_SU_SC_MODE_CNTL` (Direct3D's `D3DRS_MULTISAMPLEANTIALIAS` off) into 2x and 4x MSAA framebuffer objects rasterize with every sample at the pixel center, with VK_EXT_sample_locations, where the device supports it with variable sample locations (MoltenVK does). Coverage, depth and centroid inputs are then taken at the center and every covered pixel writes the same value to all its samples, as the console's non-antialiased rendering to a multisampled target does. MSAA depth buffers are created compatible with the custom locations, and their layout transitions keep the locations of `gpu.vulkan.sample_locations` or the standard ones, so on drivers that compress depth by sample position the depth such draws wrote may move slightly at a transition. A draw switching between the two kinds of locations uses another pipeline, and on MoltenVK restarts the Metal render pass, which stores and loads the attachments. Off, or without support, such draws rasterize at the MSAA sample locations as before. Does not change `fsi`. The Direct3D 12 counterpart is `gpu.d3d12.center_sample_positions`.
| `gpu.vulkan.dual_source_blend` | `bool` | `false` |  | Blend a 16-bit fixed (`k_16_16`, `k_16_16_16_16`) RT0 with the source color and alpha factors taken from a second pixel shader output (dual-source blending), where the device supports it. Framebuffer objects store these formats divided by 32 to fit the -32 to 32 range into -1 to 1, which also divides the source the blend factors read, so for example an alpha blend with a source alpha of 1 lets through 1/32 of the color. Only draws that write RT0 alone and blend with a source color or alpha factor change, and only while `gpu.xenos.snorm16_render_target_full_range` is on. Off, or without support, the factors read the divided source as before. Does not change `fsi`. |
| `gpu.vulkan.fragment_barycentric` | `bool` | `false` |  | Interpolate the pixel shader inputs of filled triangles from their three vertex values and the barycentric coordinates (VK_KHR_fragment_shader_barycentric), where the device supports it, as `v0 + (v1 - v0) * b1 + (v2 - v0) * b2`. An input that is equal at all three vertices then reaches the shader exactly, which games comparing interpolated values for equality rely on; fixed-function interpolation on some GPUs returns slightly different values. Centroid-sampled inputs, lines, points and line or point polygon modes keep fixed-function interpolation. Not used on MoltenVK. Off, or without support, inputs are interpolated as before. Also applies to `fsi`. |
| `gpu.vulkan.subgroup_vote_control_flow` | `bool` | `false` | requires restart | Decide predicated control flow in translated shaders once for the whole subgroup with subgroup votes (Vulkan 1.1 `GroupNonUniformVote`), as the console's sequencer decides it once for each vector of 64 pixels or vertices: a predicated exec or call runs if the predicate passes in any lane, and a predicated jump or loop break is taken only if it passes in all lanes. A predicated pixel shader texture fetch that takes gradients (a computed LOD, or `getGradients`) then runs for the whole subgroup if any lane passes, so its gradients come from whole quads, and stores its result only where the predicate passes. Used in the shader stages where the device supports subgroup vote operations, with SPIR-V 1.3 or newer (Vulkan 1.1). Instructions inside a predicated exec that are not predicated themselves then run in every lane, as on the console. Host subgroups are often 32 wide rather than 64, so they approximate the console's vectors. When off, each pixel or vertex decides the predicated control flow alone. |
| `gpu.vulkan.early_shared_memory_uploads` | `bool` | `false` | requires restart | Copy changed guest memory to the GPU ahead of the submission being recorded when nothing recorded in it has read or written the pages yet. Without it every such copy ends the render pass, and the next draw starts it again, which costs the most on tile based GPUs. Copies of pages the submission already used stay in order. The `shared_memory_early_uploads` counter counts the requests copied early. Does not apply to `gpu.xenos.zero_copy_shared_memory`. |
| `gpu.vulkan.compute_subgroup_size_64` | `bool` | `false` | init only | Run the compute shaders with workgroups of 64 invocations (resolve copies and clears on `fsi`, host depth stores, texture uploads with `gpu.vulkan.compute_blit_upload`) in one subgroup of 64 instead of two of 32, with `VK_EXT_subgroup_size_control` or Vulkan 1.3. Only for devices that choose between 64 and other sizes, which is AMD RDNA; others are not affected. The output is the same; the gain was not measured. |
| `gpu.vulkan.cull_distance_emulation` | `string` | `off` |  | Allowed: `off`, `auto`, `always`. Write the cull distances that vertex kill (when the game kills a primitive only if all its vertices are killed) and cull-only user clip planes need as clip distances, `auto` on devices without cull distances (`shaderCullDistance`, for example MoltenVK) and `always` on every device with clip distances, for testing. A distance is -1 at a vertex that is outside and 2^24 at one that is inside, so a primitive outside at every vertex is clipped whole and any other is drawn, apart from a sliver at the outside vertices and the pixels exactly on an edge between two outside vertices. Geometry shaders for points, rectangles and quads still cull exactly. Off, or on a device with cull distances under `auto`, vertex kill on a device without cull distances kills a primitive if any vertex is killed and cull-only user clip planes clip, as before. |
| `gpu.vulkan.debug_markers` | `bool` | `false` | init only | Label the Vulkan command buffers with `VK_EXT_debug_utils` for RenderDoc and other frame capture tools: one label per draw with its primitive type, vertex count, index source and shader hashes, and one around each resolve. Turns on when RenderDoc is detected. Needs an instance with `VK_EXT_debug_utils`. |
| `gpu.vulkan.device_fault` | `bool` | `false` | init only | Enable VK_EXT_device_fault where the device supports its deviceFault feature, and when the device is lost (`VK_ERROR_DEVICE_LOST`) log the description of the fault from the driver, the faulting GPU addresses and the vendor fault codes, once, followed by the last 16 submissions with their draw and resolve counts, the last draw's shader hashes and its render pass key. Off, or without support, a lost device is reported as before. The Direct3D 12 counterpart is the DRED output enabled by `gpu.d3d12.debug`. |
| `gpu.vulkan.cube_map_edge_filtering_off` | `bool` | `false` |  | Sample cube maps without filtering across the edges of faces. |
| `gpu.vulkan.compute_blit_upload` | `bool` | `false` |  | Move loaded texture data into 2D, array and cube textures with a compute shader that writes a staging image, then an image copy, instead of a buffer to image copy. Faster on some drivers (NVIDIA) for large uploads, such as with draw resolution scaling. 3D and depth textures, and mips that are not whole blocks of a compressed format, keep the buffer copy. The texture contents are the same either way. |
| `gpu.vulkan.log_debug_messages` | `bool` | `true` |  | Log Vulkan debug messages. |
| `gpu.vulkan.render_pass_clear` | `bool` | `true` |  | Clear the render pass during presentation. |
| `gpu.vulkan.validation` | `bool` | `false` | init only | Enable the Vulkan validation layers. |

### gpu.d3d12

These settings exist while the Direct3D 12 driver is initialized, on Windows only. Declared by `D3D12Settings`, a member of `D3D12XenosGraphicsDriver`.

#### Direct3D 12 Adapter and Presentation

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.adapter` | `i32` | `-1` | init only | Adapter index. When -1, the driver uses the first hardware adapter. When -2, it uses WARP. -2 to 15. |
| `gpu.d3d12.allow_tearing` | `bool` | `true` |  | Allow variable refresh rate and tearing. |
| `gpu.d3d12.queue_priority` | `i32` | `1` |  | Graphics queue priority. 0 is normal, 1 is high and 2 is realtime. |
| `gpu.d3d12.pipeline_creation_threads` | `i32` | `-1` | requires restart | Pipeline creation threads. When -1, the driver chooses the count. -1 to 32. |

#### Direct3D 12 Readback

See [Readback Settings](#readback-settings).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.readback_resolve` | `bool` | `false` |  | When true, the driver copies render to texture results back to guest memory as `fast` does for `gpu.xenos.readback_resolve`. See [Readback Settings](#readback-settings). |
| `gpu.d3d12.readback_memexport` | `bool` | `false` |  | Copies data that shaders write with memory export back to guest memory. See [Readback Settings](#readback-settings). |

#### Direct3D 12 Switches

Compatibility and debugging switches. Leave these at the default. Change one only to test whether it removes a rendering fault in one game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.debug_markers` | `bool` | `false` |  | Debug markers for PIX and RenderDoc: one per draw with its primitive type, vertex count, index source and shader hashes, and one around each resolve. Turns on when RenderDoc is detected. |
| `gpu.d3d12.bindless` | `bool` | `true` | requires restart | Use bindless resources where available. |
| `gpu.d3d12.submit_on_primary_buffer_end` | `bool` | `true` |  | Submit the command list when a PM4 primary buffer ends. |
| `gpu.d3d12.dxbc_disasm` | `bool` | `false` |  | Dump the DXBC disassembly of shaders. |
| `gpu.d3d12.dxbc_disasm_dxilconv` | `bool` | `false` |  | Dump the disassembly of the DXIL conversion. |
| `gpu.d3d12.tessellation_wireframe` | `bool` | `false` |  | Render tessellation as wireframe. |
| `gpu.d3d12.native_stencil_value_output` | `bool` | `true` |  | Use native stencil value output. |
| `gpu.d3d12.use_fuzzy_alpha_epsilon` | `bool` | `false` |  | Compare alpha test values approximately, which prevents flickering on NVIDIA graphics cards. |
| `gpu.d3d12.dxbc_switch` | `bool` | `true` |  | Use switch statements in DXBC. |
| `gpu.d3d12.dxbc_source_map` | `bool` | `false` |  | Generate source maps for DXBC. |
| `gpu.d3d12.native_stencil_value_output_intel` | `bool` | `false` |  | Use native stencil value output on Intel graphics older than Arc too. |
| `gpu.d3d12.render_target_path` | `string` | `""` | init only | How render targets are emulated, not a folder. `rtv` uses render target views and `rov` uses rasterizer ordered views. When empty, the driver uses rasterizer ordered views on an Intel adapter older than Arc that supports them, and render target views on any other adapter. Any other value is refused. |
| `gpu.d3d12.tiled_shared_memory` | `bool` | `true` | requires restart | Use tiled shared memory. |
| `gpu.d3d12.center_sample_positions` | `bool` | `false` | init only | Draws that clear `msaa_enable` in `PA_SU_SC_MODE_CNTL` (Direct3D's `D3DRS_MULTISAMPLEANTIALIAS` off) into 2x and 4x MSAA render target views rasterize with every sample at the pixel center, with programmable sample positions (tier 1 or higher), so every covered pixel writes the same value to all its samples, as the console's non-antialiased rendering to a multisampled target does. Draws that use depth or stencil keep the other positions, as Direct3D 12 requires depth to be drawn at the positions it was cleared with. Off, or without support, all draws rasterize at the MSAA sample positions as before. Does not change `rov`. The Vulkan counterpart is `gpu.vulkan.center_sample_locations`. |
| `gpu.d3d12.sample_positions` | `bool` | `false` | init only | Rasterize 2x and 4x MSAA render target views at the sample positions of the console with programmable sample positions (tier 1 or higher). The host positions differ from the console ones, so depth that a game resolves from one sample and tests again can miss. Multisampled depth is decompressed in place before it is read. Off, or without support, the standard positions are used as before. Does not change `rov`. |
| `gpu.d3d12.dual_source_blend` | `bool` | `false` |  | Blend a 16-bit fixed (`k_16_16`, `k_16_16_16_16`) RT0 with the source color and alpha factors taken from a second pixel shader output (dual-source blending). Render target views store these formats divided by 32 to fit the -32 to 32 range into -1 to 1, which also divides the source the blend factors read. Only draws that write RT0 alone and blend with a source color or alpha factor change, and only while `gpu.xenos.snorm16_render_target_full_range` is on. Off, the factors read the divided source as before. Does not change `rov`. |
| `gpu.d3d12.debug` | `bool` | `false` | init only | Enable the Direct3D 12 and DXGI debug layer. |
| `gpu.d3d12.break_on_error` | `bool` | `false` |  | Break into the debugger on a Direct3D 12 validation error. |
| `gpu.d3d12.break_on_warning` | `bool` | `false` |  | Break into the debugger on a Direct3D 12 validation warning. |

### Readback Settings

Two features copy GPU results back to guest memory. Each has one setting for all drivers and one setting per driver.

| Feature | Setting for all drivers | Setting per driver | Which one applies |
|---|---|---|---|
| Render to texture results | `gpu.xenos.readback_resolve` (`none`, `fast`, `some`, `full` or `on_access`) | `gpu.d3d12.readback_resolve` and `gpu.vulkan.readback_resolve`, where true means `fast` | `gpu.xenos.readback_resolve`, when it is not `none` or any source has set it, even to `none`. Otherwise the setting of the driver. |
| Memory export data | `gpu.xenos.readback_memexport` | `gpu.d3d12.readback_memexport` and `gpu.vulkan.readback_memexport` | The setting of the driver, once any source has set it. Until then `gpu.xenos.readback_memexport`. |

Set the `gpu.xenos` setting and leave the settings of the drivers unset.

### runtime

These settings exist while the `rexkernel` SDK module is connected. Declared by `RuntimeSettings`, which `rexkernel` adds to the registry in `Connect`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `runtime.heap_size_mb` | `u32` | `256` | locked in game | Size in MiB of the first segment of the heap that the [shims](../runtime/shims.md) allocate from. 4 to 2048. |
| `runtime.title_memory_mb` | `u32` | `480` | locked in game | Title memory cap in MiB. When 0, there is no cap. 0 to 512. |
| `runtime.writable_code_segments` | `bool` | `false` | locked in game | Load code and read only data as writable memory. |
| `runtime.protect_zero` | `bool` | `true` | locked in game | Any access to the first 64 KiB of guest memory faults, which catches null pointers. |
| `runtime.protect_on_release` | `bool` | `false` | locked in game | Released memory faults on access. |
| `runtime.scribble_heap` | `bool` | `false` | locked in game | Fill new heap memory with a pattern. |
| `runtime.ignore_thread_priorities` | `bool` | `true` |  | Ignore the priorities that guest threads set. |
| `runtime.ignore_thread_affinities` | `bool` | `true` |  | Ignore the affinities that guest threads set. |
| `runtime.ffmpeg_verbose` | `bool` | `false` |  | Log FFmpeg messages during XMA decoding. |
| `runtime.terminate_timeout_ms` | `u32` | `2000` |  | How long `Unload` waits for guest threads, in ms. 0 to 60000. |

### kernel

These settings exist while the `rexkernel` SDK module is connected. Declared by `KernelSettings`, which `rexkernel` adds to the registry in `Connect`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `kernel.headless` | `bool` | `false` |  | System dialogs return immediately without showing. |
| `kernel.user_language` | `u32` | `1` | locked in game | Language that the game reads, as an XLanguage ID. When 0, the game reads the language of the host. |
| `kernel.user_country` | `u32` | `103` | locked in game | Country code that the game reads from the console configuration. |
| `kernel.license_mask` | `u32` | `0` | locked in game | The license bits that `XamContentGetLicenseMask` returns to the game, combined with OR. |
| `kernel.command_line` | `string` | `""` | locked in game | Command line arguments that the game sees after `default.xex`. |
| `kernel.debug_text_encoding` | `string` | `"utf8"` |  | Encoding of the narrow [debug text of the title](../runtime/kernel.md#debug-text-of-the-title), `utf8` or `shift_jis`. |

### title

These settings exist while the `rexkernel` SDK module is connected. Declared by `TitlePaths`, which `rexkernel` adds to the registry in `Connect`. Five of them have an older [command line option](#command-line-options).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `title.game_root` | `path` | `""` | locked in game | Game files as a folder, an STFS or SVOD package or a GDFX disc image, mounted as `game:`. A folder is read only unless `title.game_writable` is set. |
| `title.game_vfs_overlay` | `path` | `""` | locked in game | Host folder, package or disc image laid over `game:` as a VFS overlay. Its files win over the game source. When empty, there is no VFS overlay. |
| `title.game_vfs_write_overlay` | `path` | `""` | locked in game | Host folder that keeps the writes to a package or disc image `game:`. When empty, the writes go to a scratch folder that is emptied at exit. |
| `title.game_writable` | `bool` | `false` | locked in game | Let a folder `game:` take writes in place instead of being read only. |
| `title.update_root` | `path` | `""` | locked in game | Folder, package or disc image mounted as `update:`. When empty, there is no `update:` mount. The title update patch of the executable is read beside the executable, not from this mount (see [Load](../runtime/lifecycle.md#load)). |
| `title.metadata_root` | `path` | `""` | locked in game | Achievement icons and other metadata. When empty, the runtime searches near `title.game_root`. |
| `title.entry` | `string` | `"default.xex"` | locked in game | Executable under `game:` that `TitleRuntime::Load` loads. When empty, `Load` loads no executable. |
| `title.imports` | `string` | `""` | locked in game | Files under `game:` the executable may import from, separated by `\|`. |

### ui

Every program has these settings. Declared by [`UISettings`](../devices/ui.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.driver` | `string` | `"sdl3"` | init only | UI driver, `sdl3` or `none`. The driver loads only for an app that requires a UI. `none` runs headless and fails in an app that requires a UI, such as a `TitleApp`. |
| `ui.title` | `string` | `""` |  | Window title. When empty, the title is the program name and the build label. |
| `ui.window_width` | `i32` | `0` |  | Window width. When 0, the window has the width of `ui.resolution`, or the video mode width when that is empty. 0 to 16384. |
| `ui.window_height` | `i32` | `0` |  | Window height. When 0, the window has the height of `ui.resolution`, or the video mode height when that is empty. 0 to 16384. |
| `ui.fullscreen` | `bool` | `true` |  | Show the window in fullscreen. |
| `ui.fullscreen_exclusive` | `bool` | `false` |  | Exclusive instead of borderless fullscreen. |
| `ui.monitor` | `i32` | `0` |  | Index of the display that the window opens on. 0 to 16. |
| `ui.min_width` | `i32` | `0` |  | Smallest window width. 0 to 16384. |
| `ui.min_height` | `i32` | `0` |  | Smallest window height. 0 to 16384. |
| `ui.aspect_ratio` | `string` | `"stretch"` |  | Shape that the window keeps when resized. `stretch` keeps no fixed shape, and the other values are the ratios `4:3`, `5:4`, `3:2`, `16:10`, `16:9`, `21:9` or `32:9`. |
| `ui.resolution` | `string` | `""` |  | One value for both the window size and the video mode, which is the display mode that the console reports to the game. A preset such as `720p`, `1080p` or `4k`, or `WxH` such as `1920x1080`. The window uses it only while `ui.window_width` or `ui.window_height` is 0. When empty, the `ui.window_*` and `ui.video_mode_*` settings apply. |
| `ui.video_mode_width` | `i32` | `1280` | requires restart | Width of the video mode that the console reports to the game. 640 to 4095. |
| `ui.video_mode_height` | `i32` | `720` | requires restart | Height of the video mode that the console reports to the game. 480 to 4095. |
| `ui.video_mode_refresh_rate` | `f64` | `60.0` | requires restart | Refresh rate of the video mode that the console reports to the game. 24.0 to 240.0. |
| `ui.cursor_timeout` | `f64` | `0.0` |  | Seconds before an idle cursor hides. When 0, the cursor never hides. 0.0 to 3600.0. |

### ui.bind

Each overlay with a default key gets a hotkey setting, which the UI registers while the window is open.

- Each value is a key chord such as `Ctrl+K`.
- An empty value unbinds the key.

These are the four standard overlays.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.bind.debug` | `string` | `"F3"` |  | Toggles the debug overlay. |
| `ui.bind.console` | `string` | `"Backtick"` |  | Toggles the console overlay. |
| `ui.bind.settings` | `string` | `"F4"` |  | Toggles the settings overlay. |
| `ui.bind.achievements` | `string` | `"F7"` |  | Toggles the achievements overlay. |

### ui.sdl

This setting exists while the SDL3 UI driver is selected. Declared by `SDL3UIDriver` in `rexui-sdl3`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.sdl.video_driver` | `string` | `""` | init only | SDL video driver. When empty, SDL chooses its default. With `dummy`, the driver runs with no display. |

## Console Commands

Console commands run from the console overlay. They have dotted names like settings, but hold no value. `help` and `clear` are built into the overlay and are not registered commands. Declared by `ConsoleCommandTable`, which the UI adds to the registry while the window is open.

| Name | Meaning |
|---|---|
| `console.echo` | Writes its arguments to the log. |
| `console.find` | Writes the setting and command names that contain a substring to the log. |

## Command Line Options

Every setting is a command line option under its full name, such as `--title.game_root=path`. The options below, from earlier SDK versions, work too. They have no scope. Each takes a value, as in `--game_data_root=path`, and sets the setting in the table.

| Option | Setting |
|---|---|
| `--game_data_root` | `title.game_root` |
| `--user_data_root` | `app.user_root` |
| `--game_vfs_overlay` | `title.game_vfs_overlay` |
| `--game_vfs_write_overlay` | `title.game_vfs_write_overlay` |
| `--update_data_root` | `title.update_root` |
| `--cache_root` | `app.cache_root` |
| `--metadata_root` | `title.metadata_root` |
| `--config_file` | `app.config_file` |
| `--modules` | None. Logs a warning, because the driver settings choose the drivers. |

## Old Names

Earlier SDK versions had these names for the settings. The old names work in the config file, on the command line and in `SettingsRegistry::SetText`, and each use logs a warning that gives the new name. The environment is read under the new names only. Rename the keys in your config file to remove the warnings.

| Old name | Setting |
|---|---|
| `xenos.readback_resolve` | `gpu.xenos.readback_resolve` |
| `xenos.readback_memexport` | `gpu.xenos.readback_memexport` |
| `xenos.query_occlusion_fake_sample_count` | `gpu.xenos.query_occlusion_fake_sample_count` |
| `xenos.allow_invalid_fetch_constants` | `gpu.xenos.allow_invalid_fetch_constants` |
| `xenos.dump_shaders` | `gpu.xenos.dump_shaders` |
| `xenos.swap_post_effect` | `gpu.xenos.swap_post_effect` |
| `xenos.store_shaders` | `gpu.xenos.store_shaders` |
| `xenos.mrt_edram_used_range_clamp_to_min` | `gpu.xenos.mrt_edram_used_range_clamp_to_min` |
| `xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` |
| `xenos.texture_cache_memory_limit_render_to_texture` | `gpu.xenos.texture_cache_memory_limit_render_to_texture` |
| `xenos.texture_cache_memory_limit_soft` | `gpu.xenos.texture_cache_memory_limit_soft` |
| `xenos.texture_cache_memory_limit_hard` | `gpu.xenos.texture_cache_memory_limit_hard` |
| `xenos.texture_cache_memory_limit_soft_lifetime` | `gpu.xenos.texture_cache_memory_limit_soft_lifetime` |
| `xenos.pre_mask_resolve_l2_block` | `gpu.xenos.pre_mask_resolve_l2_block` |
| `xenos.force_convert_line_loops_to_strips` | `gpu.xenos.force_convert_line_loops_to_strips` |
| `xenos.force_convert_quad_lists_to_triangle_lists` | `gpu.xenos.force_convert_quad_lists_to_triangle_lists` |
| `xenos.force_convert_triangle_fans_to_lists` | `gpu.xenos.force_convert_triangle_fans_to_lists` |
| `xenos.primitive_processor_cache_min_indices` | `gpu.xenos.primitive_processor_cache_min_indices` |
| `xenos.half_pixel_offset` | `gpu.xenos.half_pixel_offset` |
| `xenos.resolve_resolution_scale_fill_half_pixel_offset` | `gpu.xenos.resolve_resolution_scale_fill_half_pixel_offset` |
| `xenos.execute_unclipped_draw_vs_on_cpu` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu` |
| `xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` |
| `kXenosCvars.readback_resolve` | `gpu.xenos.readback_resolve` |
| `gpu.present_letterbox` | `gpu.xenos.present_letterbox` |
| `gpu.present_safe_area_x` | `gpu.xenos.present_safe_area_x` |
| `gpu.present_safe_area_y` | `gpu.xenos.present_safe_area_y` |
| `gpu.present_dither` | `gpu.xenos.present_dither` |
| `gpu.present_allow_overscan_cutoff` | `gpu.xenos.present_allow_overscan_cutoff` |
| `xenos.clear_memory_page_state` | `gpu.xenos.clear_memory_page_state` |
| `xenos.occlusion_query_enable` | `gpu.xenos.occlusion_query_enable` |
| `xenos.readback_resolve_half_pixel_offset` | `gpu.xenos.readback_resolve_half_pixel_offset` |
| `xenos.readback_memexport_fast` | `gpu.xenos.readback_memexport_fast` |
| `xenos.async_shader_compilation` | `gpu.xenos.async_shader_compilation` |
| `xenos.native_2x_msaa` | `gpu.xenos.native_2x_msaa` |
| `xenos.depth_float24_round` | `gpu.xenos.depth_float24_round` |
| `xenos.depth_float24_convert_in_pixel_shader` | `gpu.xenos.depth_float24_convert_in_pixel_shader` |
| `xenos.depth_transfer_not_equal_test` | `gpu.xenos.depth_transfer_not_equal_test` |
| `xenos.gamma_render_target_as_unorm16` | `gpu.xenos.gamma_render_target_as_unorm16` |
| `xenos.snorm16_render_target_full_range` | `gpu.xenos.snorm16_render_target_full_range` |
| `xenos.direct_host_resolve` | `gpu.xenos.direct_host_resolve` |
| `xenos.texture_3d_to_2d` | `gpu.xenos.texture_3d_to_2d` |
| `d3d12.allow_tearing` | `gpu.d3d12.allow_tearing` |
| `d3d12.debug` | `gpu.d3d12.debug` |
| `d3d12.break_on_error` | `gpu.d3d12.break_on_error` |
| `d3d12.break_on_warning` | `gpu.d3d12.break_on_warning` |
| `d3d12.queue_priority` | `gpu.d3d12.queue_priority` |
| `gpu.debug_markers` | `gpu.d3d12.debug_markers` |
| `gpu.d3d12_adapter` | `gpu.d3d12.adapter` |
| `gpu.vulkan_device` | `gpu.vulkan.device` |
| `bind.debug` | `ui.bind.debug` |
| `bind.console` | `ui.bind.console` |
| `bind.settings` | `ui.bind.settings` |
| `bind.achievements` | `ui.bind.achievements` |
| `xenos.d3d12_bindless` | `gpu.d3d12.bindless` |
| `xenos.d3d12_readback_memexport` | `gpu.d3d12.readback_memexport` |
| `xenos.d3d12_readback_resolve` | `gpu.d3d12.readback_resolve` |
| `xenos.d3d12_submit_on_primary_buffer_end` | `gpu.d3d12.submit_on_primary_buffer_end` |
| `xenos.d3d12_dxbc_disasm` | `gpu.d3d12.dxbc_disasm` |
| `xenos.d3d12_dxbc_disasm_dxilconv` | `gpu.d3d12.dxbc_disasm_dxilconv` |
| `xenos.d3d12_pipeline_creation_threads` | `gpu.d3d12.pipeline_creation_threads` |
| `xenos.d3d12_tessellation_wireframe` | `gpu.d3d12.tessellation_wireframe` |
| `xenos.d3d12_native_stencil_value_output_intel` | `gpu.d3d12.native_stencil_value_output_intel` |
| `xenos.d3d12_render_target_path` | `gpu.d3d12.render_target_path` |
| `xenos.d3d12_tiled_shared_memory` | `gpu.d3d12.tiled_shared_memory` |
| `xenos.native_stencil_value_output` | `gpu.d3d12.native_stencil_value_output` |
| `xenos.use_fuzzy_alpha_epsilon` | `gpu.d3d12.use_fuzzy_alpha_epsilon` |
| `xenos.dxbc_switch` | `gpu.d3d12.dxbc_switch` |
| `xenos.dxbc_source_map` | `gpu.d3d12.dxbc_source_map` |
| `xenos.draw_resolution_scaled_texture_offsets` | `gpu.xenos.draw_resolution_scaled_texture_offsets` |
| `gpu.d3d12.draw_resolution_scaled_texture_offsets` | `gpu.xenos.draw_resolution_scaled_texture_offsets` |
| `vulkan.require_geometry_shader` | `gpu.vulkan.require_geometry_shader` |
| `vulkan.require_fill_mode_non_solid` | `gpu.vulkan.require_fill_mode_non_solid` |
| `vulkan.log_debug_messages` | `gpu.vulkan.log_debug_messages` |
| `vulkan.render_pass_clear` | `gpu.vulkan.render_pass_clear` |
| `vulkan.allow_present_mode_immediate` | `gpu.vulkan.allow_present_mode_immediate` |
| `vulkan.allow_present_mode_mailbox` | `gpu.vulkan.allow_present_mode_mailbox` |
| `vulkan.allow_present_mode_fifo_relaxed` | `gpu.vulkan.allow_present_mode_fifo_relaxed` |
| `vulkan.validation` | `gpu.vulkan.validation` |
| `vulkan.prefer_geometry_shader` | `gpu.vulkan.prefer_geometry_shader` |
| `vulkan.prefer_fragment_stores_and_atomics` | `gpu.vulkan.prefer_fragment_stores_and_atomics` |
| `vulkan.prefer_vertex_pipeline_stores_and_atomics` | `gpu.vulkan.prefer_vertex_pipeline_stores_and_atomics` |
| `vulkan.prefer_fill_mode_non_solid` | `gpu.vulkan.prefer_fill_mode_non_solid` |
| `xenos.vulkan_readback_resolve` | `gpu.vulkan.readback_resolve` |
| `xenos.vulkan_readback_memexport` | `gpu.vulkan.readback_memexport` |
| `xenos.vulkan_async_skip_incomplete_frames` | `gpu.vulkan.async_skip_incomplete_frames` |
| `xenos.vulkan_submit_on_primary_buffer_end` | `gpu.vulkan.submit_on_primary_buffer_end` |
| `xenos.vulkan_dynamic_rendering` | `gpu.vulkan.dynamic_rendering` |
| `xenos.vulkan_pipeline_creation_threads` | `gpu.vulkan.pipeline_creation_threads` |
| `xenos.vulkan_tessellation_wireframe` | `gpu.vulkan.tessellation_wireframe` |
| `xenos.vulkan_force_expand_point_sprites_in_vs` | `gpu.vulkan.force_expand_point_sprites_in_vs` |
| `xenos.vulkan_force_expand_rectangle_lists_in_vs` | `gpu.vulkan.force_expand_rectangle_lists_in_vs` |
| `xenos.vulkan_force_convert_quad_lists_to_triangle_lists` | `gpu.vulkan.force_convert_quad_lists_to_triangle_lists` |
| `xenos.vulkan_render_target_path` | `gpu.vulkan.render_target_path` |
| `xenos.vulkan_sparse_shared_memory` | `gpu.vulkan.sparse_shared_memory` |
| `xenos.vulkan_cube_map_edge_filtering_off` | `gpu.vulkan.cube_map_edge_filtering_off` |
| `hid.mappings_file` | `hid.sdl.mappings_file` |
| `hid.sdl.background_events` | `hid.background_input` |
| `ui.video_driver` | `ui.sdl.video_driver` |
| `paths.game_data_root` | `title.game_root` |
| `paths.user_data_root` | `app.user_root` |
| `paths.update_data_root` | `title.update_root` |
| `paths.cache_root` | `app.cache_root` |
| `paths.metadata_root` | `title.metadata_root` |
| `paths.config_file` | `app.config_file` |
| `runtime.terminate_timeout` | `runtime.terminate_timeout_ms` |
| `runtime.kernel.headless` | `kernel.headless` |
| `runtime.kernel.user_language` | `kernel.user_language` |
| `runtime.kernel.user_country` | `kernel.user_country` |
| `runtime.kernel.license_mask` | `kernel.license_mask` |
| `runtime.kernel.command_line` | `kernel.command_line` |
| `profiler` | `perf.profiler` |
| `single_instance` | `app.single_instance` |
| `audio_maxqframes` | `apu.max_queued_frames` |
| `audio_mute` | `apu.mute` |
| `ffmpeg_verbose` | `runtime.ffmpeg_verbose` |
| `clock_no_scaling` | `clock.no_scaling` |
| `log_level` | `log.level` |
| `log_file` | `log.file_name` |
| `log_flush_interval` | `log.flush_interval` |
| `guide_button` | `hid.guide_button` |
| `vibration` | `hid.vibration` |
| `left_stick_deadzone_percentage` | `hid.left_stick_deadzone` |
| `right_stick_deadzone_percentage` | `hid.right_stick_deadzone` |
| `mnk_mode` | `hid.mnk_mode` |
| `mnk_mouse` | `hid.mnk_mouse` |
| `mnk_sensitivity` | `hid.mnk_sensitivity` |
| `mnk_passthrough` | `hid.mnk_passthrough` |
| `keybind_a` | `hid.keybind_a` |
| `keybind_b` | `hid.keybind_b` |
| `keybind_x` | `hid.keybind_x` |
| `keybind_y` | `hid.keybind_y` |
| `keybind_left_trigger` | `hid.keybind_left_trigger` |
| `keybind_right_trigger` | `hid.keybind_right_trigger` |
| `keybind_left_shoulder` | `hid.keybind_left_shoulder` |
| `keybind_right_shoulder` | `hid.keybind_right_shoulder` |
| `keybind_lstick_up` | `hid.keybind_lstick_up` |
| `keybind_lstick_down` | `hid.keybind_lstick_down` |
| `keybind_lstick_left` | `hid.keybind_lstick_left` |
| `keybind_lstick_right` | `hid.keybind_lstick_right` |
| `keybind_lstick_press` | `hid.keybind_lstick_press` |
| `keybind_rstick_up` | `hid.keybind_rstick_up` |
| `keybind_rstick_down` | `hid.keybind_rstick_down` |
| `keybind_rstick_left` | `hid.keybind_rstick_left` |
| `keybind_rstick_right` | `hid.keybind_rstick_right` |
| `keybind_rstick_press` | `hid.keybind_rstick_press` |
| `keybind_dpad_up` | `hid.keybind_dpad_up` |
| `keybind_dpad_down` | `hid.keybind_dpad_down` |
| `keybind_dpad_left` | `hid.keybind_dpad_left` |
| `keybind_dpad_right` | `hid.keybind_dpad_right` |
| `keybind_back` | `hid.keybind_back` |
| `keybind_start` | `hid.keybind_start` |
| `keybind_guide` | `hid.keybind_guide` |
| `writable_code_segments` | `runtime.writable_code_segments` |
| `protect_zero` | `runtime.protect_zero` |
| `protect_on_release` | `runtime.protect_on_release` |
| `scribble_heap` | `runtime.scribble_heap` |
| `ignore_thread_priorities` | `runtime.ignore_thread_priorities` |
| `ignore_thread_affinities` | `runtime.ignore_thread_affinities` |
| `window_width` | `ui.window_width` |
| `window_height` | `ui.window_height` |
| `fullscreen` | `ui.fullscreen` |
| `fullscreen_exclusive` | `ui.fullscreen_exclusive` |
| `monitor` | `ui.monitor` |
| `video_mode_width` | `ui.video_mode_width` |
| `video_mode_height` | `ui.video_mode_height` |
| `resolution` | `ui.resolution` |
| `video_mode_refresh_rate` | `ui.video_mode_refresh_rate` |

### Removed Names

These names have no setting. The registry ignores a value set under one of them, and each use logs a warning.

| Old name | Use in its place |
|---|---|
| `max_file_size_bytes` | The `rexglue codegen` option `--max_file_size_bytes` (see [Limits](cli.md#limits)) |
| `max_discovery_iterations` | The `rexglue codegen` option `--max_discovery_iterations` (see [Limits](cli.md#limits)) |
| `max_vtable_iterations` | The `rexglue codegen` option `--max_vtable_iterations` (see [Limits](cli.md#limits)) |
| `max_resolve_iterations` | The `rexglue codegen` option `--max_resolve_iterations` (see [Limits](cli.md#limits)) |
| `max_eh_states` | The `rexglue codegen` option `--max_eh_states` (see [Limits](cli.md#limits)) |
| `max_eh_try_blocks` | The `rexglue codegen` option `--max_eh_try_blocks` (see [Limits](cli.md#limits)) |
| `max_eh_ip_map_entries` | The `rexglue codegen` option `--max_eh_ip_map_entries` (see [Limits](cli.md#limits)) |
| `max_seh_scope_entries` | The `rexglue codegen` option `--max_seh_scope_entries` (see [Limits](cli.md#limits)) |
| `backward_scan_limit` | The `rexglue codegen` option `--backward_scan_limit` (see [Limits](cli.md#limits)) |
| `max_jump_table_entries` | The `rexglue codegen` option `--max_jump_table_entries` (see [Limits](cli.md#limits)) |
| `license_mask` | `kernel.license_mask` |
| `user_country` | `kernel.user_country` |
| `user_language` | `kernel.user_language` |
| `headless` | `kernel.headless` |
| `hid_mappings_file` | `hid.sdl.mappings_file` |
| `video_driver` | `ui.sdl.video_driver` |
| `game_data_root` | `title.game_root` |
| `user_data_root` | `app.user_root` |
| `update_data_root` | `title.update_root` |
| `cache_root` | `app.cache_root` |
| `metadata_root` | `title.metadata_root` |
| `log.timestamps` | `log.pattern` |
| `log.show_category` | `log.pattern` |
| `log.show_thread` | `log.pattern` |
| `filesystem.game_mount_flags` | `title.game_writable` |
| `xenos.present_from_non_ui_thread` | Nothing. Presentation no longer depends on a setting. |

These names were removed with no replacement:

- `progress_log_frequency`
- `max_blocks_per_function`
- `clock_source_raw`
- `log_verbose`
- `log_noisy`
- `perf_log_csv`
- `dump_source`
- `dump_path`
- `allow_game_relative_writes`
- `input_backend`
- `rexcrt_heap_enable`
- `rexcrt_heap_size_mb`
- `kernel_pix`
- `log_high_frequency_kernel_calls`
- `cl`
- `kernel_debug_monitor`
- `kernel_cert_monitor`

### log.file

`log.file` is a flag. If an older config file sets `log.file` to a path, the registry:

- Sets `log.file` to `true` and `log.file_name` to the file name.
- Sets `app.log_root` to the folder of the path, when the path has one.
- Logs a warning.

An empty value changes nothing.
