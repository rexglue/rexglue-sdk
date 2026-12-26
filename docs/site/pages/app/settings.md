# Settings

A setting is a named, typed value such as `gpu.vsync` or `app.log_root`. Every setting lives in the settings registry, `rex::SettingsRegistry`, which `REX_SETTINGS()` returns. The command line, the config file, the environment, the console overlay and your code all write to the registry. This page explains how settings are declared, which source wins when several set the same setting, and when a setting can change. See [Settings Reference](../reference/cvars.md) for every name.

## Declaring Settings

A settings class is a class that derives from `rex::SettingOwner` and declares each setting as a member with `REX_SETTING`. The class passes a scope to `SettingOwner`, and the full name of a setting is the scope, a dot and the member name. The class below declares `mixer.mute`, `mixer.volume` and `mixer.quality`:

```cpp
class MixerSettings : public rex::SettingOwner {
 public:
  MixerSettings() : SettingOwner("mixer") {}

  REX_SETTING(bool, mute, false, "Silence all output");
  REX_SETTING(f64, volume, 1.0, "Output volume", rex::Range{0.0, 1.0});
  REX_SETTING(std::string, quality, "high", "Resampler quality", rex::Allowed("low", "high"), rex::kRequiresRestart);
};
```

`REX_SETTING` is in `rex/setting.h`. `f64` is the SDK alias for `double` from `rex/types.h`, which needs no `rex::` prefix. The arguments of `REX_SETTING` are the type, the member name, the default, the help text and any traits. A setting has the type `bool`, `i32`, `i64`, `u32`, `u64`, `f64`, `std::string` or `std::filesystem::path`.

