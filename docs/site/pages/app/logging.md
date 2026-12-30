# Logging

The SDK and your program write messages to one log. The log goes to the terminal and to a file, and on Windows to an attached debugger. Each message has a category, such as `gpu`, and a level, such as `warn`, so you can show more detail for the part that you work on.

## Writing Messages

Include `rex/logging/log_category.h` and use the macro for the level of the message:

```cpp
#include <rex/logging/log_category.h>

REXLOG_INFO("loaded {} levels", count);
REXLOG_WARN("{} is missing", name);
```

The macros take a `std::format` string and its arguments. Do not put the time, the level or the category in the text, because the log adds them to each line.

If a message is below the level that the log shows, the macro does not evaluate its arguments. Do not call a function with side effects in them.

The macros that start with `REXLOG_` write to the category `core`. The other [categories of the SDK](#built-in-categories) have macros of their own, such as `REXGPU_INFO`.

## Levels

| Level | Letter in the log | Macro | Purpose |
|---|---|---|---|
| `trace` | `T` | `REXLOG_TRACE` | Detail for each instruction, packet or loop iteration |
| `dev` | `V` | `REXLOG_DEV` | Detail for project authors, such as repeated calls to a kernel function that the SDK does not implement |
| `debug` | `D` | `REXLOG_DEBUG` | State changes and intermediate values |
| `info` | `I` | `REXLOG_INFO` | Events that a user reads |
| `warn` | `W` | `REXLOG_WARN` | Problems that the program recovers from, and unsupported features |
| `error` | `E` | `REXLOG_ERROR` | Failures that lose functionality |
| `critical` | `C` | `REXLOG_CRITICAL` | Failures that end the program |

The log shows messages at the selected level and above. Set the level to `off` to show none.

### Changing the Level {#category-levels}

`log.level` sets the level for all categories. Each category has a setting of its own, such as `log.categories.gpu`, that replaces it. This command shows warnings from all categories and everything from `gpu`:

```
mygame --log.level=warn --log.categories.gpu=trace
```

You can set the same values in the config file:

```toml
[log]
level = "warn"

[log.categories]
gpu = "trace"
```

You can change these levels while the program runs, such as in the [console overlay](settings.md#console-overlay).

To change the default level of your program, set it in `OnConfigure`. The user can override it:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  return settings.SetText(rex::SettingLayer::kTitle, "log.level", "debug");
}
```

## Log File {#settings}

The setting [`app.log_root`](settings.md#app) selects the folder of the log files. Each run writes a new file with the name of the app and a number, such as `mygame_007.log`.

The file opens during startup, after the settings apply. It includes the messages from before that point, such as those from `OnConfigure`.

A project that `rexglue init` creates has no console window on Windows, so read the log file there.

Use these settings to change the outputs of the log:

| Goal | Setting |
|---|---|
| Turn off the terminal, debugger or file output | `log.console`, `log.debugger`, `log.file` |
| Change the name of the log file | `log.file_name` |
| Remove old log files when they exceed a size | `log.max_old_log_bytes` |
| Change the layout of each line | `log.pattern` |
| Color the terminal output | `log.color` |

`log.file_name` can be a name or an absolute path. With an absolute path, each run adds its messages to the end of this file, and the name has no number. If the app has no name, the file has the name of the executable, or the package name on Android.

A `log.pattern` with an unknown flag is not used. The log then contains an error and keeps the default layout.

See [Settings](settings.md#log) for the values, the defaults and when a change takes effect.

## Adding a Category {#categories}

Declare a category for your own code, so that you can set its level separately. Put the declaration at global scope in a header:

```cpp
// log.h
#pragma once

#include <rex/logging/log_category.h>

REXLOG_CATEGORY(input, "Controller polling and remapping")
REXLOG_CATEGORY(save, "Save game reads and writes")
REXLOG_TABLE(kAppLog, input, save)
```

`REXLOG_CATEGORY` takes a name in lowercase and a description. The name must be unique in the program. `REXLOG_TABLE` collects the categories so that you can add them together.

Add the categories in `OnConfigure` and remove them in `OnShutdownEnd`:

```cpp
#include <rex/logging/logger.h>

#include "log.h"

rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry&) {
  return REX_LOGGER().AddCategories(rex::log::kAppLog);
}

void MyApp::OnShutdownEnd() {
  TitleApp::OnShutdownEnd();
  REX_LOGGER().RemoveCategories(rex::log::kAppLog);
}
```

In a module, use `Connect` and `Disconnect` instead.

Write to a category with the `REXLOG_CAT_` macros, which exist for each level:

```cpp
REXLOG_CAT_INFO(rex::log::save, "wrote {}", path);
REXLOG_CAT_ERROR(rex::log::input, "poll failed with {}", status);
```

The user sets the level with `log.categories.save`. A category that you do not add has no setting and follows `log.level`, and the log contains a warning about it. A program can have up to 256 categories, including those of the SDK.

## Limiting Repeated Messages

Code that runs every frame can fill the log with the same message. Two macros limit this:

| Macro | Writes |
|---|---|
| `REXLOG_CAT_FIRST` | A message for each of the first runs of this line of code, and nothing after that. The third argument is the number of runs. |
| `REXLOG_CAT_ONCE` | One message for each key, such as each register index. |

```cpp
REXLOG_CAT_FIRST(rex::log::input, rex::log::Level::kWarn, 3, "unsupported mode {}", mode);

