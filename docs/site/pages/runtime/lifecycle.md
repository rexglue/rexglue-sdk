# Runtime Lifecycle

`rex::kernel::TitleRuntime`, declared in `rex/kernel/title_runtime.h`, is the object that runs a game. The runtime maps guest memory, creates the kernel services, loads the XEX, connects the game to the systems of the app and starts its main thread. It has three calls, `Load`, `Launch` and `Unload`.

A `TitleRuntime` is constructed empty. `TitleRuntime::SetImageSelector` gives it the function that `Load` calls to select the recompiled code, an `IRecompiledImage` that a `RecompiledModule` serves (see [The Init File](../codegen/generated-code.md#the-init-file)). Only one `TitleRuntime` can be loaded at a time. `TitleApp::LaunchTitle` calls `Load` and `Launch`, and `TitleApp::UnloadTitle` calls `Unload`. A tool that only inspects a game calls `Load` and never `Launch`.

`Launch` returns as soon as the main thread of the game runs. It does not wait for the game to exit. To learn that the game ended, register a function with `TitleRuntime::OnTitleExit` after `Load`. The function runs on the thread that ended the game. Post the work to your own thread from it. Destroying the returned guard removes the function. Keep the guard until `Unload`.

A program that derives from `TitleApp` writes none of this. `TitleApp::LaunchTitle` makes the calls and passes the exit to `TitleApp::OnTitleExit` on the UI thread (see [App Lifecycle](../app/app-lifecycle.md#launchtitle)). The example shows the calls for a program without `TitleApp`.

```cpp
rex::Result<void> RunTitle(rex::kernel::RecompiledModule& code) {
  rex::kernel::TitleRuntime title;
  REX_TRY_VOID(title.SetImageSelector(
      [&code](const rex::kernel::ImageQuery&) -> rex::Result<rex::kernel::IRecompiledImage*> {
        return &code;
      }));
  REX_TRY_VOID(title.Load());
  auto exit_guard = title.OnTitleExit([](rex::kernel::TitleExitReason) {
    // The game ended. Wake the loop below.
  });
  REX_TRY_VOID(title.Launch());
  // ... run the UI loop until the exit function ran or the user quits ...
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  return rex::Ok();
}
```

The selector of `TitleApp` adds the module to the module group on its first call, and the module connects and inits before `Load` goes on. A program without `TitleApp` lists a module that needs its `Init` in `rex::Config::code_modules`.

A failed `Load` leaves the runtime empty. After `Unload`, the same object can load again:

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Empty
    Empty --> Loaded : Load
    Loaded --> Running : Launch
    Loaded --> Empty : Unload
    Loaded --> Empty : Launch fails
    Running --> Empty : Unload
```

## Load

`Load` prepares the game without running any of its code. A runtime with no image selector runs in tool mode, which tools such as `rexglue` use to read a XEX. Tool mode skips steps 2 to 5, 7 and 8. Selected code with no recompiled functions skips steps 3 and 4.

1. `Load` sets up the machine.
    - It maps guest memory and applies `runtime.title_memory_mb`, the cap on the memory that the game can commit.
    - It creates the kernel services and the kernel modules `xboxkrnl.exe`, `xam.xex` and `xbdm.xex`. A kernel module is the host object that stands for a library of the console that a XEX imports from.
    - It mounts the game files as `game:`. They come from the game source set with `TitleRuntime::SetGameSource`, or else from `title.game_root`. The folder of `title.game_vfs_overlay` and the VFS overlays of `TitleRuntime::SetVFSOverlays` go on top (see [Filesystem](../filesystem/filesystem.md#vfs-overlays)).
    - With no game source and an empty `title.game_root`, `Load` logs a warning and mounts nothing.
2. `Load` selects the recompiled code. It reads the section digest, a hash of the image sections that the XEX security header holds, from the executable that `title.entry` gives under `game:`. When the title update patch beside it exists, the digest is that of the executable with the title update applied. The patch is the executable name with `p` appended, such as `default.xexp` beside `default.xex`. `Load` passes it to the image selector in an `ImageQuery`, and the selector returns the `IRecompiledImage` to load. An empty `title.entry` or a missing executable gives a digest of zero bytes. In a project with [variants](../codegen/variants.md), the selector of `TitleApp` returns the variant with the same digest, and `Load` logs the variant with the media ID and disc of the executable.
3. `Load` checks that the game executable is the one the code was recompiled from. It compares the digest with the one codegen wrote into the `PPCImage` of the selected code, and a different digest fails `Load` before step 4. An executable that cannot be read fails `Load` when the code holds a digest. For code with no digest, such as code recompiled from an ELF file or with an earlier SDK, `Load` compares nothing.
4. `Load` fills the [function table](../codegen/generated-code.md#function-table), which maps each guest function address to its recompiled function.
5. `Load` registers the [DLL modules](../reference/glossary.md#dll-module) of the project. Registration stores, for each DLL module, the guest path under which the game loads it and the host library that holds its recompiled code. An empty host library name means that the code is linked into the executable. When the game later calls `XexLoadImage` with that path, the runtime binds that library (see [Module Loading](#module-loading)).
6. `Load` loads the executable that `title.entry` gives under `game:`, `game:\default.xex` by default. An empty `title.entry` loads no executable.

    When a XEX imports from another XEX of the game, the module registry looks for that library among the loaded binaries, then in the folder of the importing XEX. A library that is in another folder must be listed in `title.imports`. The setting holds paths under `game:`, separated by `|`.
7. If the image uses the shim heap, `Load` creates it with the size from `runtime.heap_size_mb`. See [Shims](shims.md#shim-heap).
8. `Load` calls `IRecompiledImage::AttachTitle` with the runtime. An error from it fails `Load`.

Loading the executable in step 6 does the following:

- It maps the data sections and resolves the imports. Code and read only data sections stay read only unless `runtime.writable_code_segments` is set.
- It reads the stack size, the TLS layout and the title workspace size from the executable headers.
- It writes the kernel variables `ExLoadedImageName` and `ExLoadedCommandLine`.
- It starts the `Kernel Dispatch` thread.
- It loads the achievements of the game.

A failed `Load` unmaps everything. `Load` fails in these cases:

- Another runtime is loaded, the `rexkernel` SDK module is not running or the `rexxam` SDK module is not loaded.
- Guest memory cannot be mapped, or the function table cannot be filled.
- The executable is missing, with the message "Entrypoint XEX game:\default.xex was not found".
- The game executable has another section digest than the recompiled code, with the message "the game executable game:\default.xex does not match the recompiled code" followed by both digests.
- The image selector returns an error or no code, or `AttachTitle` returns an error. In a project with variants, the selector of `TitleApp` fails when no variant has the digest of the executable, when the digest cannot be read, and when an earlier `Load` in the same run of the app selected another variant, including a `Load` that failed after the variant module started. See [Troubleshooting](../codegen/variants.md#troubleshooting) under Variants.
- The executable fails to load, or the shim heap cannot be created.

### Module Loading

Loading an image binds its imports from `xboxkrnl`, `xam` and `xbdm` to the kernel exports. An import from another library is bound at its first call, to the export of the loaded binary with that name.

- A kernel variable import that the SDK does not implement gets the marker value `0xDnnnBEEF`, where `nnn` is the low 12 bits of the ordinal, and the load logs the warning "Variable import ... not implemented". A crash at an address of that form points at a read through such an import.
- A call through an import that no export table and no registered library implements stops the process with "Unresolved import of ordinal" and the library name.

At runtime, the game loads DLL modules with `XexLoadImage`. The export calls `IModuleRegistry::LoadUserModule`, which loads a XEX or ELF image and binds the recompiled library that `register_modules` registered for it. The binding fails when the base address or image size of the XEX differs from the `PPCImage` of the library, or when the library holds a section digest and the XEX has another one.

## Launch

`Launch` connects the loaded game to the systems of the app and starts it. It takes no arguments. The `rexkernel` SDK module received the system interfaces when `App::Init` connected the SDK modules. `Launch` fails when the app serves no UI system. Graphics, input and audio are optional, and the game runs without the ones that are missing.

```mermaid
sequenceDiagram
    participant R as TitleRuntime
    participant A as Guest audio
    participant G as IGraphicsSystem
    participant U as IUISystem
    participant M as SDK modules
    participant T as Main thread
    R->>R: Give XAM UI and input
    R->>A: Start
    R->>G: AttachTitle
    R->>G: Route GPU block
    R->>U: AttachTitle
    R->>M: OnTitleLaunch
    R->>T: Create suspended
    R->>R: Freeze kLockedInGame
    R->>T: Resume
    R->>R: Start Title Monitor
```

1. `Launch` gives XAM the UI and input systems and the language of the game.
2. It starts guest audio, which has three parts. The render client slots serve the XAudio exports, the `Audio Worker` thread calls the audio callbacks of the game, and the XMA decoder decodes compressed audio. A failure here logs a warning and the game runs without audio.
3. It attaches the game to the graphics system with the interfaces listed in [Title Attach](../devices/writing-a-driver.md#title-attach) and routes the GPU register block to it.
4. It attaches the game to the UI system with the title information.
5. It calls `OnTitleLaunch` of every SDK module that serves `ITitleEvents`, in start order (see [Title Events](../app/modules.md#title-events)).
6. It creates `Main XThread` at the start address of the entrypoint, suspended.
7. It freezes the [`kLockedInGame`](../app/settings.md#traits) settings, then resumes the thread.
8. It starts `Title Monitor`. That thread reports a normal exit when the main thread returns.

If an attach, an `OnTitleLaunch` or the thread creation fails, `Launch` unloads the game with the reason `kLaunchFailed` and returns the error.

## Unload

`Unload` reverses `Launch`, then frees guest memory:

```mermaid
sequenceDiagram
    participant R as TitleRuntime
    participant U as IUISystem
    participant T as Guest threads
    participant M as SDK modules
    participant G as IGraphicsSystem
    participant A as Guest audio
    R->>U: DetachTitle
    R->>T: Terminate
    R->>R: Join Title Monitor
    R->>R: Thaw kLockedInGame
    R->>R: Stop threads
    R->>M: OnTitleUnload
    R->>R: Call OnTitleStopped
    R->>R: Detach recompiled code
    R->>G: Detach GPU block
    R->>G: DetachTitle
    R->>A: Shut down
    R->>R: Detach XAM
    R->>R: Destroy services
    R->>R: Free guest memory
```

- `Unload` waits for every guest thread to stop. See [Stopping a Thread](kernel.md#stopping-a-thread).
- After a launch, `Unload` must run on the UI thread. On another thread, a Debug build stops with the assertion "Unload runs on the UI thread".
- `Unload` does nothing when no game is loaded, and when it is called during an `Unload` of the same runtime. The destructor of `TitleRuntime` calls it with `kAppStop`.
- The SDK modules that serve `ITitleEvents` receive `OnTitleUnload` once every guest thread has stopped, in reverse start order (see [Title Events](../app/modules.md#title-events)).
- A function registered with `TitleRuntime::OnTitleStopped` runs after those modules, before the drivers detach, on the thread that called `Unload`. Guest memory is mapped and the service calls work inside it. `Unload` removes the function after the call. Register it again after each `Load`. `TitleApp` registers one and passes the call to `OnTitleUnload` (see [UnloadTitle](../app/app-lifecycle.md#unloadtitle)).
- `IRecompiledImage::DetachTitle` of the code that `Load` selected runs after that function, with guest memory mapped, only when `AttachTitle` succeeded. `REX_RUNTIME()` returns null inside it. Use the runtime it receives.

### Unload Reasons {#unload-reasons}

`Unload` takes a `kernel::TitleUnloadReason` from `rex/kernel/title_exit.h`. A program that calls `Unload` itself passes the reason that applies. The SDK modules that serve `ITitleEvents` receive it in `OnTitleUnload`.

| Reason | Name | Meaning | `TitleApp` passes it from |
|---|---|---|---|
| `kTitleExit` | `title_exit` | The program unloads the game, such as after the game exited. | `UnloadTitle` |
| `kRestart` | `restart` | The game restarts in the same process. | A [restart of the game](../app/app-lifecycle.md#restarting-the-game) |
| `kReload` | `reload` | The app stops for a [reload](../app/app-lifecycle.md#reload). | `Shutdown`, when it accepted a reload |
| `kAppStop` | `app_stop` | The app stops, or a loaded `TitleRuntime` is destroyed. | `Shutdown`, in every other case |
| `kLaunchFailed` | `launch_failed` | The launch failed after the game loaded. | `LaunchTitle` |
| `kModuleUnload` | `module_unload` | The module that receives the event unloads, and the game keeps running. | Never. [`IModuleManager::Unload`](../app/modules.md#unloading-a-module) passes it. |

`kernel::GetTitleUnloadReasonName` returns the name for a log line, and `unknown` for a value outside the enum.

## Settings and Services

See `TitleRuntime` in the API reference for every call.

- The service calls such as `GetObjectTable` and `GetFileSystem`, and `FindFunction`, work from `Load` on, without a launch, and stay valid until `Unload`.
- `REX_RUNTIME()` returns the loaded runtime from any thread, or null. It is non null from the end of the first step of `Load` until `Unload` has run the `OnTitleUnload` events of the modules and the `OnTitleStopped` function. Check the pointer in code that can run outside that span, such as a UI callback.
- `GetTitlePaths`, `GetRuntimeSettings` and `GetKernelSettings` return the settings classes of the `title`, `runtime` and `kernel` scopes.
