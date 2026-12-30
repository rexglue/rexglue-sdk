# Runtime

The runtime is the part of the SDK that runs a game. It maps the memory of the game, loads the game executable, connects the game to graphics, audio, input and the UI, and starts the main thread of the game. The class `rex::kernel::TitleRuntime` represents it.

An app class that derives from `rex::app::TitleApp` creates the runtime and calls it for you. Projects from `rexglue init` work this way. Use this page to run your own code at the right moment, to reach the loaded game, or to use the runtime without `TitleApp`.

## Accessing the Runtime

Include `rex/kernel/title_runtime.h` and call `REX_RUNTIME()` to get the runtime of the loaded game. You can call it from any thread:

```cpp
#include <rex/kernel/title_runtime.h>

if (auto* title = REX_RUNTIME()) {
  rex::u32 title_id = title->GetTitleID();
}
```

`REX_RUNTIME()` returns null when no game is loaded. Check the pointer in code that can run at such a time, such as a UI callback.

The runtime gives access to the services of the loaded game:

| Function | Returns | More information |
|---|---|---|
| `GetGuestMemory` | Memory of the game | [Guest Memory](memory.md) |
| `GetFileSystem` | Files of the game | [Filesystem](../filesystem/filesystem.md) |
| `GetContentManager` | Saves and downloadable content | [Downloadable Content](kernel.md#downloadable-content) |
| `GetAchievementManager` | Achievements | [API Reference](../reference/api.md) |
| `GetObjectTable`, `GetThreadRegistry` | Kernel objects and threads of the game | [Kernel Services](kernel.md) |
| `GetDebugOutput` | Output for the debug text of the game | [Debug Text of the Title](kernel.md#debug-text-of-the-title) |
| `GetTitlePaths`, `GetRuntimeSettings`, `GetKernelSettings` | Settings of the scopes `title`, `runtime` and `kernel` | [Settings](../app/settings.md) |

The services exist from `Load` until `Unload`, and each load creates new ones. Do not keep a reference to a service after the game unloads.

### Interfaces of the Loaded Game

You can get some of the services with `REX_INTERFACE`, such as `rex::kernel::IObjectTable` and `rex::kernel::IThreadRegistry`. It returns null for them when no game is loaded. See [Other Interfaces](../modules/index.md#other-interfaces) for the list and the headers.

## Stages

Three functions of `TitleRuntime` control a game from start to end:

| Function | Purpose |
|---|---|
| `Load` | Maps the memory, mounts the game files and loads the executable. No code of the game runs. |
| `Launch` | Connects the game to the systems of the app and starts its main thread. |
| `Unload` | Stops all threads of the game and frees its memory. |

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Empty
    Empty --> Loaded : Load
    Loaded --> Running : Launch
    Loaded --> Empty : Launch fails
    Loaded --> Empty : Unload
    Running --> Empty : Unload
```

Only one game can be loaded at a time. After `Unload`, the same `TitleRuntime` can load a game again.

## Running Code During the Lifecycle

You can run code in your app class, in a [module](../modules/creating-modules.md#use-another-module) or in a class that you derive from `rex::kernel::RecompiledModule`, which represents the recompiled code of the game. The SDK calls these functions in the following order:

| Function | Class | When the SDK calls it |
|---|---|---|
| `AttachTitle` | `rex::kernel::RecompiledModule` | At the end of `Load`. |
| `OnTitleLaunch` | `rex::app::TitleApp` | After `Load` and before `Launch`. |
| `OnTitleLaunch` | `rex::kernel::ITitleEvents`, in each module | During `Launch`, after graphics, audio, input and the UI are connected and before the main thread of the game starts. |
| `OnTitleUnload` | `rex::kernel::ITitleEvents`, in each module | During `Unload`, after all threads of the game stop. |
| `OnTitleUnload` | `rex::app::TitleApp` | During `Unload`, after `OnTitleUnload` of all modules. |
| `DetachTitle` | `rex::kernel::RecompiledModule` | During `Unload`, after `OnTitleUnload` of the app class. The SDK calls it only if `AttachTitle` succeeded. |

You can access the memory of the game in all of these functions. In `DetachTitle`, `REX_RUNTIME()` returns null, so use the `TitleRuntime` that the function receives.

`AttachTitle` can return an error to cancel the load, and both `OnTitleLaunch` functions can return an error to cancel the launch. If `OnTitleLaunch` of a module returns an error, the SDK calls `OnTitleUnload` only for the modules whose `OnTitleLaunch` succeeded before it.

To use your own class for the recompiled code, create a static instance of it with the image from `GetRecompiledModule().GetImage()`. Pass this instance to the constructor of `TitleApp` instead of `GetRecompiledModule()`.

Do not start another game from a title event. A call to the runtime from `OnTitleLaunch` or `OnTitleUnload` of a module has this effect:

| Call | In `OnTitleLaunch` | In `OnTitleUnload` |
|---|---|---|
| `Launch` | Returns an error. | Returns an error. |
| `Unload` | Unloads the game, and the launch fails. | Does nothing. |

See [Game Events](../modules/module-lifecycle.md#game-events) for modules, [App Lifecycle](../app/app-lifecycle.md#launchtitle) for the app class and [Loading the Generated Code](../codegen/generated-code.md#the-init-file) for `GetRecompiledModule`.

## Load

`Load` prepares the game in these steps:

1. Map the guest memory and create the [kernel services](kernel.md).
2. Mount the game files as `game:`. The files come from `title.game_root` or from the source that you pass to `TitleRuntime::SetGameSource`. [VFS overlays](../filesystem/filesystem.md#vfs-overlays) go on top.
3. Select the recompiled code and compare it with the game executable.
4. Register the recompiled functions and the DLLs of the game.
5. Load the executable that `title.entry` selects.
6. Call `AttachTitle` of the recompiled code.

If a step fails, `Load` returns an error and leaves the runtime empty.

### Matching the Executable

Recompiled code works only with the executable that it was built from. To check this, `Load` compares section digests. The section digest is a hash of the image sections, and the security header of the XEX file contains it. Codegen writes the digest of the original executable into the generated code.

If the digests differ, `Load` fails before any code of the game runs. If a title update patch is next to the executable, such as `default.xexp` next to `default.xex`, `Load` uses the digest of the updated executable.

In a project with [variants](../codegen/variants.md), the digest selects the variant. `Load` writes the name of the variant, the media ID and the disc number to the log.

`Load` skips the comparison when the generated code contains no digest. This is the case for code from an ELF file or from an earlier SDK.

### Module Loading

A game can contain DLLs in addition to its main executable. When the game loads a DLL, the runtime connects it to the recompiled code that your project contains for that file. The DLL must match the recompiled code in the same way as the main executable.

An executable can import functions from another XEX file of the game. The runtime searches for that file in the folder of the executable. If the file is in a different folder, add its path to `title.imports`.

### Tool Mode

A runtime without recompiled code loads in tool mode. It mounts the game files and loads the executable, but it cannot run the game. Tools use this mode to read a XEX file. To load in tool mode, do not call `SetRecompiledImageSelector`, which the [example](#using-the-runtime-without-titleapp) below uses.

## Launch

`Launch` connects the game to the systems of the app, calls `OnTitleLaunch` of the modules and starts the main thread of the game. It returns as soon as the thread runs and does not wait for the game to end.

`Launch` needs the UI system, which can run without a window. Graphics, audio and input are optional. If audio fails to start, the SDK logs a warning and the game runs without sound.

From the start of the main thread until `Unload`, you cannot change settings with the [`kLockedInGame`](../app/settings.md#traits) restriction.

If `Launch` fails after it begins to connect the systems, it unloads the game.

### Interfaces for the Systems

The graphics and UI systems need access to parts of the game. At launch, the runtime passes them these types:

| Type | Header | Purpose | Received by |
|---|---|---|---|
| `rex::TitleInfo` | `rex/title.h` | Contains the title ID and the video mode. | Graphics, UI |
| `rex::IPhysicalMemory` | `rex/guest.h` | Reads and writes [physical memory](memory.md#physical-memory). | Graphics |
| `rex::IPhysicalWriteWatch` | `rex/guest.h` | Reports [writes to physical memory](memory.md#write-watches). | Graphics |
| `rex::IGuestInterrupts` | `rex/guest.h` | Raises the graphics interrupt and starts host threads that can call functions of the game. | Graphics |
| `rex::IAchievementRegistry` | `rex/title.h` | Lists the achievements and reports unlocks. | UI |

The graphics system passes its interfaces to the graphics module in `IGraphicsDriver::AttachTitle`. If you write a [graphics module](../devices/graphics.md), keep what you need there and release all of it in `IGraphicsDriver::DetachTitle`. This includes memory spans and every `rex::ScopeGuard` that the interfaces return. `Unload` waits without a time limit until all of these guards are destroyed.

The audio and input systems receive nothing at launch.

## Unload

`Unload` disconnects the UI, stops the threads of the game and calls the `OnTitleUnload` functions. It then disconnects graphics and audio and frees the memory of the game.

- Call `Unload` on the UI thread if the game was launched. A Debug build checks this.
- `Unload` waits until every thread of the game stops. See [Stopping a Thread](kernel.md#stopping-a-thread).
- `Unload` does nothing if no game is loaded.
- The destructor of `TitleRuntime` unloads the game.

### Unload Reasons {#unload-reasons}

`Unload` takes a `rex::kernel::TitleUnloadReason`, which the modules receive in `OnTitleUnload`:

| Reason | Name in logs | Meaning |
|---|---|---|
| `kTitleExit` | `title_exit` | The program unloads the game, such as after the game ends. |
| `kRestart` | `restart` | The game [restarts](../app/app-lifecycle.md#restarting-the-game) in the same process. |
| `kReload` | `reload` | The app [reloads](../app/app-lifecycle.md#reload). |
| `kAppStop` | `app_stop` | The app stops. |
| `kLaunchFailed` | `launch_failed` | The launch failed after the game loaded. |
| `kModuleUnload` | `module_unload` | The module that receives the event [unloads](../modules/module-lifecycle.md#unloading), and the game continues to run. |

`TitleApp` selects the reason for you. If you call `Unload` yourself, pass the reason that applies. Do not pass `kModuleUnload`, which is only for `IModuleManager::Unload`.

To write the reason to a log, call `rex::kernel::GetTitleUnloadReasonName`.

## Using the Runtime Without TitleApp

An app class that derives from `rex::app::App` can run a game itself. Add a `TitleRuntime` to the class and make the calls:

```cpp
#include <rex/app/app.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_runtime.h>

#include "generated/default/mygame_init.h"

class MyApp final : public rex::app::App {
 public:
  MyApp() : App("mygame") {}

 protected:
  rex::Result<void> OnInit() override {
    REX_TRY_VOID(title_.SetRecompiledImageSelector(
        [](const rex::kernel::RecompiledImageQuery&) -> rex::Result<rex::kernel::IRecompiledImage*> {
          return &GetRecompiledModule();
        }));
    REX_TRY_VOID(title_.Load());
    exit_guard_ = title_.OnTitleExit(
        [](rex::kernel::TitleExitReason) { rex::app::RequestShutdown(0); });
    return title_.Launch();
  }

  void OnShutdownBegin() override { title_.Unload(rex::kernel::TitleUnloadReason::kAppStop); }

 private:
  rex::kernel::TitleRuntime title_;
  rex::ScopeGuard exit_guard_;
};

REX_CONSOLE_APP(MyApp)
```

`GetRecompiledModule` comes from the [generated code](../codegen/generated-code.md#the-init-file) of your project. If you use your own class derived from `RecompiledModule` and it overrides `Init`, start the instance in `OnInit` as well. Pass it to `Register` on `rex::IModuleManager`, and then call `Load` with its name.

`Load` calls the image selector to get the recompiled code. The selector receives the section digest of the executable, so a project with several builds of a game can choose between them.

The function that you pass to `OnTitleExit` runs when the game ends on its own. It runs on the thread that ended the game. Do not call `Unload` or destroy the guard inside the function. Request a shutdown or post the work to the UI thread instead.

`OnTitleExit` returns a `rex::ScopeGuard`. Keep it until `Unload`, because destroying it removes the function. Register the function again after each `Load`.

An app class that derives from `App` runs without graphics, audio, input and a window by default. Select them in the [settings](../modules/index.md#host-modules).

## Programs Without an App Class

A program without an app class can use the settings, the log, the filesystem and your own modules. It cannot run a game, because the kernel module needs an app class to start.

Fill a `rex::Config` from `rex/init.h` and pass it to `rex::Init`:

```cpp
#include <rex/init.h>
#include <rex/logging/log_category.h>

#include "storage.h"

int main() {
  rex::Config config;
  config.core_modules = {rex::modules::kFilesystem};
  config.modules = {foo::kFileStorage};

  if (auto started = rex::Init(config); !started) {
    REXLOG_ERROR("{}", started.error().message);
    rex::Shutdown();
    return 1;
  }

  const auto saved = REX_INTERFACE(foo::IStorage)->Save("greeting", "hello");
  rex::Shutdown();
  return saved ? 0 : 1;
}
```

This program uses the storage module from [Creating Modules](../modules/creating-modules.md). In `core_modules`, list the modules that stay loaded until the program ends, such as `rexfilesystem`. List all other modules in `modules`. To add a module that is compiled into the program, use `code_modules`.

`rex::Init` does not read a config file, the environment or the command line. To apply settings before the modules start, set `config.on_connected` to a function that writes them with `REX_SETTINGS()`.

## Troubleshooting

| Error message or problem | Solution |
|---|---|
| `Entrypoint XEX game:\default.xex was not found` | Set `title.game_root` to the folder, package or disc image of the game. If the executable has a different name, set `title.entry`. |
| `the game executable ... does not match the recompiled code` | Use the game files that the project was built from, or run codegen again with your files. |
| `no variant has the section digest ...` | See [Troubleshooting](../codegen/variants.md#troubleshooting) under Variants. |
| `another runtime is active` | Unload the running game before you load another one. |
| `memory init failed` | See the previous error in the log. On Linux on aarch64, the SDK build must match the [page size of the host](memory.md#address-translation). |
| `Unresolved import of ordinal ... from ...` | The game calls a function that neither the SDK nor a loaded DLL implements. If the function is in another XEX file of the game, add the file to `title.imports`. |
| `Variable import ... not implemented` | The game imports a kernel variable that the SDK does not implement. A later crash at an address such as `0xD123BEEF` means that the game used the variable. The three digits after `D` are the import number in hexadecimal, `0x123` in this example. |
| `Recompiled module '...' was built from another executable` or `Recompiled module '...' layout does not match loaded XEX` | The DLL in the game files is not the one that the project was built from. Use the original game files, or run codegen again with your files. |
| `the kernel was given no controls` | The program loads `rexkernel` without an app class. Derive a class from `App` or `TitleApp`. |
