# Creating Modules

In this guide, you create a module that saves values to files. You then load the module, use it from a second module, select it with a setting and replace a module of the SDK. You need a project that builds and runs. See [Getting Started](../getting-started.md) to create one.

## Define an Interface

Declare the interface and the module name in a header that the module and its callers share:

```cpp
// storage.h
#pragma once

#include <string>
#include <string_view>

#include <rex/module.h>
#include <rex/result.h>

namespace foo {

inline constexpr rex::ModuleName kFileStorage{"foo-storage-file"};

REX_DECLARE_INTERFACE(IStorage, 1)
  virtual rex::Result<void> Save(std::string_view key, std::string_view value) = 0;
  virtual rex::Result<std::string> Read(std::string_view key) = 0;
};

}  // namespace foo
```

`REX_DECLARE_INTERFACE` opens the class, so you write only the functions and the closing `};`. Declare the interface in a named namespace.

The second argument is the version of the interface. Increase it when you add, remove, reorder or change a function, or change a type that a function uses. The SDK compares the versions. If a module lists a different version in [`REX_REQUIRES`](#use-another-module), it fails to start. If code looks up a different version with `REX_INTERFACE`, the program stops with an error message that contains both versions.

A module name has 1 to 63 characters. It can contain letters, digits, hyphens, underscores and periods.

## Implement the Module

Derive a class from `rex::Module` and from the interface:

```cpp
// file_storage.cpp
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include "storage.h"

class FileStorage final : public rex::Module, public foo::IStorage {
 public:
  REX_MODULE_NAME(foo::kFileStorage)
  REX_SERVES(foo::IStorage)

  rex::Result<void> Init() override {
    std::error_code error;
    std::filesystem::create_directories(folder_, error);
    if (error) {
      return rex::Err(rex::ErrorCategory::kIO, "cannot create the storage folder");
    }
    return rex::Ok();
  }

  rex::Result<void> Save(std::string_view key, std::string_view value) override {
    std::ofstream file(folder_ / key, std::ios::binary);
    if (!(file << value)) {
      return rex::Err(rex::ErrorCategory::kIO, "cannot write the value");
    }
    return rex::Ok();
  }

  rex::Result<std::string> Read(std::string_view key) override {
    std::ifstream file(folder_ / key, std::ios::binary);
    if (!file) {
      return rex::Err<std::string>(rex::ErrorCategory::kNotFound, "no such key");
    }
    return std::string(std::istreambuf_iterator<char>(file), {});
  }

 private:
  std::filesystem::path folder_ = "values";
};

REX_DECLARE_MODULE(FileStorage)
```

The class uses these macros:

| Macro | Purpose |
|---|---|
| `REX_MODULE_NAME` | Sets the name of the module. |
| `REX_SERVES` | Lists the interfaces that the module implements. |
| `REX_DECLARE_MODULE` | Makes the module available when the SDK loads its library. Use it once in each library. |

The SDK calls functions such as `Init` and `Shutdown` when a module starts and stops. The versions in `rex::Module` do nothing, so you override only the functions you need. See [Module Lifecycle](module-lifecycle.md) for the full list.

## Build the Module

Add the module to the `CMakeLists.txt` of your project:

```cmake
rexglue_add_module(foo-storage-file file_storage.cpp)
```

The first argument is the name of the module, as in `REX_MODULE_NAME`. The function builds a shared library with the file name that the SDK expects.

## Load the Module

Add each module that your program uses to its [module list](../reference/cmake.md#module-list), which is part of the call to `rexglue_setup_target` in `CMakeLists.txt`. The build places the libraries of these modules next to your program.

### At Startup

Add the module to `REQUIRED_MODULES`, after the call to `rexglue_add_module`:

```cmake
rexglue_setup_target(
  foobar
  REQUIRED_MODULES
    rex::filesystem
    rex::xam
    rex::xbdm
    rex::kernel
    rex::hid
    rex::apu
    rex::ui
    rex::gpu
    foo-storage-file
  # ...
)
```

The module starts with the program. If it fails to start, the program ends with an error.

### While the Program Runs

Add the module to `ON_DEMAND_MODULES` instead of `REQUIRED_MODULES`, and call `Load` on `rex::IModuleManager`. Make the call on the UI thread, which is the thread that starts the app:

```cpp
rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);

if (auto loaded = modules->Load(foo::kFileStorage); !loaded) {
  REXLOG_WARN("storage is not available, {}", loaded.error().message);
}
```

From another thread, pass a function that calls `Load` to `RunSynchronous` of `rex::IUIThread`. It returns false when it cannot run the function, for example because the program has no UI.

`Load` returns success when the module is running, and it does not start a running module again. A module can call `Load` in `PreInit` or later, but not in `Shutdown` or `Disconnect`.

See [Unloading](module-lifecycle.md#unloading) before you unload a module that other code uses.

### Without a Library

You can compile a module into your program instead of building a library for it. Add the keyword `COMPILED_IN`:

```cmake
rexglue_add_module(foo-storage-file COMPILED_IN file_storage.cpp)
```

The source code and the module list stay the same.

If the source code includes headers that codegen writes, call [`rexglue_setup_host_library`](../reference/cmake.md#rexglue_setup_host_library) with the name of the module after `rexglue_add_module`.

## Use Another Module

List the interfaces that your module requires with `REX_REQUIRES`. The SDK then starts the modules that implement them first. It does not load those modules for you, and your module fails to start when no loaded module implements the interface.

The following module saves how long the last game ran. It derives from `rex::kernel::TitleEvents` and lists `rex::kernel::ITitleEvents` in `REX_SERVES`. The SDK then calls `OnTitleLaunch` when a game starts and `OnTitleUnload` when it ends:

```cpp
// play_time.cpp
#include <chrono>
#include <string>

#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>

#include "storage.h"

class PlayTime final : public rex::Module, public rex::kernel::TitleEvents {
  using Clock = std::chrono::steady_clock;

 public:
  REX_MODULE_NAME(rex::ModuleName{"bar-play-time"})
  REX_SERVES(rex::kernel::ITitleEvents)
  REX_REQUIRES(foo::IStorage)

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    start_ = Clock::now();
    return rex::Ok();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime&, rex::kernel::TitleUnloadReason) override {
    const auto time = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start_);
    const auto saved =
        REX_INTERFACE(foo::IStorage)->Save("play-time", std::to_string(time.count()));
    if (!saved) {
      REXLOG_WARN("the play time was not saved, {}", saved.error().message);
    }
  }

 private:
  Clock::time_point start_;
};

REX_DECLARE_MODULE(PlayTime)
```

Build the module with its own call to `rexglue_add_module`, and add both `bar-play-time` and `foo-storage-file` to `REQUIRED_MODULES`.

## Select a Module with a Setting

When several modules implement the same interface, you can select one with a setting. The SDK selects its graphics and audio modules in this way.

1. Add the modules to `SUPPORTED_DRIVERS` in the module list, in the order in which the SDK tries them:

```cmake
  SUPPORTED_DRIVERS foo-storage-file foo-storage-cloud
```

2. Define a text setting in the module that uses the storage, with an empty default. Register it in the `Connect` function of the module. See [Defining Settings](../app/settings.md#defining-settings) for the steps. In this example, the module is `SaveGames` and the setting is `settings_.storage`.
3. Load the selected module in `PreInit`:

```cpp
rex::Result<void> SaveGames::PreInit(rex::IModuleManager& modules) {
  REX_TRY(storage_, rex::LoadFirstModule<foo::IStorage>(modules, settings_.storage));
  return rex::Ok();
}
```

When the setting is empty, `LoadFirstModule` tries the modules in `SUPPORTED_DRIVERS` that implement `foo::IStorage`, and returns the interface of the first one that starts. When the setting contains module names separated by commas, `LoadFirstModule` tries only those. It returns a null pointer when the value is `none` or the list has no such module. To load every module instead of the first one, call `LoadAllModules`.

## Replace an SDK Module

To replace the audio output, write a module that implements `rex::apu::IAudioDriver` from `rex/apu/audio_driver.h`:

```cpp
class SoundRecorder final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName{"foo-recorder"})
  REX_SERVES(rex::apu::IAudioDriver)

  rex::Result<rex::u32> OpenDevice(rex::u32 channels, rex::apu::AudioFillCallback fill) override;
  void CloseDevice() override;
  bool IsDeviceLost() const override;
};

REX_DECLARE_MODULE(SoundRecorder)
```

Build the module and add it to `SUPPORTED_DRIVERS` in the module list. In this example, the SDK uses `rexapu-sdl3` if the recorder does not start:

```cmake
  SUPPORTED_DRIVERS foo-recorder rex::apu-sdl3
```

You can replace the graphics, input and UI modules in the same way:

| System | Interface | Setting |
|---|---|---|
| [Graphics](../devices/graphics.md) | `rex::gpu::IGraphicsDriver` | `gpu.driver` |
| [Input](../devices/input.md) | `rex::hid::IInputDriver` | `hid.drivers` |
| [UI](../devices/ui.md) | `rex::ui::IUIDriver` | `ui.driver` |

### Replace a System

The steps above replace a [host module](index.md#host-modules). To replace a complete audio, graphics, input or UI system, write a module that implements every interface of the system:

| SDK module | Interfaces | Headers |
|---|---|---|
| `rexapu` | `rex::apu::IAudioSystem` | `rex/apu/audio_system.h` |
| `rexgpu` | `rex::gpu::IGraphicsSystem`, `rex::gpu::IGraphicsSystemImpl` | `rex/gpu/graphics_system.h`, `rex/gpu/graphics_system_impl.h` |
| `rexhid` | `rex::hid::IInputSystem` | `rex/hid/input_system.h` |
| `rexui` | `rex::ui::IUISystem`, `rex::ui::IUISystemImpl`, `rex::IUIThread` | `rex/ui/ui_system.h`, `rex/ui/ui_system_impl.h`, `rex/ui_thread.h` |

In `Connect`, register the settings object that `GetSettings` returns. Name the SDK module that your module replaces in `rexglue_add_module`:

```cmake
rexglue_add_module(foo-audio REPLACES_MODULE rex::apu foo_audio.cpp)
```

Then write `foo-audio` in place of `rex::apu` in `REQUIRED_MODULES`.

You can remove `rex::hid` and its host modules from the list if your program needs no input. A program that runs a game requires an audio, a graphics and a UI system. To run without one of them, set its setting to `none`.

### Replace a Core Module

To replace a core module, add the keyword `KEEP_ON_RELOAD` too. This example compiles the module into the program:

```cmake
rexglue_add_module(foo-files COMPILED_IN KEEP_ON_RELOAD REPLACES_MODULE rex::filesystem files.cpp)
```

Then write `foo-files` in place of `rex::filesystem` in `REQUIRED_MODULES`.

| SDK module | Interfaces | Headers |
|---|---|---|
| `rexfilesystem` | `rex::filesystem::IFileSystemFactory` | `rex/filesystem/file_system_factory.h` |
| `rexxam` | `rex::xam::IXAMTitleLifecycle`, `rex::xam::IXAMTitleServices`, `rex::xam::IXAMLanguageDetector`, `rex::xam::IXAMExports` | `rex/xam/title_lifecycle.h`, `rex/xam/language.h`, `rex/xam/xam_exports.h` |
| `rexxbdm` | `rex::xbdm::IXBDMExports` | `rex/xbdm/xbdm_exports.h` |

You cannot replace `rexkernel`, because some of its interfaces are not public.

A core module follows these rules:

- A [reload](module-lifecycle.md#reload) does not stop the module, so it keeps its state when the program starts again.
- In `REX_REQUIRES`, the module can list only interfaces of other core modules and the interfaces that the [SDK implements itself](index.md#other-interfaces), except `rex::IAppInfo`.
- The SDK does not call `PreInit`. Read your settings in `Init`.

## Implement an Interface in Another Class

A module class does not have to derive from the interfaces that it implements. To implement an interface in a member, use `REX_SERVES_FROM` in place of `REX_SERVES` and pass the member as the first argument:

```cpp
class StorageModule final : public rex::Module {
 public:
  REX_MODULE_NAME(foo::kFileStorage)
  REX_SERVES_FROM(storage_, foo::IStorage)

 private:
  DiskStorage storage_;  // Derives from foo::IStorage.
};
```

The class of the member must derive from every interface that you list.

## Troubleshooting

| Error message | Solution |
|---|---|
| `module 'foo-storage-file' not found in ...` | Build the module. Check that its library has the name of the module and is in one of the folders in the message. |
| `... gives 'foo-storage', which is not a module of this program.` | Add the module to the [module list](../reference/cmake.md#module-list), or correct the name in the setting. The message contains the names of the modules that the setting accepts. |
| `library 'foo-storage' serves module 'foo-storage-file', the names must match` | Use the same name in `REX_MODULE_NAME`, in `rexglue_add_module` and in the code or setting that loads the module. |
| `module 'bar-play-time' requires foo::IStorage version 1, which the host and the earlier modules do not serve` | Add a module that implements the interface to `REQUIRED_MODULES`. |
| `... which is served only at version 2` | The program stopped because it looked up a different version of an interface than the one a module implements. Rebuild the program and its modules with the same headers. |
| `... serve it only at version 2` | A module did not start because it requires a different version of an interface. Rebuild the program and its modules with the same headers. |