// A member or a static variable. It tracks the keys 0 to 63.
rex::log::OncePerKey<64> seen_;

REXLOG_CAT_ONCE(rex::log::input, rex::log::Level::kWarn, seen_, index, "register {:04X}", index);
```

`REXLOG_CAT_FIRST` counts a run even if the level hides the message. `REXLOG_CAT_ONCE` does not limit keys outside the range of the `OncePerKey` object.

The categories of the SDK have short forms for warnings, such as `REXGPU_WARN_FIRST` and `REXGPU_WARN_ONCE`.

## Failures and Assertions

These macros write a message and then leave the function or end the program:

| Macro | Effect |
|---|---|
| `REX_CAT_FAIL(category, value, ...)` | Writes an error and returns `value` from the function. |
| `REX_CAT_FATAL(category, ...)` | Writes a critical message to all outputs and aborts the program. |
| `REX_CAT_CHECK(category, condition, ...)` | Aborts like `REX_CAT_FATAL` if the condition is false. |

`REX_FAIL`, `REX_FATAL` and `REX_CHECK` do the same for `core`. The other SDK categories use their prefix, as in `REXFS_FAIL`:

```cpp
rex::Result<void> Load(const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) {
    REXFS_FAIL(rex::Err(rex::ErrorCategory::kNotFound, "missing file"), "{} is missing",
               path.string());
  }
  return rex::Ok();
}
```

Use the assertion macros of `rex/assert.h` for mistakes in the code that you want to find during development. They work only in Debug builds and print to standard error, not to the log:

| Macro | Aborts when |
|---|---|
| `REX_ASSERT(condition, message)` | The condition is false. The message is optional. |
| `REX_ASSERT_ALWAYS(message)` | The program reaches this line. The message is optional. |
| `REX_UNHANDLED_CASE(value)` | A `switch` reaches a value that it does not handle. |

Other builds do not evaluate the condition of `REX_ASSERT`. See [Fatal Stops and Crashes](../reference/errors.md#fatal-stops-and-crashes) for the exit code after an abort.

## Adding an Output {#sinks}

An output of the log is called a sink. To send messages to a place of your own, such as an overlay, implement `rex::log::ILogSink` from `rex/logging/logger.h`:

```cpp
#include <rex/logging/logger.h>

class WarnCounter final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    if (message.level >= rex::log::Level::kWarn) {
      ++count_;
    }
  }
  void Flush() override {}

 private:
  rex::u32 count_ = 0;
};

WarnCounter counter;
rex::ScopeGuard guard = REX_LOGGER().AddSink(counter);
```

The log sends messages to the sink until the guard is destroyed. Declare the guard after the sink, so that C++ destroys the guard first.

Follow these rules in `Write`:

- Do not write to the log. The program would wait forever.
- Copy the text if you keep it, because it is valid only during the call.
- You need no lock against other calls of `Write`, because the log calls sinks from one thread at a time. Add a lock if another thread reads the data of the sink.

A sink that you add in `OnInit` or later first receives up to 4096 recent messages, unless `log.file` is off.

The SDK has two sinks that you can use. `rex::log::LogFileSink` writes to a file that you choose, and `rex::log::LogCaptureSink` keeps the newest messages in memory.

## SDK Categories {#built-in-categories}

The SDK writes to these categories. The macros of a category start with its prefix, as in `REXGPU_INFO`:

| Category | Macro prefix | Messages |
|---|---|---|
| `core` | `REXLOG_` | Module loading, settings and the app lifecycle |
| `system` | `REXSYS_` | Kernel objects, guest threads, guest memory and the binaries of the game |
| `filesystem` | `REXFS_` | Mounts, links and file system providers |
| `cpu` | `REXCPU_` | Calls to recompiled functions and the PPC context |
| `gpu` | `REXGPU_` | Emulation of the Xenos GPU, shader translation and host graphics |
| `apu` | `REXAPU_` | Game audio, XMA decoding and the audio output |
| `hid` | `REXHID_` | Controllers, keyboard, mouse and the input modules |
| `ui` | `REXUI_` | Windows, overlays and ImGui |
| `console` | `REXCON_` | Output of commands in the console overlay |
| `kernel` | None | Kernel functions that the game calls, and the [debug text of the game](../runtime/kernel.md#debug-text-of-the-title) |
| `xam` | None | XAM functions that the game calls |
| `codegen` | None | Analysis and code generation in the `rexglue` tool |
| `rexglue` | None | Other messages of the `rexglue` tool |

The categories without a prefix have no macros for project code. You can set their levels like those of the other categories.
