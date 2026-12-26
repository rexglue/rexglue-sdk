# Writing a Driver

A [driver](../reference/glossary.md#driver) is the host implementation that a [system](../reference/glossary.md#system) runs, such as SDL3 audio or Vulkan graphics. It is a module that serves the driver interface of its system. See [Write a Module](../app/modules.md#write-a-module) for how to write and load one. This page covers what a graphics driver receives from a running game, and the threads a driver runs on.

The graphics, audio, input and UI systems and their drivers exist before the first game launches and after the last one exits, and they hold no reference to a running game. When a game launches, the runtime attaches it to each system. The system then receives the game interfaces it needs, and gives them back when the game exits.

## Driver Start

A driver finds its settings, the logger and other interfaces in `Connect`, as every module does. Its `Init` opens what it needs from the host and returns an error when the host cannot run it. The system then tries the next driver of its setting.

Some host libraries, such as SDL, must run on the thread that created the window. `rex::IUIThread` from `rex/ui_thread.h` runs a function there:

- `RunSynchronous` runs a function on the UI thread and waits for it. It returns false when the function did not run, such as from another thread while no UI system runs.
- `PostTask` queues a function for the UI thread and returns immediately. While no UI system runs, it runs the function before it returns when called on the UI thread, and discards it with a warning when called on another thread. The `Init` of every driver runs before the UI system starts.
- `IsUIThread` returns true on the UI thread.

## Title Attach

`TitleRuntime::Launch` attaches the game to the systems with these interfaces:

| Type | Header | Purpose |
|---|---|---|
| `TitleInfo` | `rex/title.h` | Holds the title ID and the `VideoMode`. |
| `IPhysicalMemory` | `rex/guest.h` | Reads and writes guest physical memory. |
| `IPhysicalWriteWatch` | `rex/guest.h` | Reports writes to watched physical pages. |
| `IGuestInterrupts` | `rex/guest.h` | Starts host threads that can call into the game, raises the graphics interrupt and runs functions of the game as interrupts. |
| `IAchievementRegistry` | `rex/title.h` | Lists the achievements and their icons, and reports unlocks. |

Each system receives only what it uses:

- The graphics system receives `TitleInfo`, `IPhysicalMemory`, `IPhysicalWriteWatch` and `IGuestInterrupts`, and passes them to its driver in `IGraphicsDriver::AttachTitle`.
- The UI system receives `TitleInfo` and `IAchievementRegistry`, for the achievements overlay.
- The audio and input systems receive nothing. The kernel calls them through their public interfaces.

`IGraphicsDriver::DetachTitle` is the last point at which a graphics driver can use the interfaces of the game. A driver that the hooks of a project call from guest threads refuses new calls there, and waits for the running ones before it returns.

Several calls on these interfaces return a `ScopeGuard`, an object from `rex/utility.h` that runs a cleanup function once when it is destroyed. Destroying the guard undoes the call.

## Physical Memory

The Xenos GPU reads and writes memory by physical address, from `0` to `0x1FFFFFFF`, which is the range of `IPhysicalMemory`. See [Physical Memory](../runtime/memory.md#physical-memory) for how physical memory relates to the guest address space.

Calls ignore guest allocation and page protection. A range that ends above `0x20000000` fails with a `kMemory` error, and nothing is read or written.

`CopyToPhysical` notifies the write listeners of the pages it writes (see [Write Watches](#write-watches)). A write through the span that `GetWritablePhysicalSpan` returns notifies nobody.

### Fences

The game and the GPU signal each other through fences, 32 bit values in memory that one side writes and the other side waits on. `StoreRelease32` and `LoadAcquire32` write and read a fence:

- Both are atomic 32 bit accesses in big endian order.
- The address must be 4 byte aligned. A misaligned address returns a `kMemory` error.
- A `LoadAcquire32` that reads the value of a `StoreRelease32` sees every host write that the storing thread made before the store.

## Write Watches

A graphics driver keeps copies of guest memory on the host GPU, such as textures and vertex data. When the game writes that memory, the copies go stale. A write watch reports which pages changed. It calls a listener on the next write to a watched physical page. [Which Writes Call the Listeners](#which-writes-call-the-listeners) lists the writes and the pages that a watch covers.

A driver adds its listener once and then watches ranges:

```mermaid
sequenceDiagram
    participant D as Driver
    participant W as Write watch
    participant G as Guest thread
    D->>W: AddWriteListener
    W-->>D: ScopeGuard
    D->>W: WatchPhysicalWrites
    G->>W: Write to watched page
    W->>D: OnPhysicalWrite
    D-->>W: Range to unwatch
    D->>W: WatchPhysicalWrites
```

1. `AddWriteListener` adds the listener and returns a `ScopeGuard`. Destroying the guard removes the listener. Destroy the guard before the listener object.
2. `WatchPhysicalWrites` watches a range of physical addresses until the next write to it. A range that ends above `0x20000000` is ignored.
3. On a write to a watched page, `OnPhysicalWrite(range, exact)` runs on the writing thread, with the write watch lock held. `range` is in physical addresses and covers whole host pages.
4. The `exact` argument selects one of two cases.

    | `exact` | Meaning | Return value |
    |---|---|---|
    | false | A write hit a watched page. | The largest range around `range` that the listener no longer needs watched, or `{0, 0xFFFFFFFF}` when it needs no range watched. |
    | true | The runtime unwatches exactly `range`, such as after `CopyToPhysical`. | Ignored. |

5. A watch fires once. To watch the range again, the driver calls `WatchPhysicalWrites` after the listener returns.

The Xenos drivers use write watches in two places.

- Shared memory is the driver's copy of guest memory on the GPU. It watches each range after the upload, and its listener marks the written pages for another upload.
- The primitive processor converts index data that the host GPU cannot read as it is. It watches that index data and removes its cached conversions when the data changes.

### Which Writes Call the Listeners

Watches are kept per host page, the size `rex::memory::GetPageSize` returns, and per physical view (see [Physical Memory](../runtime/memory.md#physical-memory)):

- `WatchPhysicalWrites` watches the host pages that cover the range in each of the three views.
- In each view, it watches only the pages whose protection there is read write, and sets their host protection to read only. It records the committed pages the title cannot write there, and a later Protect that makes them writable arms their watch (see below).
- When a host page holds several guest pages, as on macOS arm64, its protection is the combined protection of all the guest pages in it. A host page with any writable guest page is watched, and when its watch fires the page becomes writable again by the same rule.

These writes call the listeners:

- A write through a view address to a watched page faults. The [access violation handler](../runtime/memory.md#access-violation-handler) calls every listener on the writing thread with the physical range of that host page and `exact` false. This covers game code and host writes through `GuestMemory`.
- After the listeners return, the handler unwatches a range in the view that was written, restores write access to it, and resumes the write. The range is the overlap of the ranges the listeners return, extended to cover the written page and limited to the 4 MiB aligned block that holds it.
- `CopyToPhysical` writes the bytes, then calls the listeners once for each view that has a watched page in the range. It passes the host pages that cover the range and `exact` true, and unwatches exactly those pages in that view. A view whose pages in the range were watched while the title could not write them counts as watched.
- Releasing or decommitting pages in a view calls the listeners with the host pages that cover the range and `exact` true, whether or not any page in it is watched.
- Setting pages in a view writable, read with write or write-combine, calls the listeners for the watched pages of that view with `exact` true. A page watched while the title could not write it is not invalidated. Its watch is armed instead, so GPU written data stays valid until the first write after the change, which faults as above.
- Writes through `GetWritablePhysicalSpan`, `StoreRelease32` and other writes through the host mapping at `base + 0x100000000` call no listener.

A watch fires once. After it fires, the page stays unwatched in that view until `WatchPhysicalWrites` covers it again. A page watched in two views fires again on a write through the other view.

### Write Watch Lock

A listener runs with the write watch lock held, and so does code between `LockWriteWatches` and the end of its guard. While a thread holds the lock it must not:

- Call `AddWriteListener`, `WatchPhysicalWrites`, `LockWriteWatches` or `CopyToPhysical`.
- Destroy a listener guard.
- Take another `RankedMutex`.

The lock is a `RankedMutex` of the highest rank, `LockRank::kLeaf`, and is not recursive. A thread may take a `RankedMutex` only when its rank is above every rank the thread holds, and a Debug build reports a lock taken out of order.

`LockWriteWatches` takes the lock until the returned `ScopeGuard` is destroyed. A driver takes it while it changes the state that its listener reads, so no listener runs at the same time.

## Host Threads

Guest code runs only on a thread with a guest thread state and a guest stack, which the kernel creates. A driver thread that calls into the game, for example to raise an interrupt, must be such a thread. Start it with `IGuestInterrupts::StartHostThread(name, fn)`.

- The function receives a `std::stop_token` and returns when a stop is requested.
- The call returns a `Result` that holds a `ScopeGuard`. Destroying the guard requests the stop and waits for the thread to end.

The game registers a graphics interrupt callback, which the GPU calls at each vblank and at some command stream events. `RaiseGraphicsInterrupt(source, cpu)` runs that callback on the calling thread:

- On a thread that `StartHostThread` did not start, it returns a `kRuntime` error.
- It does nothing before the game sets a callback, and nothing while the game is terminating.
- A `cpu` of `0xFFFFFFFF` runs the callback as CPU 2.

`RunInterruptRoutine(address, arguments, cpu)` runs a guest function in the same way, for a game whose hooks replace the code that registers its interrupt callback. It takes at most five arguments and returns a `kRuntime` error when the address is not a function of the game or `cpu` is not a guest CPU. A driver can call it from `IGraphicsDriver::OnVBlank`, which runs on a thread from `StartHostThread`.

## Achievements

`IAchievementRegistry` lists the achievements of the game with their unlock state, returns their icons as PNG data, and calls a function on each unlock. Only the UI system receives it. Project code reaches the achievements through `TitleRuntime::GetAchievementManager`. `Achievement::GetDescription` returns `description` for an unlocked achievement and `unachieved_description` for a locked one.

## Detach

When the game exits, the runtime detaches it from the systems and calls `IGraphicsDriver::DetachTitle`. In `DetachTitle`, destroy every `ScopeGuard` that the game interfaces returned (listener guards, host thread guards and unlock callback guards). The detach waits for them with no time limit, and a guard that is kept blocks the unload. Memory spans from `IPhysicalMemory` are invalid after the detach.