A setting exists in the registry only while its class is registered. Register your settings classes in `App::OnConfigure`, which runs before the command line and the config file are read:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  return settings.Register(mixer_);
}
```

`SettingsRegistry::Register` fails when one of its full names is registered or is an [old name](#old-names). Destroying a settings class removes its settings from the registry.

A path setting can refer to another setting by its name in braces, such as `{app.root}`. `Get()` replaces the reference with the current value of that setting. For example, `app.log_root` defaults to `{app.root}/logs`, and a user who changes `app.root` moves the log folder with it. When a name in braces is not a setting, `Get()` stops there. That name and every reference after it stay as written. `{app.root}` is the exception. In a program with no `App`, where no `app.root` setting exists, `Get()` replaces it with the [app folder](../filesystem/folders-and-storage.md#app-folder) of the program.

### Traits

A trait after the help text in `REX_SETTING` limits the values or changes when and where the setting applies. The examples are SDK settings.

| Trait | Effect | Example |
|---|---|---|
| `Range{min, max}` | Refuses a number outside the range. | `apu.gain` has `Range{0.0, 4.0}`, so `gain = 40` under `[apu]` in the config file logs a warning with the file name and the reason, and the gain keeps its default. |
| `Allowed(...)` | Accepts only the listed values. Each entry is compared as the type of the setting, so `"2"` and `"02"` are the same integer. | `log.level` accepts the level names from `trace` to `off`, so `warning` is refused. |
| `kRequiresRestart` | Applies a change at the next start of the program. | `gpu.resolution_scale_x` can be changed in the settings overlay, and the new scale applies after a restart. |
| `kInitOnly` | Refuses writes once the systems have started. | `apu.force_stereo` sets the channels of the audio device, which opens during startup. |
| `kLockedInGame` | Refuses writes while a game runs. | `kernel.user_language` and `runtime.title_memory_mb` are read when the game loads. |
| `kNoSave` | Excludes the value from the config file. | `app.name` is set by the `App` constructor on every start. |
| `kDebugOnly` | Hides the setting from the settings overlay outside Debug builds. | `perf.counters_csv`, a switch for measuring the SDK. |
| `kKeyChord` | Makes the settings overlay capture the value from the keyboard. | `ui.bind.console` is the key that opens the console overlay, `Backtick` by default. |

See [When a Setting Can Change](#when-a-setting-can-change) for the exact points where `kRequiresRestart`, `kInitOnly` and `kLockedInGame` take effect.

## Layers

A layer is the rank of the source that wrote a value. A write replaces the value only when it comes from the same layer or a higher one. The table lists the layers from lowest to highest.

| Layer | `SettingLayer` | Source |
|---|---|---|
| default | `kDefault` | The default declared in `REX_SETTING`. |
| title | `kTitle` | Your code while no game runs, for your own defaults. An app with no game uses this layer too. |
| file | `kFile` | The config file. |
| environment | `kEnvironment` | A `REX_` environment variable. |
| command line | `kCommandLine` | A `--scope.name` option. |
| runtime | `kRuntime` | The console overlay, the settings overlay, and your code while a game runs. |
| lock | `kLock` | A value locked by your code. No later write replaces it. |

The order lets your program change a default and leaves the final choice to the user. A value that your code sets in `OnConfigure` ranks below the config file, the environment and the command line. A change in an overlay while the program runs ranks above all three. For example, a program that sets `ui.video_mode_width` to 1920 in `OnConfigure` starts at 1920, and with `--ui.video_mode_width=1280` on the command line it starts at 1280.

A write that loses to a higher layer has one of two results:

- From the config file, the environment or the command line, the value is skipped without an error.
- From your code, the call returns an error. An example is a `Set()` in `OnInit` on a setting that the user gave on the command line.

A [reload](app-lifecycle.md#reload) keeps the values of the user, so a write to a setting in `OnConfigure` can lose to a higher layer in the second run. Write a default through the registry that `OnConfigure` receives, as in `settings.SetText(rex::SettingLayer::kTitle, "log.level", "debug")`. That call skips the value without an error when a higher layer holds the setting.

## Reading and Writing

A `Setting` member has these calls:

- `Get()` returns the value.
- `Set(value)` writes at the runtime layer while a game runs, and at the title layer at any other time, including in an app that never launches a game. It returns an error when the setting is [frozen](#when-a-setting-can-change) or locked, when a higher layer holds the value, or when the value is refused.
- `Set(layer, value)` writes at the layer you pass, with the same refusals as `Set(value)`. For example, `count.Set(rex::SettingLayer::kRuntime, 7)` replaces a value that the config file gave.
- `Lock(value)` writes at the lock layer. It returns an error when the setting is frozen or locked, or when the value is refused.
- `Reset()` returns the setting and its layer to the default, whichever layer below the lock layer held the value. It returns an error when the setting is frozen or locked.

`SettingsRegistry::SetText(name, text)` writes a setting by name from text at the runtime layer. An overload takes the layer to write at. See `SettingsRegistry` and `Setting` in the API reference for the calls that find, list, load and save settings.

### Locking a Value

Use `Lock()` for a value that your program depends on and that the user must not change. Call it in `OnConfigure`, which runs before the config file and the command line are read. The config file, the environment and the command line then skip the setting, and a later `Set()` or a write from an overlay returns an error. For example, a program that renders correctly only at 1280 by 720 locks the video mode.

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  auto& ui = GetUI().GetSettings();
  REX_TRY_VOID(ui.video_mode_width.Lock(1280));
  REX_TRY_VOID(ui.video_mode_height.Lock(720));
  return settings.Register(mixer_);
}
```

### Change Callbacks

Code that keeps its own copy of a value, instead of calling `Get()` on each use, needs to know when the value changes. The logger, for example, applies a new `log.level` to its output, and the UI resizes the window when `ui.window_width` changes.

Two calls register a change function on a setting.

| Call | Calls the function |
|---|---|
| `Bind(fn)` | Once with the current value before `Bind` returns, then after each change. Use it when the code needs the value from the start. |
| `OnChange(fn)` | After each change only. |

A change function follows these rules:

- It runs on the thread that wrote the setting, before that write returns. That can be the thread of the console overlay or the settings overlay. To do work on another thread, post it there. `RunSynchronous` called from a change function returns false and runs nothing.
- It must not wait for another thread. That thread can be inside a write to a setting the function watches.
- It may write settings. Those writes store immediately, and their change functions run after the current function returns.
- The functions of one setting run in the order they were added, and one function never runs on two threads at the same time.
- No change is missed between the registration and the first call.

If change functions write each other's settings in a cycle, the SDK stops the cycle after 16 calls of one function from a single write and logs an error with the setting names.

To watch several settings with one function, use `rex::Bind(fn, a, b)`. The function receives the current value of each setting, in the order given. A second form takes a `std::span` of settings and passes the values as a `std::span`.

