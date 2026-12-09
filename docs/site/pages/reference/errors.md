# Errors

An SDK function that can fail returns a `rex::Result` from `rex/result.h` and throws no exception. The SDK is built as several shared libraries, and an exception must not cross from one library to another.

## Result

`Result<T>` is `std::expected<T, Error>`. It holds either the value of type `T` or an `Error`. `Result<void>` holds no value on success. Test a result with `if (result)`, read the value with `*result` and the error with `result.error()`.

The header provides two helpers to build results:

- `Ok()` returns a success with no value, and `Ok(value)` a success with a value.
- `Err(error)` returns a failure. `Err(category, message)` and `Err(category, message, code)` build the `Error` in place.

Three macros return early from a function that itself returns a `Result`:

- `REX_TRY(decl, expr)` evaluates `expr`, returns its error on failure, and otherwise moves its value into the declaration `decl`. `REX_TRY(auto file, Open(path));` declares `file` and initializes it with the value.
- `REX_TRY_VOID(expr)` returns the error of `expr` on failure, and discards any value.
- `REX_ERROR_IF(cond, error)` returns `error` when `cond` is true.

```cpp
rex::Result<void> LoadAndLaunch(rex::kernel::TitleRuntime& runtime) {
  REX_TRY_VOID(runtime.Load());
  return runtime.Launch();
}
```

This example returns a value or an error, passes an error on with `REX_TRY`, and logs it at the end:

```cpp
#include <charconv>
#include <string_view>

#include <rex/logging/log_category.h>
#include <rex/result.h>

rex::Result<u32> ParseCount(std::string_view text) {
  REX_ERROR_IF(text.empty(), rex::Error(rex::ErrorCategory::kFormat, "the count is empty"));
  u32 count = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
  if (parsed.ec != std::errc{}) {
    return rex::Err<u32>(rex::ErrorCategory::kFormat, "the count is not a number");
  }
  return count;
}

rex::Result<u32> ParseTotal(std::string_view first, std::string_view second) {
  REX_TRY(const u32 a, ParseCount(first));
  REX_TRY(const u32 b, ParseCount(second));
  return a + b;
}

void LogTotal(std::string_view first, std::string_view second) {
  const auto total = ParseTotal(first, second);
  if (!total) {
    REXLOG_ERROR("{}", total.error().GetDescription());
    return;
  }
  REXLOG_INFO("total {}", *total);
}
```

## Error

An `Error` holds three fields:

- `category`, an `ErrorCategory` that gives the type of failure.
- `message`, the error text.
- `code`, a code from the platform or a library, or the value of an error enum. It is 0 when there is none.

`Error::GetDescription` returns the text to log. It is the message, with the code appended when the code is not 0, and `Success` for the category `kNoError`. `Error::FromErrno` builds an error from an `errno` value or another platform code.

| `ErrorCategory` | Type of failure |
|---|---|
| `kIO` | A read or write. |
| `kMemory` | Memory allocation or mapping. |
| `kFormat` | The format of a file, such as a XEX. |
| `kCrypto` | Decryption or a signature check. |
| `kCompression` | Compression or decompression. |
| `kRuntime` | The `TitleRuntime` while it loads or runs the game. |
| `kPlatform` | A request to the operating system or a device. |
| `kConfig` | A setting, a config file or a manifest. |
| `kValidation` | A check of the input, such as an unresolved function. |
| `kNotFound` | Something that is missing, such as a file or a setting. |
| `kNotImplemented` | A request that the SDK does not support. |
| `kModule` | An SDK module that failed to load, connect or start. |

