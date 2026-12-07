# Errors

SDK functions that can fail return their error as a value, not as an exception. [SDK modules](glossary.md#sdk-module) are separate libraries, and an exception must not cross from one to another, so every fallible call returns a `rex::Result` from `rex/result.h`.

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

## Error

An `Error` holds three fields:

- `category`, an `ErrorCategory` that says what type of failure it is.
- `message`, the error text.
- `code`, a code from the platform or a library, or the value of an error enum. It is 0 when there is none.

The `Error` member `GetDescription` returns `Success` for the category `kNoError`, and otherwise the message, with the code appended when it is not 0. `Error::FromErrno` builds an error from an `errno` value or another platform code.

The categories are `kIO`, `kMemory`, `kFormat`, `kCrypto`, `kCompression`, `kRuntime`, `kPlatform`, `kConfig`, `kValidation`, `kNotFound`, `kNotImplemented` and `kModule`. A default constructed `Error` has the category `kNoError`, which `IsSuccess` reports as true.

### Error Enums

Two parts of the SDK need finer codes than a category. Each declares an error enum, and a `BuildError` function that puts the enum value in `Error::code`. `CodeOf` reads the enum value back from an error.

| Enum | Header | Category of the error |
|---|---|---|
| `FileSystemError` | `rex/filesystem/file_system_error.h` | `ErrorCategory::kNotFound` for `FileSystemError::kNotFound`, `kPathNotFound` and `kNoMount`, `ErrorCategory::kFormat` for `kCorrupt`, `ErrorCategory::kNotImplemented` for `kUnsupported`, and `ErrorCategory::kIO` for the others. |
| `HIDError` | `rex/xam/input.h` | Always `kPlatform`. |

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
| 0 | `kSuccess` | The run did what was asked. A normal exit, a closed window, Ctrl+C, a restart, `--help` and `--version` all end with 0. |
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

### Title Exits

When the title exits with no window open, or after a shutdown request, the reason decides the code.

| Reason | Code |
|---|---|
| Normal exit or hard exit | 0 |
| Title data error or bug check | 1 |

With a window open, the user gets a prompt to restart or exit and the code is 0. If the user restarts and the launch fails, the code is 1.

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

`REX_ASSERT` does nothing in a Release build. In a Debug build a failed one ends like `REX_FATAL`.

On Linux a process that a signal ended has no exit code. A shell reports 128 plus the signal number, 134 for signal 6 and 139 for signal 11.

## Exceptions on Windows

On Windows, never copy a caught `std::system_error`, `std::format_error` or `std::filesystem::filesystem_error`. Clang can build these types with a broken copy function ([llvm-project issue 53486](https://github.com/llvm/llvm-project/issues/53486)), and a copy then frees the text of the exception twice.

Catch these types by reference. Do not pass one through `std::current_exception`, `std::rethrow_exception` or `std::make_exception_ptr`. To carry an error to another thread, carry its text.
