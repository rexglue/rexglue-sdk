# Settings

A setting is a named value that changes how a program works, such as `gpu.vsync` or `log.level`. Users can change settings in a config file, on the command line, in the environment or while the program runs. The SDK defines the settings in the [list on this page](#settings-list), and your code can read them, change their defaults and define its own.

The name of a setting consists of a scope and a member name, separated by a dot. The scope groups related settings and can contain dots itself, as in `gpu.xenos.store_shaders`.

## Changing a Setting

### Config File

The config file is a TOML file with the name of the program, such as `mygame.toml`, in the [app folder](../filesystem/filesystem.md#app-folder). The file is optional. Create it with a text editor or [save it from the program](#settings-overlay).

Each scope is a table, and each setting is a key:

```toml
[gpu]
vsync = false
resolution_scale_x = 2

[gpu.xenos]
shader_dump_path = "shader_dump"
```

You can write the full name in quotes instead, as in `"gpu.vsync" = false`. The config file does not accept arrays, dates or times as values.

To use a different file, set its path on the command line:

```
mygame --app.config_file=test.toml
```

The program runs without a config file when the path is empty. You cannot set `app.config_file` in the config file or in the environment, and an `app.root` value from either of them does not change which config file the program reads.

### Command Line

Write two hyphens and the full name of the setting:

```
mygame --gpu.vsync=false --ui.fullscreen=false
```

| Form | Result |
|---|---|
| `--scope.name=value` | Sets the value. |
| `--scope.name value` | Sets the value, unless the next argument starts with two hyphens. |
| `--scope.name` | Sets a `bool` setting to `true`. |
| `--no-scope.name` | Sets a `bool` setting to `false`. |

If your program takes arguments that are not options, put them before the options. In `--gpu.vsync myfile`, the program reads `myfile` as the value of the setting.

### Environment

The environment variable of a setting is `REX_` followed by the full name in capital letters, with underscores in place of the dots. For example, `REX_GPU_VSYNC` sets `gpu.vsync`:

=== "Windows (PowerShell)"

    ```powershell
    $env:REX_GPU_VSYNC = "false"
    ```

=== "Linux and macOS"

    ```bash
    export REX_GPU_VSYNC=false
    ```

### Settings Overlay

Press F4 while the program runs to open the settings overlay. It lists the settings by scope and has a search field. A setting that you cannot change at that moment is disabled.

To change a key binding, select **Rebind** and press the new key. The new key replaces all keys of the binding. The overlay can change key bindings only while `hid.keyboard_as_pad` is on.

Changes last until the program exits. Select **Save to config** to write them to the config file.

### Console Overlay

Press the backtick key while the program runs to open the console overlay. Enter the name of a setting to show its value, or the name and a value to change it:

```
gpu.vsync
gpu.vsync false
```

Enter `help` to list every setting with its value, or `console.find` and a part of a name to search for one. See [Console Commands](#console-commands) for the other commands.

## Precedence {#sources-and-precedence}

When several sources set the same setting, the SDK uses the value of the source with the highest precedence. For example, a value on the command line replaces the value in the config file.

### Layers

Each source writes its values at a layer. The layers are listed from the lowest precedence to the highest:

| Layer | `rex::SettingLayer` | Source |
|---|---|---|
| Default | `kDefault` | The default in the definition of the setting |
| Title | `kTitle` | Your code while no game runs |
| File | `kFile` | The config file |
| Environment | `kEnvironment` | A `REX_` environment variable |
| Command line | `kCommandLine` | A command line option |
| Runtime | `kRuntime` | The settings overlay, the console overlay, and your code while a game runs |
| Lock | `kLock` | A value that your code [locks](#locking-a-value) |

A new value replaces the old one when it comes from the same layer or a higher one.

### When Changes Take Effect {#restriction}

Most settings can change at any time. The others have a restriction, which the [settings list](#settings-list) shows for each setting:

| Restriction | Meaning |
|---|---|
| requires restart | You can change the setting at any time. The new value takes effect the next time the program starts or [reloads](app-lifecycle.md#reload). |
| init only | You can change the setting only before the program finishes its startup, for example in the config file or on the command line. |
| locked in game | You can change the setting while no game runs. |

To apply a setting that requires a restart, save the settings in the overlay and start the program again.

### Invalid Values {#values-and-errors}

A value must have the type of the setting:

| Type | Accepted values |
|---|---|
| `bool` | `true` or `false` in any letter case, `1` or `0` |
| `i32`, `i64` | Whole decimal number |
| `u32`, `u64` | Whole decimal number that is not negative |
| `f64` | Decimal number such as `1.5` or `2e-3` |
| `string`, `path` | Any text, in quotes in the config file |

Numbers cannot contain spaces, a plus sign or hexadecimal digits. Some settings accept only a range of numbers or a list of values. The SDK refuses a value outside them and does not adjust it. The settings overlay is an exception and changes a number to the nearest accepted value.

A wrong value never stops the program from starting. The program logs a warning and does the following:

| Problem | Result |
|---|---|
| A value is not valid | The setting keeps the value from the lower layers. |
| The config file has a syntax error | The program ignores the whole file. The warning contains the line and column. |
| No setting has the name | The program ignores the value and logs `unknown setting '<name>' from CommandLine` or `from Config`. |
| A command line option does not have the form of a setting name | The program ignores the option and logs `unknown option`. |

The settings of a module exist only while the module is loaded. The `unknown setting` warning therefore appears for a correct name when its module is not in use, for example for a `gpu.d3d12` setting while the program runs with Vulkan. You can ignore the warning in this case.

A misspelled environment variable does not cause a warning.

## Defining Settings

Derive a class from `rex::SettingOwner` and declare each setting with `REX_SETTING`:

```cpp
// mixer_settings.h
#pragma once

#include <string>

#include <rex/setting.h>

class MixerSettings : public rex::SettingOwner {
 public:
  MixerSettings() : SettingOwner("mixer") {}

  REX_SETTING(bool, mute, false, "Silence all output");
  REX_SETTING(rex::f64, volume, 1.0, "Output volume", rex::Range{0.0, 1.0});
  REX_SETTING(std::string, quality, "high", "Resampler quality", rex::Allowed("low", "high"),
              rex::kRequiresRestart);
};
```

The constructor sets the scope, so this class defines `mixer.mute`, `mixer.volume` and `mixer.quality`. The arguments of `REX_SETTING` are the type, the member name, the default, the help text and optional [traits](#traits). The overlays show the help text to the user.

The type can be `bool`, `rex::i32`, `rex::i64`, `rex::u32`, `rex::u64`, `rex::f64`, `std::string` or `std::filesystem::path`. Use lowercase letters, digits and underscores in names, and start each name with a letter. The command line does not accept other names.

### Registering the Class

A setting is available after you register its class. In an app, add the class as a member and register it in `OnConfigure`, which runs before the program reads the command line and the config file:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  return settings.Register(mixer_settings_);
}
```

In a module, register the class in `Connect` and unregister it in `Disconnect`:

```cpp
rex::Result<void> Mixer::Connect(rex::IInterfaceFactory&) {
  return REX_SETTINGS().Register(settings_);
}

void Mixer::Disconnect() {
  REX_SETTINGS().Unregister(settings_);
}
```

`REX_SETTINGS()` from `rex/settings_registry.h` returns the settings registry, which holds all registered settings. When you register a class, its settings receive the values that the user set for them earlier, such as in the config file. Registration fails when another registered class has a setting with the same name, or when the name is an [alias](#renaming-a-setting).

A program without an app class registers its settings in the same way and calls `REX_SETTINGS().Load` to read a config file.

### Traits

A trait limits the values of a setting or changes how the setting works:

| Trait | Effect |
|---|---|
| `rex::Range{min, max}` | Accepts only numbers in this range. |
| `rex::Allowed(...)` | Accepts only the listed values. The settings overlay shows them as a list. |
| `rex::kRequiresRestart` | Applies a change made after startup at the next start or [reload](app-lifecycle.md#reload) of the program. |
| `rex::kInitOnly` | Refuses changes after startup, from immediately before `OnInit`. |
| `rex::kLockedInGame` | Refuses changes from the launch of a game until it unloads. |
| `rex::kNoSave` | Excludes the setting from the config file when the program saves it. |
| `rex::kDebugOnly` | Hides the setting from the settings overlay outside Debug builds. |
| `rex::kKeyChord` | Lets the user set the value by pressing a key in the settings overlay. |

### Paths

The value of a path setting can contain the name of another setting in braces. `Get` replaces it with the value of that setting:

```cpp
REX_SETTING(std::filesystem::path, preset_folder, "{app.user_root}/presets", "Folder of the presets");
```

The folder moves when the user changes `app.user_root`. If no setting has the name in braces, the text stays as it is.

### Renaming a Setting

When you rename a setting, add the old name as an alias. Existing config files and command lines continue to work, and the program logs a warning with the new name. For example, after you rename `mixer.volume` to `mixer.gain` in the class, call `AddAlias` in `OnConfigure` with the old name first:

```cpp
settings.AddAlias("mixer.volume", "mixer.gain");
```

If you remove a setting, pass an empty string as the new name. The program then ignores the old name and logs a warning. An alias that you add does not apply to environment variables.

## Using Settings in Code

Read a setting with `Get` and change it with `Set`:

```cpp
if (!settings_.mute.Get()) {
  Play(settings_.volume.Get());
}

if (auto set = settings_.volume.Set(0.5); !set) {
  REXLOG_WARN("{}", set.error().message);
}
```

`Set` returns an error in these cases:

- The value is outside the range or the allowed values.
- A higher layer holds the setting, for example because the user set it on the command line.
- The setting has a restriction that prevents the change, or your code locked it.

While a game runs, `Set` writes at the runtime layer. At other times it writes at the title layer, which is below the config file. To replace the choice of the user, pass the layer, as in `Set(rex::SettingLayer::kRuntime, 0.5)`.

`Reset` returns a setting to its default, even if the user set the value on the command line. It returns an error when the setting is locked or its restriction prevents the change.

After startup, a new value of a setting with `kRequiresRestart` waits for the next start or [reload](app-lifecycle.md#reload) of the program. Until then, `Get` returns the old value and `GetPendingValue` returns the new one. `REX_SETTINGS().GetSettingsPendingRestart()` lists the settings that wait.

### SDK Settings {#settings-classes}

Each group of SDK settings has a class. The following table shows how to get it in your app class:

| Scope | Class | Access |
|---|---|---|
| `app` | `rex::app::App` | Members of your class, for `name`, `root`, `log_root` and `instance_lock` |
| `app` | `rex::PathSettings` | `REX_PATHS()`, for `config_file`, `user_root` and `cache_root` |
| `log` | `rex::Logger` | `REX_LOGGER()` |
| `gpu` | `rex::gpu::GraphicsSettings` | `GetGraphics().GetSettings()` |
| `gpu.xd3d` | `rex::gpu::xd3d::XD3DSettings` | `rex::gpu::xd3d::GetSettings()`, which returns null in `OnConfigure` and with another graphics module |
| `apu` | `rex::apu::AudioSettings` | `GetAudio().GetSettings()` |
| `hid` | `rex::hid::InputSettings` | `GetInput().GetSettings()` |
| `ui` | `rex::ui::UISettings` | `GetUI().GetSettings()` |
| `title` | `rex::kernel::TitlePaths` | `GetTitleRuntime().GetTitlePaths()` |
| `runtime` | `rex::kernel::RuntimeSettings` | `GetTitleRuntime().GetRuntimeSettings()` |
| `kernel` | `rex::kernel::KernelSettings` | `GetTitleRuntime().GetKernelSettings()` |

`GetTitleRuntime()` is a function of `rex::app::TitleApp`. Outside the app class, get the system with a macro such as `REX_GRAPHICS()`. See [Using a Module](../modules/index.md#using-a-module).

For any other setting, use its name. `REX_SETTINGS().Find` returns the setting, and `REX_SETTINGS().SetText` sets it from text at the runtime layer.

### Changing a Default

Your program can change the default of an SDK setting and leave the final choice to the user. Write the value at the title layer in `OnConfigure`:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "ui.fullscreen", "false"));
  return settings.Register(mixer_settings_);
}
```

This form of `SetText` succeeds and changes nothing when a higher layer holds the setting. Use it in `OnConfigure` instead of `Set`, which returns an error in that case. A setting can hold a value of the user in `OnConfigure` after a [reload](app-lifecycle.md#reload).

### Locking a Value

Call `Lock` in `OnConfigure` when your program works only with one value. For example, this program supports only a video mode of 1280 by 720:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  auto& ui = GetUI().GetSettings();
  REX_TRY_VOID(ui.video_mode_width.Lock(1280));
  REX_TRY_VOID(ui.video_mode_height.Lock(720));
  return settings.Register(mixer_settings_);
}
```

The program ignores values for a locked setting in the config file, in the environment and on the command line. Later changes from code or an overlay return an error.

### Reacting to Changes {#change-callbacks}

Register a function when your code must respond to a new value immediately:

| Function | When the SDK calls your function |
|---|---|
| `Bind` | Once with the current value before `Bind` returns, and after each change |
| `OnChange` | After each change |

Both return a `rex::ScopeGuard` from `rex/utility.h`, an object that removes your function when it is destroyed. Store the guard as a member of the class that the function uses:

```cpp
class Mixer {
 public:
  explicit Mixer(MixerSettings& settings)
      : volume_guard_(settings.volume.Bind([this](const rex::f64& volume) { SetGain(volume); })) {}

 private:
  void SetGain(rex::f64 volume);

  rex::ScopeGuard volume_guard_;
};
```

Follow these rules in the function:

- It runs on the thread that changes the setting, before the call that changes it returns. Post work that belongs to another thread, and do not wait for that thread.
- It can change other settings. Their functions run after the current function returns.
- Do not let two functions change each other's settings in a loop. The SDK stops the loop after 16 calls and logs an error.

To watch several settings with one function, use `rex::Bind`. The function receives all values, in the order of the settings:

```cpp
guard_ = rex::Bind([this](const bool& mute, const rex::f64& volume) { Update(mute, volume); },
                   settings.mute, settings.volume);
```

To change several settings and call each function only once, create a `rex::SettingsBatch`:

```cpp
rex::Result<void> ApplyPreset(MixerSettings& settings) {
  rex::SettingsBatch batch;
  REX_TRY_VOID(settings.volume.Set(0.5));
  REX_TRY_VOID(settings.mute.Set(false));
  return rex::Ok();
}  // The functions run here.
```

### Saving

The program does not save settings when it exits. The user saves them with **Save to config** in the settings overlay. To save them from code, call `rex::app::SaveSettings()` from `rex/app/app.h`. It writes to the config file of the program and works from any thread. To write another file, call `REX_SETTINGS().Save` with its path.

The layer of a value decides what happens to its entry in the file:

| Layer of the value | Entry in the file |
|---|---|
| File or runtime | Written, even if the value equals the default |
| Default or title | Removed |
| Environment, command line or lock | Not changed |

A value that your code writes at the title layer is therefore not saved. In an app that does not run a game, write the choices of the user at the runtime layer. Settings with `kNoSave` are always removed.

Saving removes the comments from the file. Entries with an unknown name stay. An entry with an [old name](#old-names) moves to the new name. If the file has a syntax error, saving fails and the file does not change.

To apply settings that require a restart from code, save the settings and then call `rex::app::RequestRestart()`.

### Adding Console Commands {#commands}

A command is an action that the user runs by name in the console overlay or with a button in the settings overlay. Declare it in a settings class with `REX_COMMAND` from `rex/console_command.h`:

```cpp
class MixerSettings : public rex::SettingOwner {
 public:
  MixerSettings() : SettingOwner("mixer") {}

  REX_SETTING(rex::f64, volume, 1.0, "Output volume", rex::Range{0.0, 1.0});
  REX_COMMAND(reset, "Restore the mixer defaults",
              [this](std::string_view) { return volume.Reset(); });
};
```

The command `mixer.reset` runs the function. The function receives the text after the name of the command and returns a `rex::Result<void>`. The console shows the message of an error. To run a command from code, call `REX_SETTINGS().RunCommand`.

## Settings List

The following sections list the settings of the SDK by scope. A default such as `{app.root}/logs` contains the value of another setting. The Restriction column is empty for settings that can change at any time. See [When Changes Take Effect](#restriction) for the restrictions.

### app

Name and folders of the program. See [Program Folders](../filesystem/filesystem.md#app-folders) for the contents of each folder.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `app.name` | `string` | `""` | init only | Base name of the default config file and the log file. Passed to the `App` constructor and never written to the config file. |
| `app.root` | `path` | `""` | init only | Base folder that the other default paths start from. When empty, it is the [app folder](../filesystem/filesystem.md#app-folder). |
| `app.config_file` | `path` | `"{app.root}/{app.name}.toml"` | init only | Config file loaded at startup. |
| `app.log_root` | `path` | `"{app.root}/logs"` | init only | Log folder. |
| `app.user_root` | `path` | `"{app.root}/user"` | init only | Saves, content packages and profile data. |
| `app.cache_root` | `path` | `"{app.user_root}/cache"` | init only | Shader and pipeline caches, and the folder `game_writes` that takes the writes to a package or disc image game until exit. When empty, the SDK keeps neither. |
| `app.instance_lock` | `string` | `""` | init only | A lock name. A second copy with the same name fails to start. When empty, the app takes no lock. |

### clock

The clock that the game reads.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `clock.time_scaling` | `bool` | `true` |  | The guest clock runs at the guest time scale. When `false`, it follows host time. |

### log

Log output. See [Logging](logging.md) for the levels and the log file.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `log.level` | `string` | `"info"` |  | Level for categories without their own. `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` or `off`. |
| `log.flush_level` | `string` | `"warn"` | init only | Lowest level that flushes every log output immediately. Same values as `log.level`. |
| `log.flush_interval` | `i32` | `1` | init only | Seconds between flushes of the log outputs. 0 to 60. |
| `log.console` | `bool` | `true` | init only | Log to the terminal. |
| `log.debugger` | `bool` | `true` | init only | Log to an attached debugger, on Windows only. |
| `log.file` | `bool` | `true` | init only | Log to a file under `app.log_root`. |
| `log.file_name` | `string` | `""` | init only | Name of the log file. When empty, the file has the name of the app. See [Logging](logging.md#settings). |
| `log.max_old_log_bytes` | `i64` | `0` | init only | Bytes of old log files to keep. When 0, the logger keeps all of them. 0 to 9007199254740992. |
| `log.pattern` | `string` | `"%^%Y-%m-%d %H:%M:%S.%e %Q %-10n %j %v%$"` | init only | Layout of each line, an spdlog pattern. `%Q` is the level letter, `%j` the thread and `%w` the frame number, the guest swaps so far, written as `f` and six digits. |
| `log.color` | `bool` | `false` | init only | Color the terminal output. |

### log.categories

Each log category has a setting for its level. For example, `log.categories.gpu` sets the level of the category `gpu`. The values are `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` and `off`. The default is empty, and the category then uses the value of `log.level`. See [Log Categories](logging.md#built-in-categories) for the categories of the SDK.

### perf

Profiling and measurement. See [Profiling with Tracy](../contributing/profiling-with-tracy.md) and [Running the Benchmarks](../contributing/running-benchmarks.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `perf.profiler` | `bool` | `false` | init only | Start Tracy at startup. Needs a build with Tracy. See [Profiling with Tracy](../contributing/profiling-with-tracy.md). |
| `perf.alloc_stack_depth` | `i32` | `0` |  | Stack frames Tracy captures per allocation. When 0, Tracy captures none. 0 to 32. |
| `perf.counters_csv` | `path` | `""` | init only | Write the per frame counters CSV to this file while the title runs. Leave it empty to write none. Works in Debug and RelWithDebInfo builds. Never written to the config file. See [Counters CSV](../contributing/running-benchmarks.md#counters-csv). |
| `perf.exit_after_seconds` | `f64` | `0.0` | init only | End the program with exit code 0 this many seconds after the first frame. Leave it at 0 for no limit. 0.0 to 86400.0. Works in Debug and RelWithDebInfo builds. Never written to the config file. |
| `perf.exit_after_frames` | `u32` | `0` | init only | End the program with exit code 0 after this many frames. Leave it at 0 for no limit. 0 to 100000000. Works in Debug and RelWithDebInfo builds. Never written to the config file. |
| `perf.gpu_timing` | `bool` | `false` | init only | Measure the GPU busy time of each frame with timestamp queries. Works in Debug and RelWithDebInfo builds. Never written to the config file. See [Counters](../contributing/running-benchmarks.md#counters). |

### apu

Audio output. See [Audio](../devices/audio.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `apu.driver` | `string` | `""` | requires restart | Audio modules to try, as module names separated by commas, such as `rexapu-sdl3`. The program uses the first one that starts. When the value is empty, it tries the audio modules in `SUPPORTED_DRIVERS` of its [module list](../reference/cmake.md#module-list) in order. With `none`, the program plays no sound. |
| `apu.mute` | `bool` | `false` |  | Mute the audio output. |
| `apu.mute_unfocused` | `bool` | `false` |  | Mute while the window has no focus. |
| `apu.gain` | `f64` | `1.0` |  | Output gain as a factor. 0.0 to 4.0. |
| `apu.center_gain` | `f64` | `1.0` |  | Center level on a surround device. 0.0 to 2.0. |
| `apu.surround_gain` | `f64` | `1.0` |  | Surround level on a surround device. 0.0 to 2.0. |
| `apu.lfe_gain` | `f64` | `1.0` |  | LFE level on a surround device. 0.0 to 2.0. |
| `apu.force_stereo` | `bool` | `false` | init only | Open the device with 2 channels and fold the mix to stereo, even when the device offers more. |
| `apu.peak_mute_threshold` | `f64` | `0.0` |  | Highest peak level of a stream. The program silences a stream while its peak stays above this level. When 0, the limit is off. 0.0 to 8.0. |
| `apu.max_queued_frames` | `u32` | `8` | locked in game | Frames one stream may queue. 4 to 64. |

### hid

Gamepads, keyboard and mouse. See [Input](../devices/input.md).

The `hid.keybind_` settings assign keys to the buttons and sticks of a gamepad and apply while `hid.keyboard_as_pad` is on. Each value is a key or a key combination such as `Shift+Up`. Separate several of them with commas.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `hid.drivers` | `string` | `""` | requires restart | Input modules to use, as module names separated by commas, such as `rexhid-sdl3`. The program uses every listed module that starts. When two modules find the same gamepad, the program uses the module listed first. When the value is empty, it uses the input modules in `SUPPORTED_DRIVERS` of its [module list](../reference/cmake.md#module-list). With `none`, the program loads no input module. |
| `hid.all_pads_as_user_0` | `bool` | `false` | init only | Every input device goes to user 0. |
| `hid.vibration` | `bool` | `true` |  | Allow vibration of gamepads. |
| `hid.guide_button` | `bool` | `false` |  | Pass the guide button to the game. |
| `hid.keep_short_presses` | `bool` | `true` |  | Keep a button press that ends before the game reads the gamepad, and report it in the next read. See [Short Presses](../devices/input.md#short-presses). |
| `hid.background_input` | `bool` | `false` |  | Gamepads deliver input and vibrate while the window does not have focus. When off, every gamepad reads neutral and does not vibrate without focus, and its presses are discarded. The keyboard and mouse gamepad reads neutral without focus at either value. |
| `hid.left_stick_deadzone` | `f64` | `0.0` |  | Deadzone of the left stick, as a fraction of its full travel. The program ignores movement inside it. 0.0 to 0.99. |
| `hid.right_stick_deadzone` | `f64` | `0.0` |  | Deadzone of the right stick, as a fraction of its full travel. The program ignores movement inside it. 0.0 to 0.99. |
| `hid.keyboard_as_pad` | `bool` | `false` |  | Keyboard and mouse act as a gamepad. |
| `hid.mouse_as_right_stick` | `bool` | `false` |  | The mouse moves the right stick. |
| `hid.mouse_sensitivity` | `f64` | `1.0` |  | Mouse to stick scale. 0.01 to 100.0. |
| `hid.keystroke_passthrough` | `bool` | `false` |  | Keys reach the game as keystrokes. |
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

The SDL3 input module, `rexhid-sdl3`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `hid.sdl.mappings_file` | `path` | `"{app.root}/gamecontrollerdb.txt"` | init only | SDL gamepad mappings file. |

### gpu

Graphics output. See [Graphics](../devices/graphics.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.driver` | `string` | `""` | requires restart | Graphics modules to try, as module names separated by commas, such as `rexgpu-xenos-vulkan`. The program uses the first one that starts. When the value is empty, it tries the graphics modules in `SUPPORTED_DRIVERS` of its [module list](../reference/cmake.md#module-list) in order. With `none`, it loads no graphics module. |
| `gpu.vsync` | `bool` | `true` |  | Wait for vblank when presenting. `rexgpu-xenos-vulkan` then presents with mailbox, else immediate, and uses FIFO only when neither is allowed and available. `rexgpu-xenos-d3d12` and `rexgpu-xd3d` wait for vblank. |
| `gpu.frame_limit` | `f64` | `0.0` |  | Most frames per second. When 0, there is no limit. With the [XD3D renderer](../devices/xd3d.md), the game runs no faster than this rate. With any other graphics module, only the presents are limited. 0.0 to 1000.0, and a value above 0 and below 1.0 counts as 1.0. |
| `gpu.vblank_rate` | `f64` | `0.0` |  | Guest vblank rate in Hz. When 0, it is the refresh rate that the game requests, or else the refresh rate of the video mode. A game that presents on vblank is capped to this rate, and the refresh rate the game reads does not change. 0.0 to 1000.0, and a value above 0 and below 1.0 counts as 1.0. |
| `gpu.resolution_scale_x` | `i32` | `1` | requires restart | Horizontal draw resolution scale. 1 to 8. |
| `gpu.resolution_scale_y` | `i32` | `1` | requires restart | Vertical draw resolution scale. 1 to 8. |
| `gpu.anisotropy` | `i32` | `4` |  | Anisotropic filtering level of textures, which is 2, 4, 8 or 16. With 1, textures have no anisotropic filtering. With 0, the game chooses the level. |

### gpu.xenos

The Xenos graphics modules, with any host API.

#### Presentation

These settings control how the window shows a finished frame.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.present_letterbox` | `bool` | `true` |  | Keep the aspect ratio of the game with bars. |
| `gpu.xenos.present_aspect` | `string` | `""` |  | Aspect ratio of the presented image as `W:H`, such as `16:9`. When empty or invalid, the image has the ratio of the video mode. Each term is 1 to 4095, and the ratio is 16:1 to 1:16. Never written to the config file. See [Changing the Aspect Ratio](../devices/graphics.md#changing-the-aspect-ratio). |
| `gpu.xenos.present_safe_area_x` | `i32` | `90` |  | The horizontal safe area as a percent of the screen. 50 to 100. |
| `gpu.xenos.present_safe_area_y` | `i32` | `90` |  | The vertical safe area as a percent of the screen. 50 to 100. |
| `gpu.xenos.present_allow_overscan_cutoff` | `bool` | `false` |  | Allow the presented image to cut off the overscan area. |
| `gpu.xenos.present_dither` | `bool` | `false` |  | Dither when presenting to an 8 bit swap chain. |
| `gpu.xenos.swap_post_effect` | `string` | `"none"` | requires restart | Antialiasing filter applied to the final image. `none`, `fxaa` or `fxaa_extreme`. |

#### Readback

Some games read the images and data that the GPU produced. These settings copy the results of the host GPU back to guest memory. See [Readback Settings](#readback-settings) for how they work together with the settings of each host API.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.readback_resolve` | `string` | `"none"` |  | Copies the result of each render to texture resolve back to guest memory, for games that read it. `none` is off. `fast` copies the previous result of the same resolve, and waits only when the GPU has not finished copying that result yet. `some` copies only the first result of each resolve and never waits after that. `full` waits for the GPU and copies every resolve, which is slow. See [Readback Settings](#readback-settings). |
| `gpu.xenos.readback_memexport` | `bool` | `true` |  | Copies data that shaders write with memory export back to guest memory, which keeps guest memory coherent and costs GPU and CPU synchronization. See [Readback Settings](#readback-settings). |
| `gpu.xenos.readback_memexport_fast` | `bool` | `true` |  | Use the fast double buffered memexport readback when possible. It falls back to the full synchronous readback. |
| `gpu.xenos.readback_resolve_half_pixel_offset` | `bool` | `false` |  | With draw resolution scaling active, sample from the center of each scaled block when a resolve readback scales down. |

#### Shaders and Caches

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.store_shaders` | `bool` | `true` |  | Cache compiled shaders on disk. |
| `gpu.xenos.async_shader_compilation` | `bool` | `true` |  | Compile shaders and create pipelines on background threads, which reduces stutter. The draws of a pipeline are skipped until it is ready. |
| `gpu.xenos.async_skip_incomplete_frames` | `bool` | `true` |  | Keep the previous frame on screen while a new frame has skipped draws. When false, such a frame is shown and objects can be missing from it. |
| `gpu.xenos.shader_dump_path` | `string` | `""` |  | Shader dump folder. When empty, the program dumps no shaders. |
| `gpu.xenos.texture_cache_render_to_texture_limit_mb` | `i32` | `24` | requires restart | The texture cache memory limit for render to texture, in MB. 1 to 256. |
| `gpu.xenos.texture_cache_soft_limit_mb` | `i32` | `384` | requires restart | The soft texture cache memory limit in MB. 64 to 4096. |
| `gpu.xenos.texture_cache_hard_limit_mb` | `i32` | `768` | requires restart | The hard texture cache memory limit in MB. 128 to 8192. |
| `gpu.xenos.texture_cache_soft_limit_lifetime_seconds` | `i32` | `30` |  | How many seconds a texture may exceed the soft limit before it is removed. 1 to 3600. |
| `gpu.xenos.primitive_processor_cache_min_indices` | `i32` | `0` |  | The smallest index count for which the primitive processor caches a result. 0 to 1000000. |

#### Compatibility Switches

Leave these settings at the default. Change one only to test whether it removes a rendering fault in a game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xenos.query_occlusion_fake_sample_count` | `i32` | `1000` |  | The sample count that the game receives for an occlusion query that the host does not run, such as while `gpu.xenos.occlusion_query_enable` is off. 1 to 100000. |
| `gpu.xenos.mrt_edram_used_range_clamp_to_min` | `bool` | `true` |  | Clamp the used EDRAM range of multiple render targets to the minimum. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` | `bool` | `true` |  | Run the vertex shader of an unclipped draw on the CPU when render targets use pixel shader interlock, which is the `rov` path on Direct3D 12 and the `fsi` path on Vulkan. |
| `gpu.xenos.pre_mask_resolve_l2_block` | `bool` | `true` |  | Mask scaled resolve L2 blocks to the write range before iterating. |
| `gpu.xenos.force_convert_line_loops_to_strips` | `bool` | `false` |  | Convert line loops to line strips. |
| `gpu.xenos.force_convert_quad_lists_to_triangle_lists` | `bool` | `false` |  | Convert quad lists to triangle lists. |
| `gpu.xenos.force_convert_triangle_fans_to_lists` | `bool` | `false` |  | Convert triangle fans to triangle lists. |
| `gpu.xenos.half_pixel_offset` | `bool` | `true` |  | Apply the half pixel offset. |
| `gpu.xenos.resolve_resolution_scale_fill_half_pixel_offset` | `bool` | `true` |  | Fill the half pixel offset during a resolve with resolution scaling. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu` | `bool` | `true` |  | Run the vertex shader of an unclipped draw on the CPU. |
| `gpu.xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` | `bool` | `false` |  | Run the vertex shader of an unclipped draw on the CPU, with the scissor applied. |
| `gpu.xenos.clear_memory_page_state` | `bool` | `true` |  | Refresh page valid state from GPU written memory each frame. Turning it off can break coherency. |
| `gpu.xenos.exact_write_invalidation` | `bool` | `false` | requires restart | Invalidate only the pages a CPU write touches, which gives fewer texture reloads and uploads but more write faults. When off, a write invalidates the pages around it too, within a block of 64 pages, up to the nearest page the GPU wrote or the nearest loaded texture of 16 pages or more. |
| `gpu.xenos.occlusion_query_enable` | `bool` | `true` |  | Handle occlusion queries on the host. |
| `gpu.xenos.native_2x_msaa` | `bool` | `true` |  | Use native 2x MSAA. |
| `gpu.xenos.vertex_math` | `string` | `"fast"` | requires restart | How vertex shaders calculate sums, products, compares, reciprocals, square roots, logarithms and powers of two, `fast` or `exact`. With `fast`, the float math of the host GPU sets the rounding. With `exact`, sums, products and compares match the console, and the shaders have many more instructions. Applies to Direct3D 12 and Vulkan. |
| `gpu.xenos.pixel_math` | `string` | `"fast"` | requires restart | How pixel shaders calculate sums, products, compares, reciprocals, square roots, logarithms and powers of two, `fast` or `exact`. With `fast`, the float math of the host GPU sets the rounding. With `exact`, sums, products and compares match the console, and the shaders have many more instructions. Applies to Direct3D 12 and Vulkan. |
| `gpu.xenos.texture_fetch` | `string` | `"fast"` | requires restart | How shaders place the coordinates of a texture fetch and round its result, and how DXT1, DXT2_3, DXT4_5, DXN and DXT5A textures are decoded, `fast` or `exact`. With `fast`, the GPU of the host does this at its own precision. With `exact`, the results follow the console, and each fetch has more instructions. Signed or gamma textures of these formats, and those with a width or height that is not a multiple of 4, are decoded as on the console with either value. When a shader calls `getWeights` on a texture, its fetches of that texture use the console coordinates with either value. Applies to Direct3D 12 and Vulkan. |
| `gpu.xenos.depth_float24_round` | `bool` | `false` |  | Round float24 depth values. |
| `gpu.xenos.depth_float24_convert_in_pixel_shader` | `bool` | `false` |  | Convert float24 depth in the pixel shader. |
| `gpu.xenos.depth_transfer_not_equal_test` | `bool` | `true` |  | Use the not equal test for depth transfer. |
| `gpu.xenos.gamma_render_target_as_unorm16` | `bool` | `true` |  | Use R16G16B16A16_UNORM for gamma render targets. |
| `gpu.xenos.snorm16_render_target_full_range` | `bool` | `true` |  | Use the full range for SNORM16 render targets. |
| `gpu.xenos.direct_host_resolve` | `bool` | `true` |  | Resolve from host render targets to shared memory when possible. |
| `gpu.xenos.texture_3d_to_2d` | `bool` | `true` |  | Sample 3D textures as 2D textures. |
| `gpu.xenos.draw_resolution_scaled_texture_offsets` | `bool` | `true` | requires restart | With draw resolution scaling, fetches of a texture loaded from resolution scaled resolves take their instruction offsets (`OffsetX`, `OffsetY`) in host texels, and `getWeights` returns the weights between host texels. Blur and shadow filters then sample neighboring host texels. When off, both are in guest texels. Applies to Direct3D 12 and Vulkan. |

### gpu.xd3d {#gpu-xd3d}

The [XD3D renderer](../devices/xd3d.md). It uses the settings `gpu.d3d12.adapter`, `gpu.d3d12.debug`, `gpu.vulkan.device` and `gpu.vulkan.validation` too.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.xd3d.host_api` | `string` | `"any"` | init only | Host graphics API of the XD3D renderer, which is `any`, `d3d12` or `vulkan`. `any` is Direct3D 12 on Windows and Vulkan on other systems. |
| `gpu.xd3d.command_thread` | `string` | `"auto"` | init only | Use of a second thread for the graphics API calls of the XD3D renderer, which is `auto`, `on` or `off`. With `auto`, the renderer uses the thread when the system has more than six logical processors. |
| `gpu.xd3d.render_size` | `string` | `"title"` |  | Size at which the XD3D renderer draws a frame, which is `title`, `auto` or a size such as `1920x1080`. `title` is the frame size of the game, and `auto` is the size of the image in the window. `gpu.resolution_scale_x` and `gpu.resolution_scale_y` multiply the size. |
| `gpu.xd3d.present_aspect_ratio` | `string` | `""` |  | Aspect ratio of the image, such as `16:9`. When empty, it is the aspect ratio of the video mode. With `auto`, it is the aspect ratio of the window. With `stretch`, the image fills the window. |

### gpu.vulkan

The Vulkan graphics module. On macOS, `gpu.vulkan.require_geometry_shader` and `gpu.vulkan.require_fill_mode_non_solid` are `false` by default.

#### Vulkan Device and Presentation

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.device` | `i32` | `-1` | init only | Physical device index. When -1, the module chooses the device. -1 to 15. |
| `gpu.vulkan.prefer_geometry_shader` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support geometryShader. |
| `gpu.vulkan.prefer_fragment_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support fragmentStoresAndAtomics. |
| `gpu.vulkan.prefer_vertex_pipeline_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support vertexPipelineStoresAndAtomics. |
| `gpu.vulkan.prefer_fill_mode_non_solid` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support fillModeNonSolid. |
| `gpu.vulkan.require_geometry_shader` | `bool` | `true` | init only | Require geometryShader support. Turn it off to allow the fallback primitive emulation paths. |
| `gpu.vulkan.require_fill_mode_non_solid` | `bool` | `true` | init only | Require fillModeNonSolid support. Turn it off to fall back to solid fill for line and point polygon modes. |
| `gpu.vulkan.allow_present_mode_immediate` | `bool` | `true` |  | Allow the immediate present mode, which does not wait for vsync and can tear. With `gpu.vsync` on, it is used when mailbox is unavailable. Turn off this setting and `gpu.vulkan.allow_present_mode_mailbox` to present with FIFO. |
| `gpu.vulkan.allow_present_mode_mailbox` | `bool` | `true` |  | Allow the mailbox present mode, which gives triple buffering. |
| `gpu.vulkan.allow_present_mode_fifo_relaxed` | `bool` | `true` |  | Allow the FIFO relaxed present mode. |
| `gpu.vulkan.pipeline_creation_threads` | `i32` | `-1` | requires restart | Pipeline creation threads. When -1, the module chooses the count. -1 to 32. |

#### Vulkan Readback

See [Readback Settings](#readback-settings) for how these settings work together with the `gpu.xenos` settings.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.readback_resolve` | `bool` | `false` |  | When true, the module copies render to texture results back to guest memory as `fast` does for `gpu.xenos.readback_resolve`. See [Readback Settings](#readback-settings). |
| `gpu.vulkan.readback_memexport` | `bool` | `false` |  | Copies data that shaders write with memory export back to guest memory. See [Readback Settings](#readback-settings). |

#### Vulkan Switches

These settings are for compatibility and debugging. Leave them at the default unless you test a rendering fault in a game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.vulkan.submit_on_primary_buffer_end` | `bool` | `true` |  | Submit the command buffer when a PM4 primary buffer ends. |
| `gpu.vulkan.dynamic_rendering` | `bool` | `true` |  | Use VK_KHR_dynamic_rendering when supported. |
| `gpu.vulkan.tessellation_wireframe` | `bool` | `false` |  | Render tessellation as wireframe. |
| `gpu.vulkan.force_expand_point_sprites_in_vs` | `bool` | `false` | init only | Expand point sprites in the vertex shader even when geometry shaders are available. |
| `gpu.vulkan.force_expand_rectangle_lists_in_vs` | `bool` | `false` | init only | Expand rectangle lists in the vertex shader even when geometry shaders are available. |
| `gpu.vulkan.render_target_emulation` | `string` | `""` | init only | How render targets are emulated, not a folder. `fsi` uses fragment shader interlock, and `fbo` uses framebuffer objects. When empty, or when the device does not support `fsi`, the module uses framebuffer objects. Any other value is refused. |
| `gpu.vulkan.sparse_shared_memory` | `bool` | `true` | requires restart | Use sparse shared memory. |
| `gpu.vulkan.log_debug_messages` | `bool` | `true` |  | Log Vulkan debug messages. |
| `gpu.vulkan.render_pass_clear` | `bool` | `true` |  | Clear the render pass during presentation. |
| `gpu.vulkan.validation` | `bool` | `false` | init only | Enable the Vulkan validation layers. |

### gpu.d3d12

The Direct3D 12 graphics module, on Windows only.

#### Direct3D 12 Adapter and Presentation

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.adapter` | `i32` | `-1` | init only | Adapter index. When -1, the module uses the first hardware adapter. When -2, it uses WARP. -2 to 15. |
| `gpu.d3d12.allow_tearing` | `bool` | `true` |  | Allow variable refresh rate and tearing. |
| `gpu.d3d12.queue_priority` | `i32` | `1` |  | Graphics queue priority. 0 is normal, 1 is high and 2 is realtime. |
| `gpu.d3d12.pipeline_creation_threads` | `i32` | `-1` | requires restart | Pipeline creation threads. When -1, the module chooses the count. -1 to 32. |

#### Direct3D 12 Readback

See [Readback Settings](#readback-settings) for how these settings work together with the `gpu.xenos` settings.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.readback_resolve` | `bool` | `false` |  | When true, the module copies render to texture results back to guest memory as `fast` does for `gpu.xenos.readback_resolve`. See [Readback Settings](#readback-settings). |
| `gpu.d3d12.readback_memexport` | `bool` | `false` |  | Copies data that shaders write with memory export back to guest memory. See [Readback Settings](#readback-settings). |

#### Direct3D 12 Switches

These settings are for compatibility and debugging. Leave them at the default unless you test a rendering fault in a game.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `gpu.d3d12.debug_markers` | `bool` | `false` |  | Debug markers for PIX and RenderDoc. Each draw has a marker with its primitive type, vertex count, index source and shader hashes, and each resolve has a marker. Turns on when RenderDoc is detected. |
| `gpu.d3d12.bindless` | `bool` | `true` | requires restart | Use bindless resources where available. |
| `gpu.d3d12.submit_on_primary_buffer_end` | `bool` | `true` |  | Submit the command list when a PM4 primary buffer ends. |
| `gpu.d3d12.dxbc_disasm` | `bool` | `false` |  | Dump the DXBC disassembly of shaders. |
| `gpu.d3d12.dxbc_disasm_dxilconv` | `bool` | `false` |  | Dump the disassembly of the DXIL conversion. |
| `gpu.d3d12.tessellation_wireframe` | `bool` | `false` |  | Render tessellation as wireframe. |
| `gpu.d3d12.native_stencil_value_output` | `bool` | `true` |  | Use native stencil value output. |
| `gpu.d3d12.use_fuzzy_alpha_epsilon` | `bool` | `false` |  | Compare alpha test values approximately, which prevents flickering on NVIDIA graphics cards. |
| `gpu.d3d12.dxbc_switch` | `bool` | `true` |  | Use switch statements in DXBC. |
| `gpu.d3d12.dxbc_source_map` | `bool` | `false` |  | Generate source maps for DXBC. |
| `gpu.d3d12.native_stencil_value_output_intel` | `bool` | `false` |  | Use native stencil value output on Intel graphics. |
| `gpu.d3d12.render_target_path` | `string` | `""` | init only | How render targets are emulated, not a folder. `rtv` uses render target views and `rov` uses rasterizer ordered views. When empty, the module uses rasterizer ordered views on an Intel adapter that supports them, and render target views on any other adapter. If the adapter does not support rasterizer ordered views, the module uses render target views with every value. Any other value is refused. |
| `gpu.d3d12.tiled_shared_memory` | `bool` | `true` | requires restart | Use tiled shared memory. |
| `gpu.d3d12.debug` | `bool` | `false` | init only | Enable the Direct3D 12 and DXGI debug layer. |
| `gpu.d3d12.break_on_error` | `bool` | `false` |  | Break into the debugger on a Direct3D 12 validation error. |
| `gpu.d3d12.break_on_warning` | `bool` | `false` |  | Break into the debugger on a Direct3D 12 validation warning. |

### Readback Settings

Two features copy GPU results back to guest memory. Each has a setting for every host API and a setting for a single one. In most cases, use the `gpu.xenos` setting and do not set the others.

| Feature | Setting for every host API | Setting for one host API | Setting that applies |
|---|---|---|---|
| Render to texture results | `gpu.xenos.readback_resolve` (`none`, `fast`, `some` or `full`) | `gpu.d3d12.readback_resolve` and `gpu.vulkan.readback_resolve`, where true means `fast` | `gpu.xenos.readback_resolve` when you set it, even to `none`. Otherwise, the setting for the host API in use. |
| Memory export data | `gpu.xenos.readback_memexport` | `gpu.d3d12.readback_memexport` and `gpu.vulkan.readback_memexport` | The setting for the host API in use when you set it. Otherwise, `gpu.xenos.readback_memexport`. |

### runtime

Memory and threads of the game. See [Guest Memory](../runtime/memory.md) and [Kernel Services](../runtime/kernel.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `runtime.shim_heap_segment_mb` | `u32` | `256` | locked in game | Size in MiB of the first segment of the heap that the [shims](../runtime/shims.md) allocate from. 4 to 2048. |
| `runtime.title_memory_mb` | `u32` | `480` | locked in game | Title memory cap in MiB. When 0, there is no cap. 0 to 512. |
| `runtime.writable_code_segments` | `bool` | `false` | locked in game | Load code and read only data as writable memory. |
| `runtime.protect_null_page` | `bool` | `true` | locked in game | Any access to the first 64 KiB of guest memory faults, which catches null pointers. |
| `runtime.protect_on_release` | `bool` | `false` | locked in game | Released memory faults on access. |
| `runtime.scribble_heap` | `bool` | `false` | locked in game | Fill new heap memory with a pattern. |
| `runtime.ignore_thread_priorities` | `bool` | `true` |  | Ignore the priorities that guest threads set. |
| `runtime.ignore_thread_affinities` | `bool` | `true` |  | Ignore the affinities that guest threads set. |
| `runtime.ffmpeg_verbose` | `bool` | `false` |  | Log FFmpeg messages during XMA decoding. |
| `runtime.terminate_timeout_ms` | `u32` | `2000` |  | How long the unload of a game waits for guest threads, in ms. 0 to 60000. |

### kernel

System configuration that the game reads. See [Kernel Services](../runtime/kernel.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `kernel.headless` | `bool` | `false` |  | System dialogs return immediately without showing. |
| `kernel.user_language` | `u32` | `1` | locked in game | Language that the game reads, as an XLanguage ID. When 0, the game reads the language of the host. |
| `kernel.user_country` | `u32` | `103` | locked in game | Country code that the game reads from the console configuration. |
| `kernel.license_mask` | `u32` | `0` | locked in game | The license bits that `XamContentGetLicenseMask` returns to the game, combined with OR. |
| `kernel.command_line` | `string` | `""` | locked in game | Command line arguments that the game sees after `default.xex`. |
| `kernel.debug_text_encoding` | `string` | `"utf8"` |  | Encoding of the narrow [debug text of the title](../runtime/kernel.md#debug-text-of-the-title), `utf8` or `shift_jis`. |

### title

Files of the game. [Title](../reference/glossary.md#title) is the Xbox 360 term for a game. See [Game Files](../filesystem/filesystem.md#game-folders).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `title.game_root` | `path` | `""` | locked in game | Game files as a folder, an STFS or SVOD package or a GDFX disc image, mounted as `game:`. A folder is read only unless `title.game_writable` is set. |
| `title.game_vfs_overlay` | `path` | `""` | locked in game | Host folder, package or disc image laid over `game:` as a VFS overlay. Its files win over the game source. When empty, there is no VFS overlay. |
| `title.game_vfs_write_overlay` | `path` | `""` | locked in game | Host folder that keeps the writes to a package or disc image `game:`. When empty, the writes go to a scratch folder that is emptied at exit. |
| `title.game_writable` | `bool` | `false` | locked in game | Let a folder `game:` take writes in place instead of being read only. |
| `title.update_root` | `path` | `""` | locked in game | Folder, package or disc image mounted as `update:`. When empty, there is no `update:` mount. The title update patch of the executable is read beside the executable, not from this mount (see [Load](../runtime/index.md#load)). |
| `title.metadata_root` | `path` | `""` | locked in game | Achievement icons and other metadata. When empty, the runtime searches near `title.game_root`. |
| `title.entry` | `string` | `"default.xex"` | locked in game | Executable under `game:` that `TitleRuntime::Load` loads. When empty, `Load` loads no executable. |
| `title.imports` | `string` | `""` | locked in game | Files under `game:` the executable may import from, separated by `\|`. |

### ui

Window and video mode. The video mode is the display mode that the console reports to the game. See [UI](../devices/ui.md).

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.driver` | `string` | `""` | requires restart | UI modules to try, as module names separated by commas, such as `rexui-sdl3`. The program uses the first one that starts. When the value is empty, it tries the UI modules in `SUPPORTED_DRIVERS` of its [module list](../reference/cmake.md#module-list) in order. With `none`, the program runs without a window. |
| `ui.window_title` | `string` | `""` |  | Window title. When empty, the program sets the title, by default to its name and the build label. |
| `ui.window_width` | `i32` | `0` |  | Window width. It applies only when `ui.window_height` is above 0 too. Otherwise, the window has the size of `ui.resolution`, or of the video mode when that is empty. 0 to 16384. |
| `ui.window_height` | `i32` | `0` |  | Window height. It applies only when `ui.window_width` is above 0 too. Otherwise, the window has the size of `ui.resolution`, or of the video mode when that is empty. 0 to 16384. |
| `ui.fullscreen` | `bool` | `true` |  | Show the window in fullscreen. |
| `ui.fullscreen_exclusive` | `bool` | `false` |  | Exclusive instead of borderless fullscreen. |
| `ui.monitor` | `i32` | `0` |  | Number of the display that the window opens on, counted from 1. When 0, the system chooses the display. 0 to 16. |
| `ui.min_width` | `i32` | `0` |  | Smallest window width. 0 to 16384. |
| `ui.min_height` | `i32` | `0` |  | Smallest window height. 0 to 16384. |
| `ui.aspect_ratio` | `string` | `"stretch"` |  | Shape that the window keeps when resized. `stretch` keeps no fixed shape, and the other values are the ratios `4:3`, `5:4`, `3:2`, `16:10`, `16:9`, `21:9` or `32:9`. |
| `ui.resolution` | `string` | `""` |  | One value for both the window size and the video mode. A preset such as `720p`, `1080p` or `4k`, or `WxH` such as `1920x1080`. The window uses it only while `ui.window_width` or `ui.window_height` is 0. The video mode uses it only while neither `ui.video_mode_width` nor `ui.video_mode_height` is set. When empty, the `ui.window_*` and `ui.video_mode_*` settings apply. |
| `ui.video_mode_width` | `i32` | `1280` | requires restart | Width of the video mode that the console reports to the game. When neither the width nor the height is set, the video mode has the size of `ui.resolution`, or of the window settings when that is empty. 640 to 4095. |
| `ui.video_mode_height` | `i32` | `720` | requires restart | Height of the video mode that the console reports to the game. When neither the width nor the height is set, the video mode has the size of `ui.resolution`, or of the window settings when that is empty. 480 to 4095. |
| `ui.video_mode_refresh_rate` | `f64` | `60.0` | requires restart | Refresh rate of the video mode that the console reports to the game. 24.0 to 240.0. |
| `ui.cursor_hide_delay` | `f64` | `0.0` |  | Seconds before an idle cursor hides. When 0, the cursor never hides. 0.0 to 3600.0. |

### ui.bind

Keys that open and close the overlays. Each value is a key or a key combination such as `Ctrl+K`. An empty value removes the key. If your program adds an overlay with a default key, the overlay has a setting in this scope too.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.bind.debug` | `string` | `"F3"` |  | Toggles the debug overlay. |
| `ui.bind.console` | `string` | `"Backtick"` |  | Toggles the console overlay. |
| `ui.bind.settings` | `string` | `"F4"` |  | Toggles the settings overlay. |
| `ui.bind.achievements` | `string` | `"F7"` |  | Toggles the achievements overlay. |

### ui.sdl

The SDL3 UI module, `rexui-sdl3`.

| Name | Type | Default | Restriction | Meaning |
|---|---|---|---|---|
| `ui.sdl.video_driver` | `string` | `""` | init only | SDL video driver. When empty, SDL chooses its default. With `dummy`, the program runs with no display. |

## Console Commands

Enter these commands in the [console overlay](#console-overlay). `console.echo` and `console.find` write their output to the log, which the console shows.

| Command | Purpose |
|---|---|
| `help` | Lists every setting and command with its help text and the value of each setting. |
| `clear` | Clears the output of the console. |
| `console.echo` | Writes its arguments to the log. |
| `console.find` | Lists the names of the settings and commands that contain a text, as in `console.find vsync`. |

## Renamed and Removed Settings

Earlier versions of the SDK used other names for many settings. Use this section to update an older config file or command line.

### Command Line Options

These older options work on the command line and need a value, as in `--game_data_root=path`:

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

The older option `--modules` has no effect and logs a warning. Select modules with the settings `gpu.driver`, `apu.driver`, `hid.drivers` and `ui.driver`.

### Renamed Settings {#old-names}

You can use the old names in the config file, on the command line and in the console. The program logs a warning with the new name when it finds an old name in the config file or on the command line.

To remove the warnings, use **Save to config**, which replaces the old names in the file with the new names, or rename the keys yourself. The old names of a module that is not loaded stay in the file, such as `gpu.vulkan.render_target_path` in a program that runs with Direct3D 12. If the file has an entry under both names, the program uses the value under the new name.

These names are from version 0.16.1. Their environment variables work too, such as `REX_HID_MNK_MODE`, and the program logs the same warning for them.

| Old name | New name |
|---|---|
| `app.single_instance` | `app.instance_lock` |
| `apu.center` | `apu.center_gain` |
| `apu.lfe` | `apu.lfe_gain` |
| `apu.peak_limit` | `apu.peak_mute_threshold` |
| `apu.surround` | `apu.surround_gain` |
| `clock.no_scaling` | `clock.time_scaling`, with the opposite value |
| `gpu.anisotropic_override` | `gpu.anisotropy`, with a converted value |
| `gpu.vulkan.async_skip_incomplete_frames` | `gpu.xenos.async_skip_incomplete_frames` |
| `gpu.vulkan.force_convert_quad_lists_to_triangle_lists` | `gpu.xenos.force_convert_quad_lists_to_triangle_lists` |
| `gpu.vulkan.render_target_path` | `gpu.vulkan.render_target_emulation` |
| `gpu.xenos.dump_shaders` | `gpu.xenos.shader_dump_path` |
| `gpu.xenos.texture_cache_memory_limit_hard` | `gpu.xenos.texture_cache_hard_limit_mb` |
| `gpu.xenos.texture_cache_memory_limit_render_to_texture` | `gpu.xenos.texture_cache_render_to_texture_limit_mb` |
| `gpu.xenos.texture_cache_memory_limit_soft` | `gpu.xenos.texture_cache_soft_limit_mb` |
| `gpu.xenos.texture_cache_memory_limit_soft_lifetime` | `gpu.xenos.texture_cache_soft_limit_lifetime_seconds` |
| `hid.mnk_mode` | `hid.keyboard_as_pad` |
| `hid.mnk_mouse` | `hid.mouse_as_right_stick` |
| `hid.mnk_passthrough` | `hid.keystroke_passthrough` |
| `hid.mnk_sensitivity` | `hid.mouse_sensitivity` |
| `hid.shared_pads` | `hid.all_pads_as_user_0` |
| `log.folder_budget` | `log.max_old_log_bytes` |
| `runtime.heap_size_mb` | `runtime.shim_heap_segment_mb` |
| `runtime.protect_zero` | `runtime.protect_null_page` |
| `ui.cursor_timeout` | `ui.cursor_hide_delay` |
| `ui.title` | `ui.window_title` |

The program inverts the value of `clock.no_scaling` and converts the value of `gpu.anisotropic_override`:

| `gpu.anisotropic_override` | `gpu.anisotropy` |
|---|---|
| `-1` | `0` |
| `0`, `1` | `1` |
| `2` | `2` |
| `3` | `4` |
| `4` | `8` |
| `5` | `16` |

These names are older:

| Old name | New name |
|---|---|
| `xenos.readback_resolve` | `gpu.xenos.readback_resolve` |
| `xenos.readback_memexport` | `gpu.xenos.readback_memexport` |
| `xenos.query_occlusion_fake_sample_count` | `gpu.xenos.query_occlusion_fake_sample_count` |
| `xenos.dump_shaders` | `gpu.xenos.shader_dump_path` |
| `xenos.swap_post_effect` | `gpu.xenos.swap_post_effect` |
| `xenos.store_shaders` | `gpu.xenos.store_shaders` |
| `xenos.mrt_edram_used_range_clamp_to_min` | `gpu.xenos.mrt_edram_used_range_clamp_to_min` |
| `xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend` |
| `xenos.texture_cache_memory_limit_render_to_texture` | `gpu.xenos.texture_cache_render_to_texture_limit_mb` |
| `xenos.texture_cache_memory_limit_soft` | `gpu.xenos.texture_cache_soft_limit_mb` |
| `xenos.texture_cache_memory_limit_hard` | `gpu.xenos.texture_cache_hard_limit_mb` |
| `xenos.texture_cache_memory_limit_soft_lifetime` | `gpu.xenos.texture_cache_soft_limit_lifetime_seconds` |
| `xenos.pre_mask_resolve_l2_block` | `gpu.xenos.pre_mask_resolve_l2_block` |
| `xenos.force_convert_line_loops_to_strips` | `gpu.xenos.force_convert_line_loops_to_strips` |
| `xenos.force_convert_quad_lists_to_triangle_lists` | `gpu.xenos.force_convert_quad_lists_to_triangle_lists` |
| `xenos.force_convert_triangle_fans_to_lists` | `gpu.xenos.force_convert_triangle_fans_to_lists` |
| `xenos.primitive_processor_cache_min_indices` | `gpu.xenos.primitive_processor_cache_min_indices` |
| `xenos.half_pixel_offset` | `gpu.xenos.half_pixel_offset` |
| `xenos.resolve_resolution_scale_fill_half_pixel_offset` | `gpu.xenos.resolve_resolution_scale_fill_half_pixel_offset` |
| `xenos.execute_unclipped_draw_vs_on_cpu` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu` |
| `xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` | `gpu.xenos.execute_unclipped_draw_vs_on_cpu_with_scissor` |
| `kXenosCvars.readback_resolve` | `gpu.xenos.readback_resolve`, not on the command line |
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
| `xenos.vulkan_async_skip_incomplete_frames` | `gpu.xenos.async_skip_incomplete_frames` |
| `xenos.vulkan_submit_on_primary_buffer_end` | `gpu.vulkan.submit_on_primary_buffer_end` |
| `xenos.vulkan_dynamic_rendering` | `gpu.vulkan.dynamic_rendering` |
| `xenos.vulkan_pipeline_creation_threads` | `gpu.vulkan.pipeline_creation_threads` |
| `xenos.vulkan_tessellation_wireframe` | `gpu.vulkan.tessellation_wireframe` |
| `xenos.vulkan_force_expand_point_sprites_in_vs` | `gpu.vulkan.force_expand_point_sprites_in_vs` |
| `xenos.vulkan_force_expand_rectangle_lists_in_vs` | `gpu.vulkan.force_expand_rectangle_lists_in_vs` |
| `xenos.vulkan_force_convert_quad_lists_to_triangle_lists` | `gpu.xenos.force_convert_quad_lists_to_triangle_lists` |
| `xenos.vulkan_render_target_path` | `gpu.vulkan.render_target_emulation` |
| `xenos.vulkan_sparse_shared_memory` | `gpu.vulkan.sparse_shared_memory` |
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
| `single_instance` | `app.instance_lock` |
| `audio_maxqframes` | `apu.max_queued_frames` |
| `audio_mute` | `apu.mute` |
| `ffmpeg_verbose` | `runtime.ffmpeg_verbose` |
| `clock_no_scaling` | `clock.time_scaling`, with the opposite value |
| `log_level` | `log.level` |
| `log_file` | `log.file_name` |
| `log_flush_interval` | `log.flush_interval` |
| `guide_button` | `hid.guide_button` |
| `vibration` | `hid.vibration` |
| `left_stick_deadzone_percentage` | `hid.left_stick_deadzone` |
| `right_stick_deadzone_percentage` | `hid.right_stick_deadzone` |
| `mnk_mode` | `hid.keyboard_as_pad` |
| `mnk_mouse` | `hid.mouse_as_right_stick` |
| `mnk_sensitivity` | `hid.mouse_sensitivity` |
| `mnk_passthrough` | `hid.keystroke_passthrough` |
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
| `protect_zero` | `runtime.protect_null_page` |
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

### Removed Settings {#removed-names}

The program ignores a value under one of these names and logs a warning. The [older options](#command-line-options) such as `--game_data_root` are an exception and work on the command line. See [Limits](../reference/cli.md#limits) for the options of `rexglue codegen`.

| Old name | Replacement |
|---|---|
| `max_file_size_bytes` | `rexglue codegen` option `--max-file-size-bytes` |
| `max_discovery_iterations` | `rexglue codegen` option `--max-discovery-iterations` |
| `max_vtable_iterations` | `rexglue codegen` option `--max-vtable-iterations` |
| `max_resolve_iterations` | `rexglue codegen` option `--max-resolve-iterations` |
| `max_eh_states` | `rexglue codegen` option `--max-eh-states` |
| `max_eh_try_blocks` | `rexglue codegen` option `--max-eh-try-blocks` |
| `max_eh_ip_map_entries` | `rexglue codegen` option `--max-eh-ip-map-entries` |
| `max_seh_scope_entries` | `rexglue codegen` option `--max-seh-scope-entries` |
| `backward_scan_limit` | `rexglue codegen` option `--backward-scan-limit` |
| `max_jump_table_entries` | `rexglue codegen` option `--max-jump-table-entries` |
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
| `xenos.present_from_non_ui_thread` | None. Presentation no longer depends on a setting. |
| `gpu.vulkan.cube_map_edge_filtering_off` | None. A cube map filter never crosses the edges of a face. |
| `xenos.vulkan_cube_map_edge_filtering_off` | None. A cube map filter never crosses the edges of a face. |
| `gpu.xenos.allow_invalid_fetch_constants` | None. A fetch reads its fetch constant whatever the type of the constant. |
| `xenos.allow_invalid_fetch_constants` | None. A fetch reads its fetch constant whatever the type of the constant. |

The following settings have no replacement:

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

In earlier versions, `log.file` was the path of the log file. It is now a `bool` that turns the log file on. If an older config file contains a path, the program sets `log.file` to `true` and `log.file_name` to the file name, and logs a warning. If the path contains a folder, the program sets `app.log_root` to it. An empty value changes nothing.