To change several settings and get one call per function, create a `rex::SettingsBatch` before the writes. Each write stores immediately, and the change functions run once when the batch is destroyed. A batch inside another batch joins the outer one.

```cpp
rex::Result<void> Mixer::ApplyPreset(MixerSettings& settings) {
  rex::SettingsBatch batch;
  REX_TRY_VOID(settings.volume.Set(0.5));
  REX_TRY_VOID(settings.mute.Set(false));
  return rex::Ok();
}  // The change functions run here, once each.
```

`Bind` and `OnChange` return a `rex::ScopeGuard` from `rex/utility.h`. A `ScopeGuard` holds one function and runs it once, when the guard is destroyed, reset or assigned over. Here the function removes the callback, so the callback stays registered exactly as long as you keep the guard. Store it as a member of the object that the callback uses, so the callback stops before the object is destroyed:

```cpp
class Mixer {
 public:
  explicit Mixer(MixerSettings& settings)
      : volume_watch_(settings.volume.Bind([this](const f64& volume) { SetGain(volume); })) {}

 private:
  void SetGain(f64 volume);

  rex::ScopeGuard volume_watch_;
};
```

Other SDK calls that register something until you release it, such as `Logger::AddSink`, return a `ScopeGuard` the same way.

## Sources and Precedence

