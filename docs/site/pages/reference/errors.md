# Errors

SDK functions that can fail return a `rex::Result`, which contains either a value or an error. They do not report errors as exceptions. A program reports its outcome with an exit code when it ends.

This page explains how to handle and return errors, and lists the error categories and exit codes.

## Handling Errors

`rex::Result<T>` from `rex/result.h` is a `std::expected<T, rex::Error>`. Test it like a boolean, read the value with `*`, and read the error with `error()`:

```cpp
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>

void LogValue(rex::u32 address) {
  auto* memory = REX_GUEST_MEMORY();
  if (!memory) {
    return;
  }

  const auto value = memory->Load<rex::be_u32>(address);
  if (!value) {
    REXLOG_ERROR("{}", value.error().GetDescription());
    return;
  }
  REXLOG_INFO("value {}", rex::u32(*value));
}
```

A function that returns no value on success returns `rex::Result<void>`.

`rex::Error` has these members:

| Member | Description |
|---|---|
| `category` | The type of failure. See [Error Categories](#error-categories). |
| `message` | The text of the error. |
| `code` | A code from the operating system, a library or an [error enum](#error-enums), or 0. |
| `GetDescription()` | Returns the message and the code as one text for the log. |

## Returning Errors

Return `rex::Ok(value)` or the value itself for success, and `rex::Err` for a failure. In a function that returns `rex::Result<void>`, return `rex::Ok()`.

These macros pass errors to the caller of your function:

| Macro | Effect |
|---|---|
| `REX_TRY(declaration, expression)` | Stores the value of the result in a new variable, or returns its error. |
| `REX_TRY_VOID(expression)` | Returns the error of the result, if any, and discards the value. |
| `REX_ERROR_IF(condition, error)` | Returns the error if the condition is true. |

The following functions parse two numbers and add them:

```cpp
#include <charconv>
#include <string_view>

#include <rex/result.h>

rex::Result<rex::u32> ParseCount(std::string_view text) {
  REX_ERROR_IF(text.empty(), rex::Error(rex::ErrorCategory::kFormat, "the count is empty"));

  rex::u32 count = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
  if (parsed.ec != std::errc{}) {
    return rex::Err<rex::u32>(rex::ErrorCategory::kFormat, "the count is not a number");
  }
  return count;
}

rex::Result<rex::u32> ParseTotal(std::string_view first, std::string_view second) {
  REX_TRY(const rex::u32 a, ParseCount(first));
  REX_TRY(const rex::u32 b, ParseCount(second));
  return a + b;
}
```

To return an error of the operating system, build it with `rex::Error::FromErrno`.

### Exceptions

Catch the exceptions of the C++ standard library and other libraries in your own code and return an error. An exception must not pass from your code into the SDK, except `rex::ThreadStop`. The SDK throws it through your hook to [stop a game thread](../codegen/hooks.md#stopping-threads), and you must let it pass. Do not use `catch (...)` in a hook.

```cpp
#include <filesystem>

#include <rex/result.h>

rex::Result<void> RemoveFile(const std::filesystem::path& path) {
  try {
    std::filesystem::remove(path);
  } catch (const std::filesystem::filesystem_error& e) {
    return rex::Err(rex::ErrorCategory::kIO, e.what());
  }
  return rex::Ok();
}
```

On Windows, always catch `std::system_error`, `std::format_error` and `std::filesystem::filesystem_error` by reference, and do not copy them. Do not pass them to `std::current_exception`, `std::rethrow_exception` or `std::make_exception_ptr`. A [bug in Clang](https://github.com/llvm/llvm-project/issues/53486) can free the text of a copied exception twice. To pass the error to another thread, pass its text.

## Error Categories

| `rex::ErrorCategory` | Type of failure |
|---|---|
| `kIO` | Reading or writing data |
| `kMemory` | Allocating, mapping or accessing memory |
| `kFormat` | Reading a file format, such as a XEX |
| `kCrypto` | Decrypting data or checking a signature |
| `kCompression` | Compressing or decompressing data |
| `kRuntime` | Loading or running the game |
| `kPlatform` | A call to the operating system or a device |
| `kConfig` | A setting, a config file or a manifest |
| `kValidation` | Checking input, such as an unresolved function |
| `kNotFound` | A missing item, such as a file or a setting |
| `kNotImplemented` | A request that the SDK does not support |
| `kModule` | Loading, connecting or starting a module |

`kNoError` is the category of an `Error` that holds no error.

### Error Enums

The filesystem and input functions return more detailed codes. Call `CodeOf` in the namespace of the enum to read the code from an error, and `BuildError` to create an error with a code.

| Enum | Header | Category |
|---|---|---|
| `rex::filesystem::FileSystemError` | `rex/filesystem/file_system_error.h` | Depends on the code, as listed below |
| `rex::xam::HIDError` | `rex/xam/input.h` | `kPlatform` |

| `FileSystemError` | Category |
|---|---|
| `kNotFound`, `kPathNotFound`, `kNoMount` | `kNotFound` |
| `kCorrupt` | `kFormat` |
| `kUnsupported` | `kNotImplemented` |
| All other codes | `kIO` |

In this example, `fs` is the filesystem of the game:

```cpp
if (auto file = fs.Open(path, options); !file) {
  if (rex::filesystem::CodeOf(file.error()) == rex::filesystem::FileSystemError::kNoMount) {
    // No mount contains the path.
  }
}
```

## Exit Codes

Every SDK program, including the `rexglue` tool, uses the exit codes from `rex/exit_code.h`:

| Code | `rex::ExitCode` | Meaning |
|---|---|---|
| 0 | `kSuccess` | The program completed. This includes a normal exit, a closed window, Ctrl+C, `--help` and `--version`. |
| 1 | `kFailure` | The program failed. The log and standard error contain the reason. |
| 64 | `kUsage` | The command line is wrong. |
| 75 | `kTempFail` | Another instance of the program is running, and the program allows only one. |

To end your program with a code of its own, use a value from 2 to 63 and pass it to `rex::app::RequestShutdown` from `rex/app/app.h`:

```cpp
constexpr rex::i32 kExitSaveCorrupt = 2;

rex::app::RequestShutdown(kExitSaveCorrupt);
```

The first request sets the code. A code outside the range 0 to 255 becomes 1. If you request 0 and a part of the program failed, the exit code is that of the failure.

If an exception leaves your app class on the UI thread, the program writes its message to standard error and ends with exit code 1.

### Title Exits

When a game ends itself, a program with a window prompts the user to restart the game or exit. If the user selects Exit, the exit code is 0. If the user selects Restart and the game cannot start again, the program ends with exit code 1.

Without a window, the program ends with a code that depends on the reason:

| Reason | Code |
|---|---|
| The game exits normally or performs a hard exit | 0 |
| The game reports damaged data or a fatal system error (bug check) | 1 |

### Fatal Stops and Crashes

After a fatal error or a crash, the SDK writes a crash report, and the operating system sets the exit code.

| Cause | Windows, release | Windows, debug | Linux |
|---|---|---|---|
| `REX_FATAL`, a failed `REX_CHECK`, `std::abort` or an uncaught exception on a thread other than the UI thread | `0xC0000409` (3221226505) | 3 | Signal 6 (`SIGABRT`) |
| A write to address 0 | `0xC0000005` (3221225477) | `0xC0000005` | Signal 11 (`SIGSEGV`) |
| A stack overflow | `0xC00000FD` (3221225725) | `0xC00000FD` | Signal 11 |

A failed `REX_ASSERT` has the same result as `REX_FATAL` in a debug build, and has no effect in other builds.

A Linux shell shows a signal as 128 plus its number, which is 134 for signal 6 and 139 for signal 11.
