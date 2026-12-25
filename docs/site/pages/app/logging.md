# Logging

The SDK writes every log message through one process logger, `rex::Logger`, which `REX_LOGGER()` returns. The declarations are in `rex/logging/log_category.h` and `rex/logging/logger.h`. This page covers categories and levels, how to write messages, and the sinks that receive them.

A message has a category, a level and a text. The logger passes each message that its category lets through to its sinks. A sink is an output of the logger:

- standard output
- the debugger, on Windows
- the log file
- any sink your code adds

The logger starts on the first call to `REX_LOGGER()`, so code can log before the `App` exists. Until the app applies the `log` settings, the logger writes messages at `info` and above to standard output, and on Windows to an attached debugger.

A program built as a Windows GUI application, which `rexglue init` sets up, has no console window. Read its log file in `app.log_root`.

## Categories

A category is a named group of messages with its own level, such as `gpu` or `filesystem`. A user can raise the detail of one category and leave the rest unchanged.

`REXLOG_CATEGORY(name, description)` declares the category `rex::log::name`. Write it at global scope in a header that every writer of the category includes. The name is a lowercase identifier, unique in the process. `REXLOG_TABLE` collects categories into a table:

```cpp
#include <rex/logging/log_category.h>

REXLOG_CATEGORY(input, "Controller polling and remapping")
REXLOG_CATEGORY(save, "Save game reads and writes")
REXLOG_TABLE(kAppLog, input, save)
```

Add the table to the logger in `App::OnConfigure`, and remove it in `App::OnRelease`.

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  REX_TRY_VOID(REX_LOGGER().AddCategories(rex::log::kAppLog));
  return rex::Ok();
}

void MyApp::OnRelease() {
  REX_LOGGER().RemoveCategories(rex::log::kAppLog);
}
```

- `AddCategories` fails for a category name that the logger has added, and when the logger has 256 categories.
- Each added category gets a setting named `log.categories.` plus its name, such as `log.categories.input`, that sets its level.
- A message in a category that was never added is written when its level is at or above `log.level`. The first such message logs a warning that the category is not registered.

See [Log Categories and Macros](../appendix/log-categories-and-macros.md) for the categories of the SDK. The `kernel` category holds the [debug text of the title](../runtime/kernel.md#debug-text-of-the-title), unless the title sends it to a category of its own.

## Levels

Each message has a level, and each category has a threshold level. The logger writes a message when its level is at or above the threshold of its category.

| Level | Name | Purpose |
|---|---|---|
| `kTrace` | `trace` | Detail per instruction, per packet and per loop iteration. |
| `kDev` | `dev` | Detail for people who make a game run on the SDK, such as a call to a kernel function that is only a stub. |
| `kDebug` | `debug` | State changes and intermediate values. |
| `kInfo` | `info` | Events that a user reads. |
| `kWarn` | `warn` | Recoverable problems, fallbacks and unsupported features. |
| `kError` | `error` | Failures that lose functionality. |
| `kCritical` | `critical` | Unrecoverable state, written right before an abort. |
| `kOff` | `off` | A threshold only. No message is written at it. |

`rex::log::ParseLevel` reads a level name in any case, and `rex::log::LevelName` returns the name of a level.

## Writing Messages

Each level has a macro, from `REXLOG_CAT_TRACE` to `REXLOG_CAT_CRITICAL`. The name ends in the level name in capitals. Each macro takes a category, then a `std::format` string and its arguments.

```cpp
REXLOG_CAT_INFO(rex::log::save, "wrote {}", path);
REXLOG_CAT_ERROR(rex::log::input, "poll failed with {}", status);
```

When the category does not write at that level, the macro evaluates no argument and costs one check. Do not put the time, the level or the category in the text. `log.pattern` adds them, and the thread, to every line.

Two macros limit how often a call site writes.

`REXLOG_CAT_FIRST` writes only the first `n` times its call site runs. Use it for a warning that repeats every frame. It takes the category, the level, `n` as a constant expression, the format string and its arguments.

```cpp
REXLOG_CAT_FIRST(rex::log::input, rex::log::Level::kWarn, 3, "unsupported mode {}", mode);
```

The call site counts every run, including the runs where the category hides the level. A message that was hidden for its first `n` runs never writes.

`REXLOG_CAT_ONCE` writes once for each distinct key. Use it to report each member of a small numbered set one time, such as each register index. The key is an integer. A `rex::log::OncePerKey<N>` object, which you keep as a member or a static, tracks the keys 0 to N-1. A key at or above N writes every time.

```cpp
rex::log::OncePerKey<64> seen_;

