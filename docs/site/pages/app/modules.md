# Modules and Interfaces

The SDK is built from [SDK modules](../reference/glossary.md#sdk-module) that find each other at runtime. This page explains what an SDK module is, how modules reach each other through interfaces, and how the app starts and stops them. An SDK module is not a [DLL module](../reference/glossary.md#dll-module), which is a XEX of the game.

## What a Module Is

A module is an object that implements `rex::IModule` from `rex/module.h`. It has a name and four lifecycle calls, `Connect`, `Init`, `Shutdown` and `Disconnect`, that the app calls in a fixed order. Most modules live in a shared library that the app loads by name at runtime. The program never links these libraries, so a library can be replaced or left out without a rebuild.

There are three kinds of module:

- A system module is one of the eight modules that an `App` loads at every start. Its library is a system library.
    - `rexfilesystem` provides the filesystem.
    - `rexhid`, `rexapu`, `rexui` and `rexgpu` provide the input, audio, UI and graphics systems.
    - `rexxam`, `rexxbdm` and `rexkernel` provide the XAM, XBDM and kernel parts of the SDK.
- A driver module is a shared library that provides drivers. A driver is the host implementation that a system runs, such as SDL3 audio or Vulkan graphics. The app loads a driver module only when a setting selects one of its drivers.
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
- The app has not connected the modules yet. This includes `App::OnConfigure`, where the `App` getters such as `GetAudio` work instead.
- `rex::Stop` has run.

Each system has a shorter macro that returns the same pointer:

| Macro | Interface | Header |
|---|---|---|
| `REX_AUDIO()` | `rex::apu::IAudioSystem` | `rex/apu/audio_system.h` |
| `REX_FILES()` | `rex::filesystem::IFileSystemFactory` | `rex/filesystem/file_system_factory.h` |
| `REX_GRAPHICS()` | `rex::gpu::IGraphicsSystem` | `rex/gpu/graphics_system.h` |
| `REX_INPUT()` | `rex::hid::IInputSystem` | `rex/hid/input_system.h` |
| `REX_UI()` | `rex::ui::IUISystem` | `rex/ui/ui_system.h` |

A lookup that finds the name only at another version stops the program. The log line gives the interface, both versions and the SDK build of the program and of each module:

```
a lookup asked for rex::ui::IUISystem version 5, which is served only at version 6. Rebuild the program and its modules against the installed SDK. builds: host 0.16.0-dev.g1a2b3c4d, rexui 0.16.0-dev.g1a2b3c4d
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
- The cache is reset when the app starts or stops its modules and when the game loads or unloads.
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

`IInterfaceFactory` is the lookup that the app builds over every loaded module. A module receives it in `Connect`, and `REX_INTERFACE` uses the same lookup. Three interfaces come from the SDK itself and need no module. They are `ISettingsRegistry` (the settings registry), `ILogger` (the logger) and `IDriverContext`.

### Driver Interfaces

A driver module also serves `IDriverModule`. Its `GetDrivers` call returns one `DriverRegistration` for each driver in the library:

| Field | Purpose |
|---|---|
| `type` | The driver type, which is `kGraphics`, `kAudio`, `kInput` or `kUI`. |
| `name` | The name that a setting selects the driver by, such as `sdl3`. |
| `family` | `kXenos` for a Xenos graphics driver, `kNone` for the other types. |
| `create` | The function that creates the driver. It runs only for a selected driver. |

A driver implements `IDriver`. The system of its type calls `IDriver::Initialize` with an `IDriverContext`, which is the only way a driver reaches the rest of the SDK:

- `GetSettingsRegistry` and `GetLogger` return the settings registry and the logger, so the driver can add its settings and log categories.
- `RunOnUIThread` runs a function on the UI thread and waits for it.
- `PostToUIThread` queues a function for the UI thread and returns immediately.

A graphics driver receives the window to present to through `IGraphicsDriver::SetSurface`, at the start and each time the native window changes (see [Presenting](../devices/graphics.md#presenting)), and the running game through `AttachTitle`. See [Writing a Driver](../devices/driver-context.md) for what the driver receives at attach. The other driver types never see the game.

## Lifecycle

`App::Init` fills a `rex::Config` from `rex/init.h` and calls `rex::Init`. A program with no `App` can fill the config and call `rex::Init` itself.

| `Config` field | Purpose |
|---|---|
| `core_modules` | The libraries of the [core modules](#core-modules). |
| `core_code_modules` | The code modules that are core modules. |
| `modules` | The module libraries to load after the core modules. |
| `code_modules` | The code modules. They come after the core modules and before the libraries in the list. |
| `select_plugins` | A callback that returns more libraries to load once the list has connected. An `App` returns the driver modules of the selected drivers. |

Each module starts in two steps. `Connect` looks up the interfaces the module needs. `Init` starts the module, and may start threads and drivers. `rex::Init` connects every module before it inits any:

```mermaid
sequenceDiagram
    participant A as App
    participant I as rex::Init
    participant M as Modules
    participant D as Drivers
    A->>I: Config
    I->>M: Load and connect core
    I->>M: Load and connect
    I->>A: select_plugins
    A->>A: Apply settings sources
    A-->>I: Driver module names
    I->>M: Load and connect drivers
    I->>M: Init in start order
    M->>D: Create and initialize
```

1. In the first run, `rex::Init` loads the core modules and connects them in [start order](#start-order). It then adds the code modules, loads the listed libraries and connects them in start order.
2. `select_plugins` runs. In an `App`, the command line, the config file and the environment apply in this callback, so the driver settings hold their final values. The callback then returns the driver modules that those settings select.
3. `rex::Init` loads the driver modules, and each one connects as it loads.
4. `rex::Init` calls `Init` on every module in start order. A core module inits only in the first run. Each system selects and initializes its drivers in its own `Init`.

A driver module that fails to load does not stop `rex::Init`, which logs a warning and continues. A system that needed one of its drivers then fails in `Init`, and the error carries the load warning.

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
    Connected --> Initialized : Init
    Initialized --> Connected : Shutdown
    Connected --> Loaded : Disconnect
    Loaded --> [*] : Unload
```

### Start Order {#start-order}

A module declares in its class the interfaces it needs and the modules it starts after, and `rex::Init` orders the modules to match. The core modules are ordered among themselves in the first run, and the modules above core in each run.

- `REX_NEEDS(...)` lists the public interfaces a module cannot run without. The module starts after every module that serves one of them. When neither the SDK, a core module nor another module serves one at its name and version, the module fails to connect with an error that gives the module, the interface and its version.
- `REX_INIT_AFTER(...)` lists interfaces whose modules start before this one when they are loaded. Nothing fails when no module serves one. `rexgpu` lists `IUISystem`. Its `Init` reads the window of the UI.
- `REX_AFTER_MODULE("name", ...)` lists modules by name that start before this one, for an order with no interface between the modules. See [Start After a Named Module](#start-after-a-named-module) for the rules.
- Modules with no need between them start in the order of the lists in `Config` and in the `App` hooks.
- When the needs form a cycle, `rex::Init` fails with an error that lists each module of the cycle and the interface or the module name it waits on.

Where a module looks up an interface depends on the start order.

- In `Connect`, a lookup finds the interfaces of the SDK and of the modules that started before it. List each interface a module looks up in `Connect` with `REX_NEEDS`.
- From `Init` on, a lookup finds the interfaces of every connected module.

#### Start After a Named Module {#start-after-a-named-module}

A module that lists `REX_AFTER_MODULE("rexui")` starts after the module named `rexui` and shuts down before it. The name is the one the other module gives in `REX_MODULE_NAME`.

```cpp
class MyModule final : public rex::Module {
 public:
  REX_MODULE_NAME("mymodule")
  REX_AFTER_MODULE("rexui")
};
```

- The order applies among the modules that start together, the core modules in the first run and the modules above core in each run.
- A name of a module that started earlier, such as a core module listed by a module above core, changes no order and is no error.
- A name that no module has fails `rex::Init` with an error such as `module 'mymodule' starts after module 'rexui', and no module 'rexui' is connected`.
- A core module can list only core modules. The modules above core are not connected when the core modules start.
- A driver module connects as it loads, after the other modules connected. Each name it lists must be the name of a module that is connected by then.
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
  REX_MODULE_NAME("mymodule")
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
- Only a module whose `OnTitleLaunch` returned success receives `OnTitleUnload`. A game that loads and unloads with no launch, as in a tool, sends no event. A module that joins the app after the launch receives no event for that game.
- In a `TitleApp`, the `OnTitleLaunch` hook of the app runs before the modules receive the event, and its `OnTitleUnload` hook runs after them (see [LaunchTitle](app-lifecycle.md#launchtitle)).
- `rex::Stop` and `rex::UnloadToCore` unload a loaded game before any module stops, with the reason `kAppStop` from `rex::Stop` and `kReload` from `rex::UnloadToCore`. `OnTitleUnload` then runs before the `Shutdown` of any module. With a launched game, call both on the UI thread.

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

## Selecting Drivers

Each system has a setting that lists its drivers. The app turns the names into driver modules before the modules init, and each system creates its drivers when its module inits.

- `GetDriverModules` from `rex/driver_module.h` returns the library names of the drivers that the settings select, and skips drivers that a connected module provides.
- `SelectDrivers` creates and initializes the drivers of one type in list order.
- A setting can hold several names separated by commas. Empty names, repeats and `none` are skipped.
- When a driver fails, `SelectDrivers` shuts down the drivers that the same call started before it.
- The input system runs every driver in its list. The audio, UI and graphics systems use the first one.
- The [Settings Reference](../reference/cvars.md#settings) gives the values and the default of each driver setting.

| Driver type | Setting | Driver module loads | When no driver starts |
|---|---|---|---|
| Graphics | `gpu.driver` | When the app requires a graphics family | `App::Init` fails. |
| Audio | `apu.driver` | When the app requires audio | The audio system logs a warning with the cause, and `App::Init` fails with "no audio driver is available". An app that does not require audio starts no audio driver. |
| Input | `hid.drivers` | Always, when `rexhid` is in the module list | Each name that fails logs a warning. `App::Init` fails with "no input driver started, and the app needs input" when none started and the app requires input. |
| UI | `ui.driver` | When the app requires a UI | The UI system logs a warning with the cause, and `App::Init` fails with "no UI driver is available". An app that does not require a UI starts no UI driver. |

### Requirements

`App::GetRequirements` returns a `rex::AppSysRequirements`, which lists the systems the program needs:

| Field | Purpose |
|---|---|
| `graphics_family` | `kXenos` requires a Xenos graphics driver. `kNone` starts no graphics driver. |
| `audio` | Requires an audio driver. |
| `input` | Requires at least one input driver. |
| `ui` | Requires a UI driver with a display and an open window. |

`App` requires nothing. `TitleApp` requires the Xenos family, audio, input and the UI.

### Module Names

The app finds a driver module from the name of the driver. The module name is the name of the system library, a hyphen and the driver name, such as `rexapu-sdl3` for the `sdl3` audio driver and `rexhid-xinput` for the `xinput` input driver. A graphics driver module adds its family before the driver name, such as `rexgpu-xenos-vulkan`. A graphics driver with no family can only come from a code module. See [Binaries and Modules](../appendix/binaries-and-modules.md#driver-modules) for every driver module the SDK builds.

## Where Modules Load From

`rex::Init` loads each module library from the first of these folders that holds the file, on every platform:

1. The folder `rexbase` was loaded from. In an installed SDK this is the folder of the shared libraries.
2. The folder of the executable. When it is the same folder as the first, the app looks there once.

When neither holds the file, the load fails with an error that lists the folders it searched. No setting or environment variable adds a folder.

- The CMake function `rexglue_configure_target` copies the system libraries and every built driver module to the folder of your executable, or with [`LIBRARY_FOLDER`](../reference/cmake.md#library-folder) to a folder beside it. The first search folder finds them there, since `rexbase` is in it too. `EXCLUDE` leaves out the modules it lists, and `NO_COPY` copies nothing.
- An installed SDK puts its shared libraries, module libraries included, in `lib` on Linux and macOS and in `bin` next to `rexglue` on Windows. The loader finds them through `rexbase`, so the executable can be anywhere.

The file name has a postfix for the build configuration, which is `d` for Debug, `rd` for RelWithDebInfo and nothing for Release. A Debug build loads `rexapu-sdl3` from these files:

| Platform | File |
|---|---|
| Windows | `rexapu-sdl3d.dll` |
| Linux | `librexapu-sdl3d.so` |
| macOS | `librexapu-sdl3d.dylib` |

- A missing system library fails `rex::Init` with `module 'rexhid' not found in` and the folders it searched. A missing driver module logs the same text as a warning, and the system that needs the driver then fails in `Init`.
- The loader accepts a module by the names and versions of the interfaces it serves and requires, not by its SDK build. See [Versions and Builds](#versions-and-builds).

## Versions and Builds

The app does not check which SDK build a module comes from. A module loads when it serves `IModule` at the version the app was built with, its name is the name of its library, and every interface it requires is served at the same name and version. A module that requires a version nobody serves fails with "requires X version N". When the name is served at another version, the error gives that version. A module that serves another version of `IModule` fails with a message that gives both versions. A library whose module has another name fails with a message such as `library 'rexapu-mine' serves module 'mine', the names must match`.

The build a library reports is logged at info level, one line for each module with its name, its file and the SDK build, or "unknown build" when the library reports none. When loading or starting the modules fails, and the program and the loaded libraries do not all report the same build, the error ends with a line such as `builds: host 0.13.0-dev.g0b78fa33, rexhid 0.13.0-dev.g0b78fa33, rexhid-sdl3 0.13.0-dev.g351bc94d`, where `host` is the program. The error then shows that the install is only partly updated.

Build your modules and your program with the same compiler, the same standard library and the same build configuration, such as `/MD` or `/MDd` for all of them on Windows. Most interfaces pass standard library types such as `std::string`, `std::vector` and `Result`. The layout of these types differs between compilers, standard libraries and build configurations, and no version number detects that.

A change to an interface itself needs a new version number when it changes a function, the order of the functions or a type passed through it. The loader cannot detect such a change, and a module built against the old layout calls the wrong function or reads the wrong bytes. See [Changing an Interface](../contributing.md#changing-an-interface) for the rule.

## Write a Module

1. Derive a class with a default constructor from `rex::Module`, and from `IDriverModule` if it provides drivers. `rex::Module` gives `Connect`, `Init`, `Shutdown` and `Disconnect` bodies that do nothing. Override the ones your module uses.
2. In the class body, name the module with `REX_MODULE_NAME` and list the interfaces it serves, other than `IModule`, with `REX_SERVES` (see [Interfaces a Module Serves](#interfaces-a-module-serves)).
3. List the interfaces the module cannot run without with `REX_NEEDS` (see [Start Order](#start-order)).
4. In `Connect`, release what you acquired before you return an error. A module whose `Connect` fails never receives `Disconnect`.
5. Add `REX_DECLARE_MODULE(ModuleClass)` once in the library.
6. Build the class into a shared library named after the module. A library whose module has another name does not load (see [Versions and Builds](#versions-and-builds)). The file name carries the postfix of the SDK build configuration, such as `rexapu-mine` for Release and `rexapu-mined` for Debug (see [Where Modules Load From](#where-modules-load-from)).
7. Put the library in the folder of your executable.
8. For a driver module, select the driver with its setting, here `--apu.driver=mine`. The app builds the module name `rexapu-mine` from the system and the driver name (see [Module Names](#module-names)). For any other module, add its name in `App::OnModules`.

The example is a driver module with one audio driver named `mine`.

```cpp
std::unique_ptr<rex::IDriver> CreateDriver();

constexpr std::array<rex::DriverRegistration, 1> kDrivers = {
    rex::DriverRegistration{rex::DriverType::kAudio, "mine", {}, &CreateDriver}};

class MyModule final : public rex::Module, public rex::IDriverModule {
 public:
  REX_MODULE_NAME("rexapu-mine")
  REX_SERVES(rex::IDriverModule)

  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }
};

REX_DECLARE_MODULE(MyModule)
```

`CreateDriver` returns your driver, an object that implements the driver interface of its system, such as `rex::apu::IAudioDriver` for audio. See [Audio](../devices/audio.md), [Input](../devices/input.md), [UI](../devices/ui.md) and [Graphics](../devices/graphics.md) for each driver interface.

To add a code module, add it in `App::OnRegisterModules`. Code modules connect after the core modules and before the libraries, and the app never loads or unloads them. The recompiled module of a `TitleApp` joins later. The app adds it at the first `Load`, after the libraries (see [LaunchTitle](app-lifecycle.md#launchtitle)).

```cpp
void MyApp::OnRegisterModules(std::vector<rex::IModule*>& modules) {
  modules.push_back(&my_module_);
}
```