Each source writes at its own [layer](#layers), so the order in which `App::Init` reads the sources does not affect which value wins.

### Startup Order

`App::Init` applies the sources in this order:

```mermaid
sequenceDiagram
    participant A as App::Init
    participant S as Registry
    participant M as Modules
    A->>M: Load and connect
    M->>S: Register settings classes
    A->>S: OnConfigure, title layer
    A->>S: Command line
    A->>S: Config file
    A->>S: Environment
    A->>A: Open the log
    A->>M: Load drivers, init
    M->>S: Register driver settings
    A->>S: Freeze startup settings
    A->>A: OnInit
    A->>S: Report unknown names
```

The app reads `app.config_file` before it applies the environment, so `REX_APP_CONFIG_FILE` does not select the config file. Set that path on the command line or in `OnConfigure`.

A program with no `App` registers its settings classes with `REX_SETTINGS()` and calls `SettingsRegistry::Load` itself. `Load` writes at the runtime layer unless you pass another layer.

### Command Line

| Form | Meaning |
|---|---|
| `--scope.name=value` | Sets the value. |
| `--scope.name value` | Sets the value when the next token does not start with two hyphens. |
| `--scope.name` | Sets a bool to `true`. |
| `--no-scope.name` | Sets a bool to `false`. |

Put positional arguments before the options, or write each option as `--name=value`, because a positional argument after `--scope.name` is read as its value.

Nine older options without a scope are accepted. Eight of them, such as `--game_data_root` and `--config_file`, each set one setting. `--modules` sets no setting and logs a warning. An older option given without a value logs an "unknown option" warning and is skipped. See [Command Line Options](../reference/cvars.md#command-line-options) for the list.

An action that your program declares in `GetActions`, such as `--version`, is not a setting. The app passes it to `OnAction`. A tool action declared with `REX_CLI_TOOL_ACTION` goes to `OnToolAction` instead. See [Tool Runs](app-lifecycle.md#tool-runs).

### Config File

Every app reads the TOML file at `app.config_file`, `{app.root}/{app.name}.toml` by default.

- `--config_file` or `--app.config_file` replaces the path.
- An empty path reads no file.
- A missing file is not an error.
- A file that fails to parse logs a warning with the line and column, and the app starts without it.

```toml
[gpu]
vsync = false
resolution_scale_x = 2
```

- The flat form `"gpu.vsync" = false` is the same.
- The table `[gpu.xenos]` holds the `gpu.xenos` settings.
- An array is an error.
- A date, time or date time value is ignored with a notice.
- `app.config_file` in the file is ignored with a notice, because the file is chosen by then.

### Environment

A setting reads the variable `REX_` followed by its full name in capitals, with each dot turned into an underscore. For example, `app.log_root` reads `REX_APP_LOG_ROOT`.

### Console Overlay

The console overlay is the in app console that opens with `ui.bind.console`. It reads and writes settings by name:

| Input | Effect |
|---|---|
| `help` | Lists every setting and command with its value and help text. |
| `gpu.vsync` | Prints the value. |
| `gpu.vsync false` | Sets the value at the runtime layer. |
| `console.find vsync` | Lists the setting and command names that contain the text. |
| `clear` | Empties the output. |

## When a Setting Can Change

Three traits limit when a write takes effect. A setting with none of them accepts writes at any time. The [Settings Reference](../reference/cvars.md) shows the trait in its Restriction column.

| Trait | Restriction column | Rule |
|---|---|---|
| `kInitOnly` | init only | Frozen once the systems have started, immediately before `OnInit`. Set it in the config file, the environment, the command line or `OnConfigure`. |
| `kLockedInGame` | locked in game | Frozen when `TitleRuntime::Launch` starts the game, and writable again once the game unloads. |
| `kRequiresRestart` | requires restart | Accepts writes at any time. Once the startup settings are frozen, a new value is pending and applies at the next start or [reload](app-lifecycle.md#reload) of the program. |

The `app` path settings are `kInitOnly`. The settings `hid.drivers`, `apu.driver`, `ui.driver` and `gpu.driver` are `kRequiresRestart`, and [Changing a Driver While the Program Runs](modules.md#changing-a-driver) gives the ways to change a driver without a restart.

A pending value follows these rules:

- `Get()` returns the old value until the next start. `GetPending()` returns the value the next start uses, or the same as `Get()` when nothing is pending.
- Writing the value that `Get()` returns clears the pending state.
- `Reset()` makes the default pending.
- `Setting::IsRestartPending` reports a pending value, and `SettingsRegistry::GetRestartPending` lists the settings that have one.

A setting locked with `Lock()` refuses every later write.

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Writable
    Writable --> Pending : kRequiresRestart after start
    Writable --> Frozen : startup or launch
    Frozen --> Writable : title unloads
    Writable --> Locked : Lock
    Pending --> [*] : process ends
    Frozen --> [*] : process ends
    Locked --> [*] : process ends
```

A write to a frozen setting returns an error with "can no longer change". A write to a locked setting returns an error with "is locked".

To apply pending values, save and restart. Call `rex::app::SaveSettings()` to write the values to the config file (see [Saving](#saving)), then `App::RequestRestart`. It shuts the app down and starts the process again with the same arguments. Without the save, the new process reads the old values from the config file.

`rex::Shutdown` resets the settings. It returns every setting to its default and clears every lock and freeze.

## Values and Errors

- A bool is `true` or `false` in any letter case, `1` or `0`.
- A number is a finite decimal such as `1.5` or `2e-3`. `nan`, `inf`, hex forms, a plus sign and spaces are refused.
- An integer must parse in full as a decimal number, with no plus sign, no minus sign on an unsigned type and no spaces.
- A value outside the range or the allowed list is refused, never clamped. Only the settings overlay clamps a number typed into it.
- The settings overlay shows a setting that has an allowed list, other than a bool, as a list of those values.

A wrong value from the user logs one warning, and the setting keeps the value it had from the lower layers. Startup continues.

- A refused value on the command line, `--no-scope.name` on a setting that is not a bool and an unknown option each log a warning and are skipped.
- A refused value in the config file logs a warning with the file name, the setting, the text and the reason. The rest of the file still applies.
- A config file that does not parse logs a warning and the app starts without it. `SettingsRegistry::Load` still returns the error.
- A refused value in the environment logs a warning and is ignored.
- For a setting whose class registers later, a refused value logs a warning when the class registers and is ignored.
- `SettingsRegistry::SetText` and `Set()` from code return an error and keep the old value.

The app still checks the command line actions that the program declares at startup. An action declared twice, an invalid action name or a name shared with a command line flag stops startup, because the mistake is in the program.

### Unknown Names

After `OnInit`, the app reports every name that a source set and that no registered settings class declares:

- A name from the command line logs the warning "unknown setting 'name' from CommandLine".
- A name from the config file logs the warning "unknown setting 'name' from Config".
- An environment variable for an unknown name is never read.
- An option that is not shaped like a setting name logs the warning "unknown option".

## Values Before Registration

A source can refer to a setting before its class is registered. Driver modules load after the command line and the config file are read, so `--ui.sdl.video_driver=dummy` refers to a setting that exists only once the SDL3 UI driver starts.

- The registry keeps the value and applies it when the class registers.
- A setting that registers after the environment was applied reads its environment variable when it registers.

## Old Names

`SettingsRegistry::AddAlias(old_name, new_name)` makes an old name apply to the new setting from the config file, the command line, the console overlay and `SetText`. The environment is read only under the new name. A name that is a registered setting is never an alias, and the call gives a notice and changes nothing. Use it when you rename a setting, so config files and command lines that use the old name keep working. For example, after a rename of `mixer.volume` to `mixer.gain`, call `AddAlias("mixer.volume", "mixer.gain")`.

- The app logs a warning for each use of an old name once the log is open.
- An alias to an empty name marks a removed setting. Its values are ignored with a warning.
- The SDK's own old names work before the class that declares the new name registers. For example, `bind.console` applies to `ui.bind.console`.

See [Old Names](../reference/cvars.md#old-names) for the SDK list. `log.file` accepts an old form too (see [Logging](logging.md#settings)).

## Saving

`SettingsRegistry::Save(file)` writes the user's choices to a TOML file. The user chooses through the console overlay, the settings overlay and code that writes after the game launches. These writes are at the runtime layer.

The SDK saves only from the **Save to config** button of the settings overlay. The button writes to the config file that the app loaded. A shutdown saves nothing. To save that file at other times, call `rex::app::SaveSettings()` from `rex/app/app.h`. It works from any thread and returns an error when no app has run `Init`. To write another file, call `Save` with its path.

`Save` merges into the existing file and removes its comments. It writes each setting under its current name, with one table per scope. What it writes for a setting depends on the layer of the value.

| Layer of the value | Entry in the file |
|---|---|
| file or runtime | Written, including a value equal to the default. |
| default or title | Removed. A value that your code set before launch is never saved. |
| environment, command line or lock | Left as it is. A user who starts with `--gpu.vsync=false` keeps the `gpu.vsync` entry of the file. |
| any layer, on a `kNoSave` setting | Removed. |

- A key that no registered setting holds stays as it is, including an old name.
- A file that fails to parse is left untouched, and `Save` returns the error with the line and column.
- Two saves to one file, in one process or two, run one after the other.

`Reset()` returns a setting to its default from any layer below the lock layer, including a value from the command line or the environment. The next `Save` removes its entry from the file. A locked setting cannot be reset.

A saved pending `kRequiresRestart` value applies at the next start unless the environment or the command line sets another.

## Commands

A command is an action that the console overlay runs by name, such as `console.find`. It has no value. Declare one in a settings class with `REX_COMMAND` from `rex/console_command.h`. The arguments are the member name, the help text and a function that receives the text typed after the name and returns `Result<void>`. The full name is the scope, a dot and the member name.

```cpp
class MixerSettings : public rex::SettingOwner {
 public:
  MixerSettings() : SettingOwner("mixer") {}

  REX_COMMAND(reset, "Restores the mixer defaults", [this](std::string_view) {
    return volume.Reset();
  });
  REX_SETTING(f64, volume, 1.0, "Output volume", rex::Range{0.0, 1.0});
};
```

Typing `mixer.reset` in the console overlay runs the function.

- `SettingsRegistry::Run(name, args)` runs a command on the calling thread.
- `SettingsRegistry::EnumerateCommands` lists the registered commands.

## Settings Classes

To read or write an SDK setting from code, get its settings class through the accessor in this table. [Settings Reference](../reference/cvars.md) lists every setting of each scope.

| Class | Scope | Accessor |
|---|---|---|
| `App` | `app` | The settings are members of the app. |
| `PathSettings` | `app` | `REX_PATHS()` |
| `InputSettings`, `GraphicsSettings`, `AudioSettings`, `UISettings` | `hid`, `gpu`, `apu`, `ui` | `GetSettings()` on `IInputSystem`, `IGraphicsSystem`, `IAudioSystem` or `IUISystem` |
| `Logger` | `log` | `REX_LOGGER()` |
| `TitlePaths` | `title` | `TitleRuntime::GetTitlePaths` |
| `RuntimeSettings` | `runtime` | `TitleRuntime::GetRuntimeSettings` |
| `KernelSettings` | `kernel` | `TitleRuntime::GetKernelSettings` |
