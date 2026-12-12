# Kernel Services

On the Xbox 360, the kernel manages the threads, synchronization objects, files and memory of the game, and the game reaches it by calling functions that the kernel exports. In ReXGlue each of these functions is a kernel export, a host function in `rexkernel`, `rexxam` or `rexxbdm`. The kernel services are the host objects behind the exports. They hold the state that the exports share, such as the table of open handles and the list of guest threads.

`TitleRuntime::Load` creates the kernel services, and they stay valid until `TitleRuntime::Unload`. See [Runtime Lifecycle](lifecycle.md) for both calls, and `TitleRuntime` in the API reference for the call that returns each service.

## Reaching the Runtime

Export bodies and hooks find the runtime in one of two ways:

- `kernel::GetCurrent` returns the runtime that the calling thread belongs to. It works on guest threads and on the host worker threads of the runtime, and aborts on any other thread.
- `REX_RUNTIME()`, the same as `kernel::GetProcessRuntime`, works on any thread. It returns null before `TitleRuntime::Load` has created the services and in `Unload` once the `OnTitleStopped` function has run (see [Settings and Services](lifecycle.md#settings-and-services)).

## Kernel Objects and Handles

A kernel object is a host object that stands for a console kernel object, such as an event, a thread or an open file. The game refers to an object by a handle, a `u32` that the object table assigns. `IObjectTable`, from `TitleRuntime::GetObjectTable`, holds every object and its handles.

### Handles

- A handle is `0xF8000000` (`kHandleBase`) plus four times the slot of the object in the table.
- The pseudo handle `0xFFFFFFFF` stands for the current process and translates to 0. `0xFFFFFFFE` translates to the handle of the calling thread.
- `Add` creates the first handle of an object. `Duplicate`, `Open` and `OpenByName` each create another handle with its own value, and `Close` frees one handle.
- `OpenByName` opens an object by a name that `AddName` registered, ignoring case.
- `Reference` and `Dereference` count pointer references, which keep an object alive after its last handle is closed.
- The table destroys an object when it has no handle, no pointer reference and no pin.

```cpp
auto added = kernel::GetCurrent().GetObjectTable().Emplace<kernel::EventObject>(
    kernel::AddOptions{}, true, false);
if (added) {
  X_HANDLE handle = *added;
}
```

The example creates a manual reset event that starts not signaled, and returns its first handle.

Host code that uses an object for the length of a call pins it. `IObjectTable::Get` returns a pin, an `ObjectPin` or a typed `Pinned<T>`, that keeps the object alive until the pin is destroyed, even if the game closes the last handle in the meantime. An invalid handle, or an object of a type other than `T`, gives an empty pin.

### Resolving a Guest Address

Every console synchronization object starts with an `X_DISPATCH_HEADER`, a small block in guest memory that holds its type and signal state. A game can embed such an object in its own structures and pass its guest address to the `Ke` functions, such as `KeSetEvent` and `KeWaitForSingleObject`, with no handle involved.

`IObjectTable::ResolveObject` takes such an address and returns a pin on the kernel object for it. For an event, a mutant (the kernel name for a mutex), a semaphore or a timer, the first call creates the kernel object. An object created this way has no handle.

When the game calls a `KeInitialize` function on the body of an object that an `NtCreate` function made, the same kernel object is reset. Threads that wait on it stay blocked.

### Object Types

| `ObjectType` | Contents |
|---|---|
| `kEvent`, `kSemaphore`, `kMutant`, `kTimer` | The host primitive of the same name from `rex::platform`. |
| `kFile` | A `filesystem::IFile`. |
| `kNotifyListener` | A host event. |
| `kIOCompletion` | A host semaphore. |
| `kSymbolicLink`, `kModule` | No host primitive. |
| `kThread` | A `ThreadRef`, which refers to a `KernelThread` in the thread registry. |
| `kXAM` | An `IXAMObject` from `object/xam_object.h`, such as an enumerator. |

## Threads

Each guest thread is a host thread. A `KernelThread`, from `rex/kernel/object/kernel_thread.h`, holds the host thread, the guest register state, the guest `X_KTHREAD` block, the guest stack and a PCR, the processor control region that guest code reads through register r13. A `KernelThread` built with a host function instead of a guest start address is a host worker of the runtime, such as `Kernel Dispatch`.

`IThreadRegistry`, from `TitleRuntime::GetThreadRegistry`, holds every `KernelThread`:

- `Launch` takes ownership of a `KernelThread`, starts it and returns its handle.
- `Find`, `FindByHandle` and `All` return `ThreadPin` values that keep a thread alive while you hold them.
- `RegisterFiber` and `FindFiber` track the host fibers that run the guest fiber routines.
- `RegisterThreadNotify` registers the address of an `XTHREAD_NOTIFICATION` block of the game, whose routine runs when a thread starts or ends.

See [Thread List](../appendix/thread-list.md) for every thread of the process.

### Stopping a Thread

A guest thread cannot be ended from outside, because it can hold locks or be inside host code. The runtime requests a stop and waits.

1. `RequestStop` marks the thread. The thread stops at its next call to `CheckStop` or its next alertable wait, a wait that the kernel can interrupt to deliver an asynchronous procedure call. Both throw `ThreadStop` to unwind the thread.
2. If the thread has not stopped after `runtime.terminate_timeout_ms`, the runtime logs a warning and calls `ForceStop` every 5 ms. `ForceStop` makes a thread that is inside recompiled code throw `ThreadStop` immediately. The warning repeats each time the timeout passes again.

Teardown resets the object table, the thread registry and guest memory only after every host thread of a `KernelThread` has left its entry function.

A guest thread moves between these states:

```mermaid
stateDiagram-v2
    [*] --> Suspended : Launch suspended
    [*] --> Running : Launch
    Suspended --> Running : Resume
    Running --> Suspended : Suspend
    Running --> StopRequested : RequestStop
    StopRequested --> Finishing : ThreadStop
    Running --> Finishing : Return or Exit
    Finishing --> Exited : Cleanup
    Exited --> [*]
```

When a guest thread finishes, `KernelThread::Finish` runs the thread notification routines, unless the whole game is ending.

`ITitleExit`, from `TitleRuntime::GetTitleExit`, ends the whole game.

- `TerminateTitle` runs the terminate notifications of the game, then stops and waits for every guest thread.
- `ExitTitle` first reports a `TitleExitReason`, then terminates the game. See [Title Exit](../app/app-lifecycle.md#title-exit).

## Process Model

The console kernel has three processes, and the SDK keeps an `X_KPROCESS` block in guest memory for each. `KernelGuestGlobals` from `rex/kernel/types/thread.h` holds the three blocks and other kernel data. The table shows what a game finds when it reads a process field.

| Process | Type | Differs from the other processes |
|---|---|---|
| Idle | `kXProcTypeIdle` (0) | A `quantum` of `0x7F`, the length of the turn of a thread on a processor. |
| Game | `kXProcTypeUser` (1) | The TLS layout and the default stack size, which come from the executable headers. |
| System | `kXProcTypeSystem` (2) | 32 TLS slots. |

In the `tls_slot_bitmap` of each process, a set bit marks a free TLS slot.

## Kernel Pool

The kernel pool serves `ExAllocatePoolTypeWithTag`, `ExAllocatePoolWithTag`, `ExAllocatePool` and the guest blocks of kernel objects. As on the console it has two descriptors, one for the title and one for the system. Only memory of the title descriptor counts against the [title budget](memory.md#title-budget).

| Pool type | Descriptor |
|---|---|
| 0 | Title when the calling thread belongs to the title process, system otherwise |
| 1 | Title |
| 2 | System |
| Any other | None. The call returns 0. |

- A block of up to `0xFD8` bytes comes from a 4 KiB pool page divided into 32 byte units. The title descriptor counts a page against the budget when it takes one and returns it when every block of the page is free.
- A larger block takes whole pages.

### Guest Blocks of Objects

As on the console, each kernel object has a block in guest memory, an `X_OBJECT_HEADER` followed by the object body.

- The block comes from the kernel pool by the rule for pool type 0. A thread object and its kernel stack follow the creation flag instead. They take the system descriptor with flag 2 and the title descriptor without it.
- XAM enumerator objects take their blocks from the [title workspace](#title-workspace).
- The block of an unnamed object is its body plus 16 bytes. A named object adds the last component of its name and 16 more bytes, and a thread object adds the TLS size of the title process.
- The system heap, which the budget does not count, holds the block of an object type that the console does not have, the PCR and scratch block of each thread, and the internal APCs.
- `NtCreateEvent`, `NtCreateSemaphore`, `NtCreateMutant` and `NtCreateTimer` allocate the block when they create the object. `ObReferenceObjectByHandle` returns the address of the body for their handles.
- The body of a synchronization object starts with an `X_DISPATCH_HEADER` whose wait list is empty, as the console writes it.

## Overlapped Completion and DPCs {#dispatcher}

Two services handle work that the console finishes after the call that starts it.

An overlapped operation is a file or XAM call that returns before its work is done. The game passes an `XOVERLAPPED` block in guest memory, and the kernel later writes the result, the extended error and the length into the block and signals the event in it. `IOverlappedDispatcher` completes these operations:

- `Complete` writes the completion on the calling thread.
- `CompleteDeferred` marks the operation pending and returns. The `Kernel Dispatch` thread then runs the `pre` callback, waits 100 ms, runs the work, writes the completion and runs the `post` callback.
- `Publish` and `Observe` make the completion of a block atomic for host code. `Publish` writes the result and then sets the event. Code that reads a block through `Observe` sees either none of the completion or all of it.
- `CompletionOptions` holds the `result`, an `X_RESULT`, and the optional `extended_error` and `length`. The extended error defaults to the result. The length defaults to 0 on success and `0xFFFFFFFF` on failure.

The file exports complete asynchronous reads and writes in the same way. See [IO Completion](../filesystem/filesystem.md#io-completion) for when a read or write returns `X_STATUS_PENDING`.

A DPC, a deferred procedure call, is a routine that the kernel queues to run later at dispatch IRQL, the interrupt priority level at which the console does not switch threads. Timers and interrupt handlers queue DPCs. `IDPCQueue` manages the queue:

- `Queue` adds a DPC of the game unless it is queued, and returns whether it added it.
- `Remove` removes a queued DPC and returns whether it was queued.
- `Drain` runs the queued DPCs one at a time at dispatch IRQL. It does nothing inside an interrupt or a DPC, on a thread without guest thread state, or while another thread drains.

## Guest Audio

The audio part of `rexkernel` serves the XAudio and XMA kernel exports and passes the frames of the game to the audio system of the app. It does not play sound. See [Guest Audio](../devices/audio.md#guest-audio).

## Downloadable Content

Host code, such as a menu in your program, installs and manages downloadable content packages through `IContentManager` from `rex/xam/content_manager.h`, which `TitleRuntime::GetContentManager` returns.

| Call | Effect |
|---|---|
| `InspectPackage(path)` | Reads the header of a package file. It extracts and writes nothing. Use it to show the user what a file is before the install. |
| `InstallContent(path, options)` | Installs a package into the content tree. It fails for a package of another title. With `InstallOptions::extract` false, the file stays where it is and is mounted each time the game opens the package. |
| `ListInstalledPackages()` | Lists the packages that `InstallContent` installed for the running game, disabled ones included. |
| `SetContentEnabled(data, enabled, xuid)` | Enables or disables one installed package, for the profile `xuid` or for all profiles when `xuid` is empty. |
| `OnContentChanged(fn)` | Calls `fn` after an install, a delete or an enable change, on the thread that made the change. It returns a `ScopeGuard` that removes the function. |

- A flag for a profile overrides the flag for all profiles. A package with neither flag is enabled.
- A disabled package is absent from `ListContent`, `HasContent` and `OpenContent`. The change applies the next time the game lists or opens content.
- The flags are saved in `content_state.toml` under `app.user_root`.
- An SVOD package cannot be installed with `extract` false. The call fails with `kUnsupported`.

## Title Workspace

The title workspace is a range of title memory that XAM uses on behalf of the game, for example for enumerator buffers. `XamAlloc` allocates from it when the game requests workspace memory, and `XamFree` returns memory to it. Host code allocates from it through `ITitleWorkspace`, which `TitleRuntime::GetGuestWorkspace` returns.

- The size comes from the `kXEXHeaderTitleWorkspaceSize` header of the executable. Without the header the workspace is 384 KiB. A size from the header is raised to at least 256 KiB and rounded up to a multiple of 16 KiB.
- `ITitleWorkspace::Allocate` zeroes the block when the caller requests it, and returns an error when the workspace is full.
- A block is sized to the request, rounded up to 16 bytes. The workspace takes the smallest free range that fits, so a freed block can be taken again by a request of the same size.
- `ITitleWorkspace::Free` ignores an address outside the workspace, or one that is not a live block, with a log message.

`XamAlloc` returns one of these results:

| Result | Cause |
|---|---|
| `X_E_SUCCESS` (0) | The block was allocated. |
| `X_E_INVALIDARG` (`0x80070057`) | The out pointer is null. |
| `kXEUnexpected` (`0x8000FFFF`) | The flags select no heap. |
| `kXEOutOfMemory` (`0x8007000E`) | The heap is full. |

`XamAllocEx` takes the same path, or allocates physical memory when bit `0x40000000` of the flags is set.

## Debug Text of the Title

The SDK logs the text that the title prints for a debugger at info level, one message per line with no prefix. The lines go to the `kernel` category unless the title sets another. The text comes from these sources:

- the `DbgPrint` and `XamDbgPrint` exports
- the `OutputDebugStringA`, `OutputDebugStringW`, `RtlOutputDebugString` and `RtlDebugTrace` exports
- the `RtlDebugPrint` export at levels 0 to 2, with the level name and the component before the text, such as `WRN[net]: retry`
- the debug print service traps 20 and 26
- hooks in your program that write to `ITitleDebugOutput`, see [Logging a printf Style Function](../codegen/hooks.md#logging-a-printf-style-function)

`TitleRuntime::GetDebugOutput` returns the `ITitleDebugOutput` of the title. `SetCategory` sends every line to a category of your program, which the logger must have added. Call it before guest threads start, such as in `TitleApp::OnTitleLaunch`:

```cpp
REXLOG_CATEGORY(example, "Debug text of the example title")

rex::Result<void> ExampleApp::OnTitleLaunch(rex::kernel::TitleRuntime& title) {
    title.GetDebugOutput().SetCategory(rex::log::example);
    return rex::Ok();
}
```

- Each thread collects its own line, so the text of two threads never mixes in one message. A line ends at a line feed.
- A trailing carriage return is removed, and an empty line is not logged.
- A line longer than 1024 bytes is logged in parts of at most 1024 bytes. Each part ends on a whole UTF-8 character.
- When a guest thread ends, the SDK logs its unfinished line.
- `kernel.debug_text_encoding` sets the encoding of narrow text, `utf8` or `shift_jis`. For a game whose text is in code page 932, set `shift_jis` at the [title layer](../app/settings.md#layers) in `OnConfigure`. Bytes that are not valid in the encoding are logged as U+FFFD.
- `OutputDebugStringW` converts its text from UTF-16.
- `DbgPrint` and `XamDbgPrint` read the format and its arguments only where the title could read them, and a `%n` conversion stores no count.
- A level above info for the category, such as `log.categories.kernel=warn`, turns the text off. The sources then read no guest memory and format nothing.

## Kernel Exports

A kernel export is a host function that takes the place of a function that the game imports from the console's kernel, XAM or XBDM. The game reaches it through its import table. See [Export Macros](../codegen/hooks.md#export-macros) for the macros that define exports. A shim is a different thing, an SDK function that replaces a library routine of the game (see [Shims](shims.md)).

### Export Tables

`rex/kernel/export.h` declares the export tables of `xboxkrnl`, `xam` and `xbdm` and the calls that search them.

- `ExportEntry` holds the ordinal, the type (`kFunction` or `kVariable`), the name and the host function.
- Each table must be sorted by ordinal, with no ordinal twice. A table that breaks this rule fails to compile.
- `ModuleFromName` accepts the short name (`xam`) or the long name (`xam.xex`).
- `FindByOrdinal` returns the entry of an ordinal.
- `IsNoReturnExport` returns true for the exports that end the calling thread or restart the console.

### XAM and XBDM Exports

The generated code calls every export through its `__imp__` symbol in `rexkernel`. For an XAM or XBDM export that symbol is a forwarder to the body in `rexxam` or `rexxbdm`.

- A hook on an XAM `__imp__` symbol in your program replaces the forwarder.
- A `rexshim_` function that has its body in `rexxam`, such as the `file` shims, forwards in the same way.
- `rexkernel` binds the forwarders in its `Init`, for each of the two libraries that is loaded. `Init` fails and reports the export when a forwarder has no body, a body has no forwarder or two bodies have the same name.
- Without `rexxam`, a call to an XAM export logs an error and leaves `r3` unchanged.
- The XBDM bodies log that the export was called and return a fixed value where the export has one. Without `rexxbdm`, a call to an XBDM export does the same.
