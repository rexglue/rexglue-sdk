# Kernel Services

A game calls functions of the Xbox 360 kernel to work with threads, events, files and memory. The SDK implements these functions as kernel exports. The kernel services are the objects behind the exports, such as the list of threads and the table of open handles.

You can use the kernel services in your own code, for example to signal an event that the game waits for, to install downloadable content or to log the debug text of the game. The services exist while a game is loaded. See [Runtime](index.md).

## Reaching the Runtime

You get the kernel services from the `TitleRuntime` of the loaded game. There are two ways to reach it:

| Call | Use it in | If no game is loaded |
|---|---|---|
| `REX_RUNTIME()` | Code on any thread | Returns null. |
| `rex::kernel::GetCurrentRuntime()` | Hooks and other code that runs on a thread of the game | Stops the program. |

`GetCurrentRuntime` stops the program on a host thread, such as the UI thread, even while a game runs. It returns a reference, so hooks need no check.

## Kernel Objects and Handles

A kernel object represents an object of the console kernel, such as an event, a thread or an open file. The game identifies an object by its handle, which is a 32 bit number.

`rex::kernel::IObjectTable` contains all kernel objects of the game. Get it with `TitleRuntime::GetObjectTable`. The following code creates an event that the game can wait for:

```cpp
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/title_runtime.h>

auto& objects = rex::kernel::GetCurrentRuntime().GetObjectTable();
auto event = objects.AddEvent(/*manual_reset=*/true, /*initial_state=*/false);
if (event) {
  rex::kernel::X_HANDLE handle = *event;
  // Pass the handle to the game.
}
```

Call `Close` when you no longer need the handle. The object exists until its last handle is closed and nothing else refers to it.

To use the object behind a handle, call `Get` with the type of the object:

```cpp
if (auto event = objects.Get<rex::kernel::EventObject>(handle)) {
  event->Set();
}
```

`Get` returns a pin. The object cannot be destroyed while the pin exists, even if the game closes the handle. Use a pin only for a short time and do not store it. The pin is empty if the handle is invalid or the object has a different type.

Other common operations:

| Function | Purpose |
|---|---|
| `Duplicate` | Creates another handle for the same object. |
| `AddName`, `OpenByName` | Give an object a name and open it by this name. Upper and lower case are the same. |
| `Resolve<T>` | Returns a pin for an event, mutant, semaphore or timer that is part of a structure of the game. |

Use `Resolve` when you know the guest address of an object but the game has no handle for it. Games pass such addresses to functions like `KeSetEvent`. A mutant is the kernel name for a mutex.

## Threads

Each thread of the game runs on its own host thread. `rex::kernel::IThreadRegistry` contains these threads. Get it with `TitleRuntime::GetThreadRegistry`. In this example and the following ones, `title` is the `TitleRuntime` of the loaded game:

```cpp
#include <rex/kernel/thread_registry.h>
#include <rex/logging/log_category.h>

for (const auto& thread : title.GetThreadRegistry().GetAll()) {
  REXLOG_INFO("{:08X} {}", thread->GetThreadID(), thread->GetName());
}
```

`All`, `Find` and `FindByHandle` return pins, which keep a thread object valid in the same way as pins from the object table.

