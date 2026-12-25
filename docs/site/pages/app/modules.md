# Modules and Interfaces

The SDK is built from [SDK modules](../reference/glossary.md#sdk-module) that find each other at runtime. This page explains what an SDK module is, how modules reach each other through interfaces, and how the app starts and stops them. An SDK module is not a [DLL module](../reference/glossary.md#dll-module), which is a XEX of the game.

## What a Module Is

A module is an object that implements `rex::IModule` from `rex/module.h`. It has a name and five lifecycle calls, `Connect`, `PreInit`, `Init`, `Shutdown` and `Disconnect`, that the app calls in a fixed order. Most modules live in a shared library that the app loads by name at runtime. The program never links these libraries, so a library can be replaced or left out without a rebuild.

There are three kinds of module:

- A system module is one of the eight modules that an `App` loads at every start. Its library is a system library.
    - `rexfilesystem` provides the filesystem.
    - `rexhid`, `rexapu`, `rexui` and `rexgpu` provide the input, audio, UI and graphics systems.
    - `rexxam`, `rexxbdm` and `rexkernel` provide the XAM, XBDM and kernel parts of the SDK.
- A driver module serves the driver interface of a system. A driver is the host implementation that a system runs, such as SDL3 audio or Vulkan graphics. The system loads the module when its setting lists the driver.
- A code module is a module compiled into your program. The app adds it to the list without loading a library.

The library of a module contains one `REX_DECLARE_MODULE(ModuleClass)` line. The macro exports the functions through which the app creates the module object and lists the interfaces it serves. When a module loads, the app logs one line with its name, its file and its SDK build. The app does not compare builds (see [Versions and Builds](#versions-and-builds)).

## Interfaces

Modules never call each other's classes. Each module serves interfaces, and other code looks up an interface by its name and version. An interface is an abstract class with only pure virtual functions. A module can then change its implementation, and its callers keep working.

### Declaring an Interface

`REX_DECLARE_INTERFACE(Name, version)` from `rex/module.h` starts the definition of a class that derives from `IInterface` and declares `kInterface`, the name and version that a lookup matches. The members you write after the macro are public, and you close the class with `};`.

```cpp
namespace rex::example {
REX_DECLARE_INTERFACE(IExample, 1)
  virtual Result<void> Run() = 0;
};
}  // namespace rex::example
```

The name is the qualified type name, such as `rex::kernel::IObjectTable`, so the class must be in a named namespace. The version is the version of the class layout. A lookup matches both exactly, so a caller built against version 1 never receives a version 2 object. A lookup that finds the name only at other versions stops the program. See [Finding an Interface](#finding-an-interface).

`REX_DECLARE_PRIVATE_INTERFACE(Name, version)` declares an interface that only the app and the kernel can find. The SDK uses private interfaces for calls that code outside the app and the kernel must not make, such as running the frame loop of the UI.

### Finding an Interface

Any code can call `REX_INTERFACE(T)` from `rex/module.h` to get an interface that a module serves, such as `REX_INTERFACE(IAudioSystem)`. It returns null in these cases:

- No module lists the interface. A lookup queries only the modules that list the name with `REX_SERVES` or `REX_SERVES_FROM`. A module must list every interface it serves.
- The app has not connected the modules yet, such as in `App::OnModules` and `App::OnRegisterModules`. The lookup works from `App::OnConfigure` on.
- `rex::Stop` has run.

Each system has a shorter macro that returns the same pointer:

| Macro | Interface | Header |
|---|---|---|
| `REX_AUDIO()` | `rex::apu::IAudioSystem` | `rex/apu/audio_system.h` |
| `REX_FILESYSTEM()` | `rex::filesystem::IFileSystemFactory` | `rex/filesystem/file_system_factory.h` |
| `REX_GRAPHICS()` | `rex::gpu::IGraphicsSystem` | `rex/gpu/graphics_system.h` |
| `REX_INPUT()` | `rex::hid::IInputSystem` | `rex/hid/input_system.h` |
| `REX_UI()` | `rex::ui::IUISystem` | `rex/ui/ui_system.h` |

A lookup that finds the name only at another version stops the program. The log line gives the interface, both versions and the SDK build of the program and of each module:

```
a lookup asked for rex::ui::IUISystem version 6, which is served only at version 7. Rebuild the program and its modules against the installed SDK. builds: host 0.16.0-dev.g1a2b3c4d, rexui 0.16.0-dev.g1a2b3c4d
```

The message means that the program or one of its modules was built against SDK headers that differ from the installed SDK. Rebuild it against the installed SDK.

A lookup of a private interface through `REX_INTERFACE` returns null, whatever the version.

The filesystem, the content manager and the achievement manager belong to the loaded game, not to a module, so `REX_INTERFACE` does not return them. Get them from the `TitleRuntime`, through `REX_RUNTIME()` or the runtime your code receives, such as `REX_RUNTIME()->GetFileSystem()`. See [Runtime Lifecycle](../runtime/lifecycle.md) for when the runtime exists.

The kernel module serves five interfaces that belong to the loaded game.

- `IObjectTable`
- `IThreadRegistry`
- `IModuleRegistry`
- `INotificationBroadcaster`
- `IOverlappedDispatcher`

A lookup of one of them returns the object of the loaded game. It returns null before `TitleRuntime::Load` creates the objects and after `TitleRuntime::Unload` destroys them. Each load creates new objects, so do not keep one of these pointers across an unload.

`REX_INTERFACE` caches each interface it finds. Call it at every use and do not keep the pointer yourself.

- A lookup that finds nothing is not cached, so a later call finds a module that started in between.
- The cache is reset when the app starts or stops its modules, when a module loads or unloads and when the game loads or unloads.
- A module whose `QueryInterface` can return a different object while the app runs calls `rex::detail::ForgetAppInterfaces` after each change.

### Interfaces a Module Serves

A module lists the interfaces it serves, other than `IModule`, with `REX_SERVES` in its class. The macro defines `QueryInterface` to return them. A module that serves an interface from another object, such as a member, lists it with `REX_SERVES_FROM(object, ...)`. The functions that `REX_DECLARE_MODULE` exports read these two members:

```mermaid
flowchart TB
    subgraph lib["Module library"]
        subgraph mod["Module class"]
            served["REX_SERVES"]
            qi["QueryInterface"]
        end
        subgraph exports["REX_DECLARE_MODULE"]
            id["ReXBuildIdentity"]
            enum["ReXEnumerateInterfaces"]
            create["ReXCreateInterface"]
        end
        enum --> served
        create --> qi
    end
    factory["IInterfaceFactory"] -- logs --> id
    factory -- lists --> enum
    factory -- creates --> create
    other["Other modules"] -- Connect --> factory
    code["Any code"] -- REX_INTERFACE --> factory
```

`IInterfaceFactory` is the lookup that the app builds over every loaded module. A module receives it in `Connect`, and `REX_INTERFACE` uses the same lookup. Four interfaces come from the SDK itself and need no module.

- `ISettingsRegistry` is the settings registry.
- `ILogger` is the logger.
- `IUIThread` from `rex/ui_thread.h` runs functions on the UI thread. It works in a program with no window too.
- `IModuleManager` loads, unloads and finds modules while the program runs. See [Loading a Module at Runtime](#loading-a-module-at-runtime).

### Module Names

`rex::ModuleName` from `rex/module.h` is the type of a module name. A name has 1 to 63 characters, which are ASCII letters, digits, `-`, `_` and `.`. A constant with any other text does not compile.

`rex::modules` holds a constant for each module of the SDK, such as `rex::modules::kUI` for `rexui`. Declare the names of your own modules as constants in a header that your program and its modules share:

```cpp
namespace acme {
inline constexpr rex::ModuleName kStorageModule{"acme-storage"};
inline constexpr rex::ModuleName kFastStorageModule{"acme-storage-fast"};
}  // namespace acme
```

### Driver Interfaces

A system that runs one of several implementations declares an interface for them, its driver interface. `REX_MODULE_PREFIX` in that interface gives the module name of the system. The SDK has four, and your own module can declare one in the same way.

| System | Driver interface | Header |
|---|---|---|
| `rexgpu` | `rex::gpu::IGraphicsDriver` | `rex/gpu/graphics_driver.h` |
| `rexapu` | `rex::apu::IAudioDriver` | `rex/apu/audio_driver.h` |
| `rexhid` | `rex::hid::IInputDriver` | `rex/hid/input_driver.h` |
| `rexui` | `rex::ui::IUIDriver` | `rex/ui/ui_driver.h` |

A driver has no lifecycle of its own. It is a module that serves the driver interface, so it finds settings, the logger and other interfaces in `Connect`, and starts and stops in `Init` and `Shutdown`. See [Writing a Driver](../devices/writing-a-driver.md) for what a graphics driver receives from a running game.

## Lifecycle

`App::Init` fills a `rex::Config` from `rex/init.h` and calls `rex::Init`. A program with no `App` can fill the config and call `rex::Init` itself.

| `Config` field | Purpose |
|---|---|
| `core_modules` | The libraries of the [core modules](#core-modules). |
| `core_code_modules` | The code modules that are core modules. |
| `modules` | The module libraries to load after the core modules. |
| `code_modules` | The code modules. They come after the core modules and before the libraries in the list. |
| `on_connected` | A callback that runs after the listed modules connect and before any module inits. An `App` applies its settings sources here. |
| `pre_init` | True to call `PreInit` of the modules above core. False in a [tool run](app-lifecycle.md#tool-runs), which loads no driver. |

Each module starts in three steps. `Connect` looks up the interfaces the module needs. `PreInit` loads the modules that its settings select. `Init` starts the module and can start threads. `rex::Init` finishes each step for every listed module before the next step begins:

```mermaid
sequenceDiagram
    participant A as App
    participant I as rex::Init
    participant S as Systems
    participant D as Drivers
    A->>I: Config
    I->>S: Connect
    I->>A: on_connected
    A->>A: Apply settings sources
    I->>S: PreInit
    S->>I: Load driver
    I->>D: Connect, PreInit, Init
    I->>S: Init
```

1. In the first run, `rex::Init` loads the core modules and connects them in [start order](#start-order). It then adds the code modules, loads the listed libraries and connects them in start order.
2. `on_connected` runs. In an `App`, the command line, the config file and the environment apply in this callback, so the driver settings hold their final values.
3. In the first run, `rex::Init` calls `Init` on the core modules.
4. `rex::Init` calls `PreInit` on every module above core in start order. Each system loads its drivers here, and a driver runs when the call that loads it returns.
5. `rex::Init` calls `Init` on every module above core in start order.

The app stops the modules in two calls:

```mermaid
sequenceDiagram
    participant A as App
    participant I as rex
    participant M as Modules
    A->>I: rex::Stop
    I->>M: Unload loaded game
    I->>M: Shutdown in reverse
    I->>M: Disconnect in reverse
    A->>I: rex::Shutdown
    I->>M: Unload libraries
```

- `rex::Stop` unloads a game that is loaded (see [Title Events](#title-events)), then shuts down and disconnects every module in reverse start order. After it, `REX_INTERFACE` returns null.
- `rex::Shutdown` unloads the libraries and ends the settings and logger sessions.
- `App::Shutdown` calls `rex::Stop`, and the `App` destructor calls `rex::Shutdown`.

A module therefore moves between these states:

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Loaded
    Loaded --> Connected : Connect
    Loaded --> [*] : Connect fails
    Connected --> Connected : PreInit
    Connected --> Initialized : Init
    Initialized --> Connected : Shutdown
    Connected --> Loaded : Disconnect
    Loaded --> [*] : Unload
```

### Start Order {#start-order}

A module declares in its class the interfaces it needs and the modules it starts after, and `rex::Init` orders the modules to match. The core modules are ordered among themselves in the first run, and the modules above core in each run.

- `REX_NEEDS(...)` lists the public interfaces a module cannot run without. The module starts after every module that serves one of them. When neither the SDK, a core module nor another module serves one at its name and version, the module fails to connect with an error that gives the module, the interface and its version.
- `REX_INIT_AFTER(...)` lists interfaces whose modules start before this one when they are loaded. Nothing fails when no module serves one. `rexgpu` lists `IUISystem`. Its `Init` reads the window of the UI.
- `REX_AFTER_MODULE(name, ...)` lists modules by name that start before this one, for an order with no interface between the modules. See [Start After a Named Module](#start-after-a-named-module) for the rules.
- `ISettingsRegistry`, `ILogger`, `IUIThread` and `IModuleManager` come from the SDK, so a need for one of them sets no order. A module that must start after the UI system lists `IUISystem`.
- Modules with no need between them start in the order of the lists in `Config` and in the `App` hooks.
- When the needs form a cycle, `rex::Init` fails with an error that lists each module of the cycle and the interface or the module name it waits on.

Where a module looks up an interface depends on the start order.

- In `Connect`, a lookup finds the interfaces of the SDK and of the modules that started before it. List each interface a module looks up in `Connect` with `REX_NEEDS`.
- From `Init` on, a lookup finds the interfaces of every connected module.

#### Start After a Named Module {#start-after-a-named-module}

A module that lists `REX_AFTER_MODULE(rex::modules::kUI)` starts after the module named `rexui` and shuts down before it. The name is the one the other module gives in `REX_MODULE_NAME`.

```cpp
inline constexpr rex::ModuleName kMyModule{"mymodule"};

class MyModule final : public rex::Module {
 public:
  REX_MODULE_NAME(kMyModule)
  REX_AFTER_MODULE(rex::modules::kUI)
};
```

- The order applies among the modules that start together, the core modules in the first run and the modules above core in each run.
- A name of a module that started earlier, such as a core module listed by a module above core, changes no order and is no error.
- A name that no module has fails `rex::Init` with an error such as `module 'mymodule' starts after module 'rexui', and no module 'rexui' is connected`.
- A core module can list only core modules. The modules above core are not connected when the core modules start.
- A module that is loaded at runtime connects after the listed modules connected. Each name it lists must be the name of a module that is connected by then.
- A module that lists its own name fails with `module 'mymodule' starts after itself`, unless another module has the same name.

### Core Modules {#core-modules}

The modules in `core_modules` and `core_code_modules` are core modules. They load once and stay loaded, connected and initialized until `rex::Shutdown`.

`rex::UnloadToCore` from `rex/init.h` unloads a game that is loaded (see [Title Events](#title-events)), then shuts down and disconnects every module above core. The core modules, the setting values and the open log file stay. The next `rex::Init` closes the libraries of the stopped modules, then starts the modules above core again. It returns an error when its core lists differ from the loaded core. An `App` uses this for a [reload](app-lifecycle.md#reload).

A code module in `core_code_modules` takes the position of the library in `core_modules` with its name. The other core code modules go before the first core module.

## Title Events {#title-events}

A module that serves `rex::kernel::ITitleEvents` from `rex/kernel/title_runtime.h` receives a call when a game launches and when it unloads. List the interface in `REX_SERVES`. `rex::kernel::TitleEvents` implements both events with bodies that do nothing. Derive from it and override the events your module uses.

```cpp
class MyModule final : public rex::Module, public rex::kernel::TitleEvents {
 public:
  REX_MODULE_NAME(kMyModule)
  REX_SERVES(rex::kernel::ITitleEvents)

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    // Set up what the module keeps for this game.
    return rex::Ok();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title,
                     rex::kernel::TitleUnloadReason reason) override {
    // Release what the module holds from the game.
  }
};
```

| Event | Runs | Order of the modules |
|---|---|---|
| `OnTitleLaunch` | In `TitleRuntime::Launch`, after the systems attach the game and before its main thread starts | [Start order](#start-order) |
| `OnTitleUnload` | In `TitleRuntime::Unload`, after every guest thread has stopped and the UI system has detached the game | Reverse start order |

- In both events guest memory is mapped and `REX_RUNTIME()` returns the runtime.
- Both events run on the thread that called `Launch` or `Unload`. In a `TitleApp` it is the UI thread.
- `OnTitleUnload` receives the [unload reason](../runtime/lifecycle.md#unload-reasons).
- Only a module whose `OnTitleLaunch` returned success receives `OnTitleUnload`. A game that loads and unloads with no launch, as in a tool, sends no event. A module that [loads during a game](#loading-a-module-at-runtime) receives `OnTitleLaunch` from `Load`, and a module that unloads during a game receives `OnTitleUnload` from `Unload`, with the reason `kModuleUnload`. In both cases the game keeps running, and so do its threads.
- In a `TitleApp`, the `OnTitleLaunch` hook of the app runs before the modules receive the event, and its `OnTitleUnload` hook runs after them (see [LaunchTitle](app-lifecycle.md#launchtitle)).
- `rex::Stop` and `rex::UnloadToCore` unload a loaded game before any module stops, with the reason `kAppStop` from `rex::Stop` and `kReload` from `rex::UnloadToCore`. `OnTitleUnload` then runs before the `Shutdown` of any module. With a launched game, call both on the UI thread.

See [Frame Events](../devices/graphics.md#frame-events) for a call at the end of each frame.

When `OnTitleLaunch` returns an error, the launch fails with the message "a module failed the title launch" and the text of the error. The modules that launched before receive `OnTitleUnload` with `kLaunchFailed`. The failing module and the modules after it receive no call.

Calls on the runtime from inside an event have these results:

| Call | Inside | Result |
|---|---|---|
| `Launch` | Either event | Returns the error "the title is launching or unloading" and changes nothing. |
| `Unload` | `OnTitleLaunch` | Unloads the game. The modules that launched before receive `OnTitleUnload` with the reason of that call, and the launch fails with "the title was unloaded during the launch". |
| `Unload` | `OnTitleUnload` | Does nothing. |

## System Libraries

An `App` loads these libraries, and their needs give this [start order](#start-order). The first four are [core modules](#core-modules).

1. `rexfilesystem`
2. `rexxam`
3. `rexxbdm`
4. `rexkernel`
5. `rexhid`
6. `rexapu`
7. `rexui`
8. `rexgpu`

See [Binaries and Modules](../appendix/binaries-and-modules.md#system-libraries) for the interfaces each one serves and requires.

- `App::OnModules` receives the libraries above core, `rexhid`, `rexapu`, `rexui` and `rexgpu`. `rexhid` can be removed when the app needs no input.
- The four core libraries always load. To replace one with a module compiled into the program, add the module in `App::OnRegisterCoreModules` with the name of the library. The module takes its position.
- `rexkernel` finds the input, audio, UI and graphics systems when a game loads, not at `Connect`.

## Loading a Module at Runtime {#loading-a-module-at-runtime}

`rex::IModuleManager` loads a module by name while the program runs. Every module receives it in `PreInit`. Other code gets it with `REX_INTERFACE(rex::IModuleManager)`.

| Call | Purpose |
|---|---|
| `Register` | Adds a module compiled into the program under its name. Nothing of it runs before `Load`. |
| `Load` | Loads the registered module or the library of that name, connects it, and calls its `PreInit` and `Init`. |
| `Unload` | Shuts down a module that `Load` started. See [Unloading a Module](#unloading-a-module). |
| `GetInterface` | Returns an interface of one running module by the name of the module, or null. |

- `Load` returns success once the module runs. A second call for the same module returns success and does nothing.
- When `Load` fails, it unloads the modules that this call loaded. A module that a system or another module of the app loaded during the call stays, unless it needs a module that unloads. The code of the unloaded modules stays in memory as after [`Unload`](#unloading-a-module).
- `Load` returns a `kNotFound` error when no registered module and no library has the name.
- Call `Register` and `Load` on the UI thread. Another thread calls them through `IUIThread::RunSynchronous`.
- The first `PreInit` of a run is the earliest point for `Load`. It returns an error inside `Connect`, `Shutdown` and `Disconnect`.
- A module loaded at runtime runs until `Unload` or until the app stops. A registered module must be registered again after a [reload](app-lifecycle.md#reload).

### Unloading a Module {#unloading-a-module}

`Unload` shuts down one module while the program runs. The modules that only this module loaded shut down with it. Call it on the UI thread.

```cpp
if (auto unloaded = REX_INTERFACE(rex::IModuleManager)->Unload(kMyModule); !unloaded) {
  REXLOG_WARN("{}", unloaded.error().message);
}
```

`Unload` returns an error and changes nothing in these cases:

- No running module has the name. The error is `kNotFound`.
- The app started the module as one of its [system libraries](#system-libraries), in `OnRegisterModules` or as a code module. Such a module runs until the app stops.
- Another running module lists an interface of it with `REX_NEEDS`.
- Another module refuses in `CheckModuleUnload`.
- A game launches or unloads.
- The call comes from `PreInit`, `Init`, `Connect`, `Shutdown`, `Disconnect` or a module event.

The code of the module stays in memory for a time after `Unload`, because a guest thread or a posted task can still run in it.

- With no game loaded, the library closes after the UI thread has run the work that was posted before `Unload`.
- With a game loaded, the library closes after the game unloads.
- In a program without a UI system, the library closes when the modules of the app stop.
- A `Load` of the name before that starts the same module again, with `Disconnect`, `Connect`, `PreInit` and `Init`.

After its `Shutdown`, a module has no thread, callback, overlay or dialog left. A guest thread can still call a module that unloaded during a game, and such a call must return without a fault.

#### Module Events {#module-events}

A module that keeps a pointer into a module it does not list in `REX_NEEDS` serves `rex::IModuleEvents` and releases the pointer when that module unloads. List the interface in `REX_SERVES`. Every event runs on the UI thread and has a default body.

| Event | Runs | Purpose |
|---|---|---|
| `CheckModuleUnload` | In `Unload`, before anything changes | Return an error to refuse the unload. |
| `OnModuleLoad` | In `Load`, after the new module started | Start using the module. An error fails the `Load`. |
| `OnModuleUnload` | In `Unload` and in a failed `Load`, before the module shuts down | Release every pointer into the module. `GetInterface` still finds it. |

The modules that load while the app starts send no `OnModuleLoad`. When a `Load` fails during the start, `OnModuleUnload` can run for such a module without an `OnModuleLoad` before it.

### Loading by a Setting

Two functions load the modules that a setting lists. Both take the text of the setting, with names separated by commas.

- `LoadFirst` loads the names in order until one succeeds and returns its interface.
- `LoadAll` loads every name. It returns the interfaces and one error for each name that failed.

This module loads its implementation from a setting named `driver`, and `IStorage` is the driver interface it declares:

```cpp
rex::Result<void> StorageModule::PreInit(rex::IModuleManager& modules) {
  auto loaded = rex::LoadFirst<acme::IStorage>(modules, settings_.driver.Get());
  if (!loaded) {
    return std::unexpected(std::move(loaded.error()));
  }
  storage_ = *loaded;
  return rex::Ok();
}
```

- Each name follows the module name of the system. `fast` in a setting of `acme-storage` loads the module `acme-storage-fast`. When no module has that name, the whole text is tried as a module name.
- An empty text and `none` load nothing, and `LoadFirst` then returns a null interface.
- When `LoadFirst` finds a working module after others failed, each failure logs a warning. When none works, the error holds the failure of every name.
- A module that loads and does not serve the interface counts as a failure. It stays loaded until `Unload` or until the app stops.

## Selecting Drivers

Each system loads its drivers in `PreInit` from its driver setting. The [Settings Reference](../reference/cvars.md#settings) gives the values and the default of each one.

| System | Setting | Drivers that run | When a listed driver does not load |
|---|---|---|---|
| Graphics | `gpu.driver` | The first that loads | `App::Init` fails when none loads. |
| Audio | `apu.driver` | The first that loads | `App::Init` fails when none loads. |
| Input | `hid.drivers` | Every one that loads | Each failure logs a warning. `App::Init` fails when none loads. |
| UI | `ui.driver` | The first that loads | `App::Init` fails when none loads, when the driver has no display and when the window does not open. |

With `none` or an empty text, a system runs with no driver and `App::Init` succeeds. A game then runs with no picture, sound, input or window.

A `TitleApp` loads the drivers that the settings list. An `App` that is not a `TitleApp` loads no driver unless `OnConfigure` or a higher settings layer sets one. At the title layer its `ui.driver` is empty and the other three settings are `none`. See [Layers](settings.md#layers) for the order of the layers.

The module name of a driver is the name of the system, a hyphen and the driver name, such as `rexgpu-xenos-vulkan` for the `xenos-vulkan` graphics driver. See [Binaries and Modules](../appendix/binaries-and-modules.md#driver-modules) for every driver module the SDK builds.

### Changing a Driver While the Program Runs {#changing-a-driver}

A driver setting accepts a new value at any time, and the value applies at the next start or [reload](app-lifecycle.md#reload). To change a driver without waiting for a restart:

| System | Change |
|---|---|
| Audio | Call `Unload` for the running driver, then `Load` for the new one. No sound plays in between. |
| Input | Call `Load` for a driver to add it and `Unload` to remove it. A loaded driver ranks after the drivers that run. |
| Graphics, UI | Write the setting, then call `rex::app::RequestReload()`. A running game ends. `Unload` returns an error for the driver in use. |

`Load` and `Unload` do not change the driver settings. Write the setting too when the next start uses the new driver.

## Where Modules Load From

`rex::Init` loads each module library from the first of these folders that holds the file, on every platform:

1. The folder `rexbase` was loaded from. In an installed SDK this is the folder of the shared libraries.
2. The folder of the executable. When it is the same folder as the first, the app looks there once.

When neither holds the file, the load fails with an error that lists the folders it searched. No setting or environment variable adds a folder.

- The CMake function `rexglue_configure_target` copies the system libraries, every built driver module and the modules of [`rexglue_add_module`](../reference/cmake.md#rexglue_add_module) to the folder of your executable, or with [`LIBRARY_FOLDER`](../reference/cmake.md#library-folder) to a folder beside it. The first search folder finds them there, since `rexbase` is in it too. `EXCLUDE` leaves out the modules it lists, and `NO_COPY` copies nothing.
- An installed SDK puts its shared libraries, module libraries included, in `lib` on Linux and macOS and in `bin` next to `rexglue` on Windows. The loader finds them through `rexbase`, so the executable can be anywhere.

The file name has a postfix for the build configuration, which is `d` for Debug, `rd` for RelWithDebInfo and nothing for Release. A Debug build loads `rexapu-sdl3` from these files:

| Platform | File |
|---|---|
| Windows | `rexapu-sdl3d.dll` |
| Linux | `librexapu-sdl3d.so` |
| macOS | `librexapu-sdl3d.dylib` |

- A missing system library fails `rex::Init` with `module 'rexhid' not found in` and the folders it searched. See [Selecting Drivers](#selecting-drivers) for a missing driver module.
- The loader accepts a module by the names and versions of the interfaces it serves and requires, not by its SDK build. See [Versions and Builds](#versions-and-builds).

## Versions and Builds

The app does not check which SDK build a module comes from. A module loads when it serves `IModule` at the version the app was built with, its name is the name of its library, and every interface it requires is served at the same name and version. A module that requires a version nobody serves fails with "requires X version N". When the name is served at another version, the error gives that version. A module that serves another version of `IModule` fails with a message that gives both versions. A library whose module has another name fails with a message such as `library 'rexapu-mine' serves module 'mine', the names must match`.

The build a library reports is logged at info level, one line for each module with its name, its file and the SDK build, or "unknown build" when the library reports none. When loading or starting the modules fails, and the program and the loaded libraries do not all report the same build, the error ends with a line such as `builds: host 0.13.0-dev.g0b78fa33, rexhid 0.13.0-dev.g0b78fa33, rexhid-sdl3 0.13.0-dev.g351bc94d`, where `host` is the program. The error then shows that the install is only partly updated.

Build your modules and your program with the same compiler, the same standard library and the same build configuration, such as `/MD` or `/MDd` for all of them on Windows. Most interfaces pass standard library types such as `std::string`, `std::vector` and `Result`. The layout of these types differs between compilers, standard libraries and build configurations, and no version number detects that.

A change to an interface itself needs a new version number when it changes a function, the order of the functions or a type passed through it. The loader cannot detect such a change, and a module built against the old layout calls the wrong function or reads the wrong bytes. See [Changing an Interface](../contributing.md#changing-an-interface) for the rule.

## Write a Module

1. Derive a class with a default constructor from `rex::Module`. It gives `Connect`, `PreInit`, `Init`, `Shutdown` and `Disconnect` bodies that do nothing. Override the ones your module uses.
2. In the class body, name the module with `REX_MODULE_NAME` and list the interfaces it serves, other than `IModule`, with `REX_SERVES` (see [Interfaces a Module Serves](#interfaces-a-module-serves)).
3. List the interfaces the module cannot run without with `REX_NEEDS` (see [Start Order](#start-order)).
4. In `Connect`, release what you acquired before you return an error. A module whose `Connect` fails never receives `Disconnect`.
5. In `Shutdown`, reset what `Init` set. The same object starts again after a [reload](app-lifecycle.md#reload).
6. Add `REX_DECLARE_MODULE(ModuleClass)` once in the library.
7. Build the library with [`rexglue_add_module`](../reference/cmake.md#rexglue_add_module), such as `rexglue_add_module(rexapu-mine my_audio.cpp)`. The first argument is the module name. The function sets the file name and copies the library to the folder of your executable.
8. For a driver module, select the driver with its setting, here `--apu.driver=mine`. For any other module, add its name in `App::OnModules`, or load it with `IModuleManager`.

The example is the module of an audio driver named `mine`. The functions of `IAudioDriver` are left out.

```cpp
inline constexpr rex::ModuleName kMyAudioDriver{"rexapu-mine"};

class MyAudioDriver final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  REX_MODULE_NAME(kMyAudioDriver)
  REX_SERVES(rex::apu::IAudioDriver)
  REX_NEEDS(rex::ISettingsRegistry)

  rex::Result<void> Init() override;
  void Shutdown() override;
};

REX_DECLARE_MODULE(MyAudioDriver)
```

See [Audio](../devices/audio.md), [Input](../devices/input.md), [UI](../devices/ui.md) and [Graphics](../devices/graphics.md) for each driver interface.

To add a code module, add it in `App::OnRegisterModules`. Code modules connect after the core modules and before the libraries, and the app never loads or unloads them. To compile a driver into the program, register it in `App::OnConfigure` with `REX_INTERFACE(rex::IModuleManager)->Register`. The setting of its system then finds it by name. The recompiled module of a `TitleApp` joins later. The app adds it at the first `Load`, after the libraries (see [LaunchTitle](app-lifecycle.md#launchtitle)).

```cpp
void MyApp::OnRegisterModules(std::vector<rex::IModule*>& modules) {
  modules.push_back(&my_module_);
}
```