REXLOG_CAT_ONCE(rex::log::input, rex::log::Level::kWarn, seen_, index, "register {:04X}", index);
```

The SDK categories have shorter macros that take no category. Each prefix belongs to one category, such as `REXGPU_` for `gpu` and `REXFS_` for `filesystem`, and `REXLOG_` is the prefix of `core`:

```cpp
REXLOG_INFO("initialized");
REXGPU_DEBUG("register r{} = {:#x}", reg, value);
REXFS_WARN("{} not found", path);
```

Each prefix has the level forms from `TRACE` to `CRITICAL`, plus `WARN_ONCE`, `WARN_FIRST` and the failure forms `FAIL`, `FATAL` and `CHECK` listed [below](#failures-and-assertions). For `core` the failure forms are `REX_FAIL`, `REX_FATAL` and `REX_CHECK`, not `REXLOG_FAIL`, `REXLOG_FATAL` and `REXLOG_CHECK`. See [Log Categories and Macros](../appendix/log-categories-and-macros.md#category-prefixes) for every prefix.

### Lines Before the Log File

The app opens the log file during `App::Init`, after it applies the settings. The logger keeps the lines written before then, so the file starts with the whole startup:

- Before the file opens, the logger keeps the newest 65536 lines and writes them to the file first.
- After the file opens, it keeps the newest 4096 lines and gives them to each sink added later.
- When `log.file` is false, it keeps no lines.

## Settings

See [Settings Reference](../reference/cvars.md#log) for every `log` setting.

- Every `log` setting except `log.level` and the `log.categories` settings is [init only](../reference/cvars.md#restriction).
- `log.debugger` writes to the debugger on Windows and has no effect elsewhere.
- A `log.pattern` with a flag the logger does not support is refused with a warning, and the logger keeps the default pattern.
- The log file is in `app.log_root`. Its name is `log.file_name`, or the app name when that is empty, followed by a run number, such as `mygame_007.log`. The run number is one higher than the highest number in the folder.
- When the app name is empty too, the file has the name of the executable. In an Android app it has the package name.
- An absolute `log.file_name` is the path of the file itself, with no run number.
- A `log.file` value that is a path is an old form. See [log.file](../reference/cvars.md#logfile) for what the registry does with it.
- When `log.folder_budget` is above 0, the logger removes the oldest runs of the same name until the files fit in that many bytes.

### Level Letters

In `log.pattern`, `%j` writes the thread and `%Q` writes the level as one letter.

| Letter | Level |
|---|---|
| `T` | trace |
| `V` | dev |
| `D` | debug |
| `I` | info |
| `W` | warn |
| `E` | error |
| `C` | critical |

### Category Levels

`log.level` is the threshold of every category that has no level of its own. `log.categories.gpu` sets the threshold of the `gpu` category, and an empty value follows `log.level`.

```
myapp --log.level=warn --log.categories.gpu=trace
```

```toml
[log]
level = "info"

[log.categories]
gpu = "debug"
```

To set a default that the user can override, write at the [title layer](settings.md#layers) in `App::OnConfigure`.

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "log.level", "debug"));
  return rex::Ok();
}
```

## Sinks

A sink is a class that implements `rex::log::ILogSink`. Its `Write` function receives each message, and its `Flush` function writes out what the sink buffers. The logger never calls sinks on two threads at the same time, so a sink needs no lock of its own. The SDK has two sink classes that your code can use.

- `LogFileSink` writes to a file opened with `LogFileSink::Open`, which appends to the file and creates missing folders.
- `LogCaptureSink` keeps the newest 4096 messages in memory. The console overlay reads them with `CopySince` and `GetLatestSequence`.

`Logger::AddSink` adds your own sink. The sink first receives the lines the logger kept (up to 4096), then every new line. `AddSink` returns a `ScopeGuard` that removes the sink when the guard is destroyed. Declare the guard after the sink. C++ destroys it first, and the logger then never writes to a destroyed sink. See [Change Callbacks](settings.md#change-callbacks) for how a `ScopeGuard` works.

```cpp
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
auto guard = REX_LOGGER().AddSink(counter);
```

`rex::log::Flush` flushes every sink. It needs no logger reference, so a crash handler can call it.

## Failures and Assertions

Three macros write a log message and then leave the function or end the process.

| Macro | Effect |
|---|---|
| `REX_CAT_FAIL(category, value, fmt, ...)` | Writes an error message and returns `value` from the enclosing function. |
| `REX_CAT_FATAL(category, fmt, ...)` | Writes a critical message, flushes every sink and aborts. |
| `REX_CAT_CHECK(category, cond, fmt, ...)` | Runs `REX_CAT_FATAL` when `cond` is false. |

The three macros start with `REX_CAT_`, not `REXLOG_CAT_`. Each category prefix has the same three without the category argument, such as `REXFS_FAIL` (see [Writing Messages](#writing-messages) for the `core` forms).

The assertion macros in `rex/assert.h` print to standard error and not through the logger. They are active only in Debug builds. Release and RelWithDebInfo builds compile them out. Use a `CHECK` or `FATAL` macro for a failure that must reach the log file in every build. See [Fatal Stops and Crashes](../reference/errors.md#fatal-stops-and-crashes) for the exit code of a process that stops this way.

| Macro | In a Debug build |
|---|---|
| `REX_ASSERT(cond, ...)` | Aborts when `cond` is false. Other builds do not evaluate `cond`. |
| `REX_ASSERT_ALWAYS(...)` | Aborts when reached. |
| `REX_UNHANDLED_CASE(var)` | Aborts when a switch reaches a value it does not handle. |

```cpp
rex::Result<void> Load(const std::filesystem::path& path, rex::u32 count, rex::u32 capacity) {
  REX_ASSERT(count <= capacity, "ring overflow");
  if (!std::filesystem::exists(path)) {
    REXFS_FAIL(rex::Err(rex::ErrorCategory::kIO, "missing file"), "{} is missing",
               path.string());
  }
  return rex::Ok();
}
```