A default constructed `Error` has the category `kNoError`, which `IsSuccess` reports as true. The category does not change the [exit code](#exit-codes) of a program.

### Error Enums

Two parts of the SDK need finer codes than a category. Each declares an error enum, and a `BuildError` function that puts the enum value in `Error::code`. `CodeOf` reads the enum value back from an error.

| Enum | Header | Category of the error |
|---|---|---|
| `FileSystemError` | `rex/filesystem/file_system_error.h` | Depends on the value. See the next table. |
| `HIDError` | `rex/xam/input.h` | Always `kPlatform`. |

| `FileSystemError` | `ErrorCategory` |
|---|---|
| `kNotFound`, `kPathNotFound`, `kNoMount` | `kNotFound` |
| `kCorrupt` | `kFormat` |
| `kUnsupported` | `kNotImplemented` |
| Every other value | `kIO` |

```cpp
if (auto opened = fs.Open(path, options); !opened &&
    rex::filesystem::CodeOf(opened.error()) == rex::filesystem::FileSystemError::kNoMount) {
  // The path is on no mount.
}
```

## Exit Codes

An SDK program ends with one of four exit codes, declared as `rex::ExitCode` in `rex/exit_code.h`.

| Code | `rex::ExitCode` | Meaning |
|---|---|---|
| 0 | `kSuccess` | The run completed. A normal exit, a closed window, Ctrl+C, a restart, `--help` and `--version` all end with 0. |
| 1 | `kFailure` | The run failed. The log and standard error give the reason. |
| 64 | `kUsage` | The command line is wrong. |
| 75 | `kTempFail` | Another instance holds the instance lock. |

Your program can use 2 to 63 for codes of its own. 126 and above belong to the shell and the operating system.

### Which Code a Run Ends With

`App::Shutdown` returns the exit code, and the entry macros return it from `main`. The code is the first of these that applies.

1. A code from 1 to 255 requested with `RequestShutdown(code)` or returned by `OnToolAction`.
2. 64 when the command line is wrong.
3. 75 when another instance holds the instance lock.
4. 1 when any other step failed.
5. 0.

A requested 0 does not hide a failed step. A requested code outside 0 to 255 becomes 1, with a warning in the log.

To end with a code of your own, pass it to `rex::app::RequestShutdown` from `rex/app/app.h`. Use 2 to 63.

```cpp
constexpr i32 kExitSaveCorrupt = 2;

rex::app::RequestShutdown(kExitSaveCorrupt);
```

### Title Exits

When the title exits with no window open, or after a shutdown request, the reason sets the code.

| Reason | Code |
|---|---|
| Normal exit or hard exit | 0 |
| Title data error or bug check | 1 |

With a window open, the user gets a prompt to restart or exit, and the code is 0 for either answer. When the user restarts and the new launch fails, the code is 1.

### The rexglue Tool

- `--help` and `--version` give 0.
- A command line error gives 64. A bad `--log-level` value counts as one.
- A failed command gives 1.

### Fatal Stops and Crashes

A fatal stop or a crash ends the process with the operating system's code. The SDK writes its crash report and does not change the code.

| Cause | Windows Release | Windows Debug | Linux |
|---|---|---|---|
| `REX_FATAL`, a failed `REX_CHECK`, `std::abort` or an uncaught exception | `0xC0000409` (3221226505) | 3 | Signal 6 (`SIGABRT`) |
| A write to address 0 | `0xC0000005` (3221225477) | `0xC0000005` | Signal 11 (`SIGSEGV`) |
| A stack overflow | `0xC00000FD` (3221225725) | `0xC00000FD` | Signal 11 |

`REX_ASSERT` does nothing in a Release or RelWithDebInfo build. In a Debug build a failed one ends like `REX_FATAL`.

On Linux a process that a signal ended has no exit code. A shell reports 128 plus the signal number, 134 for signal 6 and 139 for signal 11.

## Exceptions on Windows

Clang on Windows can build `std::system_error`, `std::format_error` and `std::filesystem::filesystem_error` with a broken copy function ([llvm-project issue 53486](https://github.com/llvm/llvm-project/issues/53486)). A copy of a caught exception of these types then frees the text of the exception twice.

- Catch these types by reference.
- Do not copy the caught object, and do not pass it through `std::current_exception`, `std::rethrow_exception` or `std::make_exception_ptr`.
- To carry the error to another thread, carry its text.

```cpp
rex::Result<void> RemoveFile(const std::filesystem::path& path) {
  try {
    std::filesystem::remove(path);
  } catch (const std::filesystem::filesystem_error& e) {
    return rex::Err(rex::ErrorCategory::kIO, e.what());
  }
  return rex::Ok();
}
```
