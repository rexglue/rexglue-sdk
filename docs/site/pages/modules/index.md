# Modules

The SDK is divided into modules. Graphics, audio, input and UI are separate modules, and each host API, such as Vulkan, Direct3D 12 or SDL3, has a module of its own. You can write modules to add features to your program or to replace a module of the SDK.

A module makes its functions available through an interface, which is a C++ class of virtual functions. The calling code uses only the interface. You can replace a module without rebuilding the code that uses it, as long as the new module implements the same version of the interface.

## Using a Module

Include the header of the interface and call `REX_INTERFACE` to get a pointer to it:

```cpp
#include <rex/apu/audio_system.h>

if (auto* audio = REX_INTERFACE(rex::apu::IAudioSystem)) {
  // Call the audio system.
}
```

`REX_INTERFACE` returns null when no running module implements the interface. It stops the program when the interface is available only at a different [version](creating-modules.md#define-an-interface).

Call `REX_INTERFACE` each time you need the interface and do not store the pointer, because the pointer becomes invalid when the module unloads. Repeated calls are fast. In your app class, you can use `REX_INTERFACE` from `OnConfigure` on.

The following macros are short forms of `REX_INTERFACE` for common interfaces:

| Macro | Interface | Header |
|---|---|---|
| `REX_AUDIO()` | `rex::apu::IAudioSystem` | `rex/apu/audio_system.h` |
| `REX_FILESYSTEM_FACTORY()` | `rex::filesystem::IFileSystemFactory` | `rex/filesystem/file_system_factory.h` |
| `REX_GRAPHICS()` | `rex::gpu::IGraphicsSystem` | `rex/gpu/graphics_system.h` |
| `REX_INPUT()` | `rex::hid::IInputSystem` | `rex/hid/input_system.h` |
| `REX_UI()` | `rex::ui::IUISystem` | `rex/ui/ui_system.h` |

## SDK Modules

The `CMakeLists.txt` of a program contains the [module list](../reference/cmake.md#module-list), which names every module that the program uses. The list that [`rexglue init`](../reference/cli.md) writes contains these SDK modules:

| Module | Purpose |
|---|---|
| `rexfilesystem` | Provides access to game files and saved data. |
| `rexkernel` | Implements the Xbox 360 kernel functions that games call. |
| `rexxam` | Implements the Xbox 360 system library (XAM), such as user profiles and achievements. |
| `rexxbdm` | Implements the debug functions (XBDM) of Xbox 360 development kits. |
| `rexgpu` | Provides the graphics system. |
| `rexapu` | Provides the audio system. |
| `rexhid` | Provides the input system. |
| `rexui` | Provides the window, dialogs and overlays. |

The modules `rexfilesystem`, `rexkernel`, `rexxam` and `rexxbdm` are the core modules. They start once and continue to run when the program [reloads](module-lifecycle.md#reload).

## Host Modules

The modules `rexgpu`, `rexapu`, `rexhid` and `rexui` each load a host module, which is a module that works with one host API. The SDK contains these host modules:

| Setting | Value | Module | Host API |
|---|---|---|---|
| `gpu.driver` | `xenos-d3d12` | `rexgpu-xenos-d3d12` | Direct3D 12, on Windows only |
| `gpu.driver` | `xenos-vulkan` | `rexgpu-xenos-vulkan` | Vulkan |
| `gpu.driver` | `xd3d` | `rexgpu-xd3d` | Direct3D 12 or Vulkan. This module is the [XD3D renderer](../devices/xd3d.md). |
| `gpu.driver` | `xenos-null` | `rexgpu-xenos-null` | None, with no video output |
| `apu.driver` | `sdl3` | `rexapu-sdl3` | SDL3 |
| `hid.drivers` | `sdl3` | `rexhid-sdl3` | SDL3 |
| `hid.drivers` | `xinput` | `rexhid-xinput` | XInput, on Windows only |
| `ui.driver` | `sdl3` | `rexui-sdl3` | SDL3 |

You choose the host modules of your program in the [module list](../reference/cmake.md#module-list). The graphics, audio and UI systems each use the first host module in the list that starts. The input system uses every input module that starts. The program does not start when the list contains host modules for a system and none of them starts.

A user can select another host module of the list with the setting. The value is the name of the module. For example, the following command starts the program `mygame` with Vulkan:

```
mygame --gpu.driver=rexgpu-xenos-vulkan
```

The value can contain several names separated by commas, and the SDK then tries them in that order. A setting cannot select a module that is not in the module list. On the command line, such a name stops the program with an error. In the config file, the SDK ignores the name and logs a warning.

Set the value to `none` to run without graphics, audio, input or a window. A program whose module list has no host module for a system runs without it too.

### Changing a Host Module at Runtime {#changing-a-host-module}

A new value of these settings takes effect when the program starts or reloads. You can change the audio and input modules without a reload. Call `Unload` and `Load` on `rex::IModuleManager`, on the UI thread:

```cpp
rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);

if (auto unloaded = modules->Unload(rex::modules::kAudioSDL3); !unloaded) {
  REXLOG_WARN("{}", unloaded.error().message);
}
if (auto loaded = modules->Load(rex::ModuleName{"rexapu-recorder"}); !loaded) {
  REXLOG_WARN("{}", loaded.error().message);
}
```

| System | How to change the module |
|---|---|
| Audio | Unload the running module and then load the new one. The game continues without sound until the new module loads. |
| Input | Load a module to add it, or unload a module to remove it. When two modules read the same controller, the module that was loaded first has priority. |
| Graphics and UI | Change the setting and call `rex::app::RequestReload()` from `rex/app/app.h`. This ends a running game. |

`Load` and `Unload` do not change the settings. To use the same module at the next start, change the setting too.

## Other Interfaces

The SDK implements the following interfaces itself, so you do not load a module for them. `rex::IAppInfo` is available only in a program with an app class.

| Interface | Purpose | Header |
|---|---|---|
| `rex::IModuleManager` | Loads, unloads and finds modules. | `rex/module.h` |
| `rex::ISettingsRegistry` | Registers and finds [settings](../app/settings.md). | `rex/settings_registry.h` |
| `rex::ILogger` | Adds log categories. See [Logging](../app/logging.md). | `rex/logging/logger.h` |
| `rex::IUIThread` | Runs a function on the UI thread. | `rex/ui_thread.h` |
| `rex::IAppInfo` | Returns the name of the program. | `rex/app_info.h` |

The `rexkernel` module implements interfaces to the kernel objects of the running game. `REX_INTERFACE` returns null for them when no game is loaded:

| Interface | Purpose | Header |
|---|---|---|
| `rex::kernel::IObjectTable` | Creates kernel objects and finds them by handle. | `rex/kernel/object/object_table.h` |
| `rex::kernel::IThreadRegistry` | Starts and finds the threads of the game. | `rex/kernel/thread_registry.h` |
| `rex::kernel::IModuleRegistry` | Lists, loads and unloads the executables and DLLs of the game. | `rex/kernel/module.h` |
| `rex::kernel::INotificationBroadcaster` | Sends system notifications to the game. | `rex/kernel/object/notification_broadcaster.h` |
| `rex::kernel::IOverlappedDispatcher` | Completes asynchronous operations of the game. | `rex/kernel/thread_registry.h` |

## Next Steps

- [Creating Modules](creating-modules.md) shows how to write, build and load a module.
- [Module Lifecycle](module-lifecycle.md) explains when the SDK calls each function of a module.