Recompiled code needs the registers and the stack of a game thread. You cannot call a function of the game from an ordinary host thread. See [Calling a Function of the Game](../codegen/hooks.md#calling-a-guest-function) for calls from hooks. A graphics module starts a suitable thread with [`IGuestInterrupts::StartHostThread`](index.md#interfaces-for-the-systems).

[Threads](../appendix/thread-list.md) lists all threads of a program.

### Stopping a Thread

When the game unloads, the SDK signals every thread of the game to stop and waits for it. A thread stops when it next waits or calls the kernel. If a thread does not stop within the time in `runtime.terminate_timeout_ms`, the SDK logs a warning and interrupts the recompiled code of the thread.

The SDK cannot interrupt your host code. A hook that waits or loops for a long time therefore delays the unload. In such a hook, wait with `rex::kernel::KernelThread::SleepFor`, which ends early when the thread must stop:

```cpp
#include <chrono>

#include <rex/kernel/object/kernel_thread.h>

while (!IsDownloadComplete()) {
  rex::kernel::KernelThread::SleepFor(std::chrono::milliseconds(10));
}
```

In a loop that does not wait, call `KernelThread::ThrowIfStopRequested` regularly. Both functions throw `rex::ThreadStop` when the thread must stop. Do not catch this exception, and release the resources of the hook in destructors.

### Ending the Game

`TitleRuntime::GetTitleExit` returns an interface that ends the game as if the game had ended itself. `ExitTitle` reports a [reason](../app/app-lifecycle.md#title-exit) to the app and stops all threads of the game. To close the program or restart the game from your own code, use the functions of the [app class](../app/app-lifecycle.md#shutdown) instead.

## Overlapped Operations {#dispatcher}

Some functions of the console return before their work is complete. The game passes an `XOVERLAPPED` structure to such a function. When the work is complete, the kernel writes the result to the structure and signals its event.

If you replace such a function with a hook, complete the operation with `rex::kernel::IOverlappedDispatcher`:

```cpp
#include <rex/kernel/thread_registry.h>

if (auto* dispatcher = REX_INTERFACE(rex::kernel::IOverlappedDispatcher)) {
  dispatcher->Complete(overlapped_address, {.result = rex::kernel::X_ERROR_SUCCESS});
}
```

| Function | Purpose |
|---|---|
| `Complete` | Completes the operation immediately. |
| `CompleteDeferred` | Marks the operation as pending, runs your function on the `Kernel Dispatch` thread after 100 ms and then completes the operation. |
| `CompletePrompt` | Works like `CompleteDeferred`, but runs your function on the `Kernel Prompts` thread. Use it for system UI that waits for the user. These operations run one at a time and do not delay those of `CompleteDeferred`. |

The options contain the result, an extended error and a length. Without an extended error, the SDK uses the result. Without a length, it uses 0 for success and `0xFFFFFFFF` for a failure.

File operations complete in a similar way. See [Asynchronous Reads and Writes](../filesystem/filesystem.md#io-completion).

## Downloadable Content

Your program can install downloadable content (DLC) for the game and let the user turn it on and off, for example in a menu. Use `rex::xam::IContentManager`, which `TitleRuntime::GetContentManager` returns:

```cpp
#include <rex/logging/log_category.h>
#include <rex/xam/content_manager.h>

rex::xam::IContentManager& content = title.GetContentManager();

if (auto installed = content.InstallContent("downloads/map_pack"); !installed) {
  REXLOG_WARN("{}", installed.error().message);
}

for (const auto& package : content.ListInstalledPackages()) {
  if (auto changed = content.SetContentEnabled(package.data, true); !changed) {
    REXLOG_WARN("{}", changed.error().message);
  }
}
```

| Function | Purpose |
|---|---|
| `InspectPackage` | Reads the name, publisher, picture and title ID of a package file without installing it. |
| `InstallContent` | Installs a package file. It fails if the package belongs to a different game. |
| `ListInstalledPackages` | Lists the packages that were installed with `InstallContent`, including the disabled ones. |
| `SetContentEnabled` | Enables or disables a package for all profiles or for one profile. |
| `OnContentChanged` | Calls your function after a package is installed, deleted, enabled or disabled. The function runs on the thread that made the change. Keep the returned `rex::ScopeGuard`, because destroying it removes the function. Destroy it before the game unloads. |

By default, `InstallContent` extracts the package to the content folder. Set `InstallOptions::extract` to `false` to leave the package file in its place. The user must then keep the file. Packages in the SVOD format must be extracted.

The game does not see a disabled package. The change applies the next time the game lists or opens its content. A choice for one profile has priority over the choice for all profiles.

The SDK saves these choices in `content_state.toml` in the folder of `app.user_root`. See [Saves and Content](../filesystem/filesystem.md#saves-and-content) for the location of the packages.

## Title Workspace

The title workspace is a part of the game memory that the Xbox 360 system library (XAM) uses for the game, for example for lists of saves. The game executable sets its size, which is 384 KiB if the executable contains no value.

You can allocate small blocks of guest memory from it:

```cpp
#include <rex/kernel/guest_allocator.h>

rex::kernel::ITitleWorkspace& workspace = title.GetTitleWorkspace();
REX_TRY(rex::u32 address, workspace.Allocate(256, /*zero=*/true));
// ...
workspace.Free(address);
```

`Allocate` returns an error when the workspace is full. The game uses the same memory, so [allocate guest memory](memory.md#allocating-memory) for anything larger.

## Debug Text of the Title

Many games print text for a debugger. The SDK writes this text to the log at the info level, in the category `kernel`. It supports these sources:

- The kernel functions `DbgPrint`, `XamDbgPrint`, `OutputDebugStringA`, `OutputDebugStringW`, `RtlOutputDebugString`, `RtlDebugTrace` and `RtlDebugPrint`
- The debug print instructions of the console, which are the traps 20 and 26
- Hooks in your program that [log a printf style function](../codegen/hooks.md#logging-a-printf-style-function) of the game

`RtlDebugPrint` writes only messages with a level from 0 to 2.

To give the text its own log category, call `SetCategory` before the game starts:

```cpp
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>

REXLOG_CATEGORY(example, "Debug text of the example title")

rex::Result<void> ExampleApp::OnTitleLaunch(rex::kernel::TitleRuntime& title) {
  title.GetDebugOutput().SetCategory(rex::log::example);
  return rex::Ok();
}
```

Add the category to the logger first. See [Logging](../app/logging.md).

The SDK formats the text as follows:

- Each line of text is one log message. The SDK leaves out empty lines and splits lines that are longer than 1024 bytes.
- The replacement character U+FFFD appears for each byte that is not valid in the selected encoding.

If the log shows wrong characters, set `kernel.debug_text_encoding` to the encoding of the game. Use `shift_jis` for text in code page 932.

To turn the text off, raise the level of the category, such as `log.categories.kernel=warn`. The SDK then does not format the text.

## Kernel Exports

The console provides its functions in three libraries, and each one has its own SDK module:

| Library | SDK module | Contents |
|---|---|---|
| `xboxkrnl.exe` | `rexkernel` | Kernel functions |
| `xam.xex` | `rexxam` | System functions, such as profiles, saves and achievements |
| `xbdm.xex` | `rexxbdm` | Debug functions of development kits |

You can replace an export with your own function. See [Replacing a Kernel Function](../codegen/hooks.md#export-macros). To replace a function that is part of the game, such as `memcpy`, use a [shim](shims.md) or a function hook.

The functions of `rexxbdm` only log the call. Some of them return a fixed value to the game.

To find an export by its number, include `rex/kernel/export.h` and call `FindExportByOrdinal`:

```cpp
#include <rex/kernel/export.h>

const auto* entry =
    rex::kernel::FindExportByOrdinal(rex::kernel::ExportModule::kXAM, 0x01EA);
// entry->name is "XamAlloc".
```

This helps when a log message or a disassembler shows only the number of an import.
