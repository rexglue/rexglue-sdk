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

The second argument is the version of the interface. Increase it when you add, remove, reorder or change a function, or change a type that a function uses. The SDK compares the versions. If a module lists a different version in [`REX_NEEDS`](#use-another-module), it fails to start. If code looks up a different version with `REX_INTERFACE`, the program stops with an error message that contains both versions.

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

The first argument is the name of the module, as in `REX_MODULE_NAME`. The function builds a shared library with the file name that the SDK expects and places it next to your program.

## Load the Module

You can load a module at startup or while the program runs, or compile it into your program.

### At Startup

Override `OnModules` in the app class of your program and add the name of the module:

```cpp
void MyApp::OnModules(std::vector<rex::ModuleName>& modules) {
  TitleApp::OnModules(modules);
  modules.push_back(foo::kFileStorage);
}
```

### While the Program Runs

Call `Load` on `rex::IModuleManager`. Make the call on the UI thread, which is the thread that starts the app:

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

You can compile a module into your program instead of building a library for it:

1. Move the class to a header and remove `REX_DECLARE_MODULE`.
2. Remove the call to `rexglue_add_module`.
3. Add a member such as `FileStorage storage_;` to your app class.
4. Override `OnRegisterModules` and add the member to the list:

```cpp
void MyApp::OnRegisterModules(std::vector<rex::IModule*>& modules) {
  TitleApp::OnRegisterModules(modules);
  modules.push_back(&storage_);
}
```

The SDK starts this module with the program. To load it later by its name or with a setting, override `OnConfigure` instead of `OnRegisterModules` and register the module there:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  REX_TRY_VOID(TitleApp::OnConfigure(settings));
  return REX_INTERFACE(rex::IModuleManager)->Register(storage_);
}
```

## Use Another Module

List the interfaces that your module needs with `REX_NEEDS`. The SDK then starts the modules that implement them first. It does not load those modules for you, and your module fails to start when no loaded module implements the interface.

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
  REX_NEEDS(foo::IStorage)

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

Build the module with its own call to `rexglue_add_module`, and add both `bar-play-time` and `foo-storage-file` in `OnModules`.

## Select a Module with a Setting

When several modules implement the same interface, you can select one with a setting. The SDK selects its graphics and audio modules in this way.

1. Choose a prefix for the names of these modules and add it to the interface:

```cpp
inline constexpr rex::ModuleName kStorage{"foo-storage"};

REX_DECLARE_INTERFACE(IStorage, 1)
  REX_MODULE_PREFIX(kStorage)
  // ...
};
```

2. Define a text setting in the module that uses the storage, and register it in the `Connect` function of the module. See [Defining Settings](../app/settings.md#defining-settings) for the steps. In this example, the module is `SaveGames` and the setting is `settings_.storage`.
3. Load the selected module in `PreInit`:

```cpp
rex::Result<void> SaveGames::PreInit(rex::IModuleManager& modules) {
  REX_TRY(storage_, rex::LoadFirst<foo::IStorage>(modules, settings_.storage.Get()));
  return rex::Ok();
}
```

The value `file` now loads the module `foo-storage-file`. The value can contain several names separated by commas. `LoadFirst` tries them in order and returns the interface of the first module that loads. It returns a null pointer when the value is empty or `none`. To load every module in the list, call `LoadAll`.

## Replace an SDK Module

To replace the audio output, write a module that implements `rex::apu::IAudioDriver` from `rex/apu/audio_driver.h`. Start its name with `rexapu-`, so that the `apu.driver` setting can use a short name:

```cpp
class SoundRecorder final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName{"rexapu-recorder"})
  REX_SERVES(rex::apu::IAudioDriver)

  rex::Result<rex::u32> OpenDevice(rex::u32 channels, rex::apu::AudioFill fill) override;
  void CloseDevice() override;
  bool IsDeviceLost() const override;
};

REX_DECLARE_MODULE(SoundRecorder)
```

Build the module and select it with the `apu.driver` setting. The value is the module name without the prefix, or the full name if the module does not use the prefix. In this example, the SDK uses `sdl3` if the recorder does not load:

```
mygame --apu.driver=recorder,sdl3
```

You can replace the graphics, input and UI modules in the same way:

| System | Interface | Name prefix | Setting |
|---|---|---|---|
| [Graphics](../devices/graphics.md) | `rex::gpu::IGraphicsDriver` | `rexgpu-` | `gpu.driver` |
| [Input](../devices/input.md) | `rex::hid::IInputDriver` | `rexhid-` | `hid.drivers` |
| [UI](../devices/ui.md) | `rex::ui::IUIDriver` | `rexui-` | `ui.driver` |

### Replace a System

The steps above replace a [host module](index.md#host-modules). To replace a complete audio, graphics, input or UI system, write a module that implements every interface of the system:

| SDK module | Interfaces | Headers |
|---|---|---|
| `rexapu` | `rex::apu::IAudioSystem` | `rex/apu/audio_system.h` |
| `rexgpu` | `rex::gpu::IGraphicsSystem`, `rex::gpu::IGraphicsControl` | `rex/gpu/graphics_system.h`, `rex/gpu/graphics_control.h` |
| `rexhid` | `rex::hid::IInputSystem` | `rex/hid/input_system.h` |
| `rexui` | `rex::ui::IUISystem`, `rex::ui::IUIControl`, `rex::IUIThread` | `rex/ui/ui_system.h`, `rex/ui/ui_control.h`, `rex/ui_thread.h` |

In `Connect`, register the settings object that `GetSettings` returns. Then replace the name of the SDK module in `OnModules`. The example uses `std::ranges::replace` from `<algorithm>`:

```cpp
void MyApp::OnModules(std::vector<rex::ModuleName>& modules) {
  TitleApp::OnModules(modules);
  std::ranges::replace(modules, rex::modules::kAudio, rex::ModuleName{"foo-audio"});
}
```

You can remove `rexhid` from the list if your program needs no input. The program does not start without an audio, a graphics and a UI system. To run without one of them, set its setting to `none`.

### Replace a Core Module

The core modules are not in the list of `OnModules`. To replace one, compile your module into the program, give it the name of the SDK module and add it in `OnRegisterCoreModules`:

```cpp
void MyApp::OnRegisterCoreModules(std::vector<rex::IModule*>& modules) {
  TitleApp::OnRegisterCoreModules(modules);
  static GameFiles files;  // Its name is rex::modules::kFilesystem.
  modules.push_back(&files);
}
```

| SDK module | Interfaces | Headers |
|---|---|---|
| `rexfilesystem` | `rex::filesystem::IFileSystemFactory` | `rex/filesystem/file_system_factory.h` |
| `rexxam` | `rex::xam::IXAMTitleLifecycle`, `rex::xam::IXAMTitleServices`, `rex::xam::IXAMLanguage`, `rex::xam::IXAMExports` | `rex/xam/title_lifecycle.h`, `rex/xam/language.h`, `rex/xam/xam_exports.h` |
| `rexxbdm` | `rex::xbdm::IXBDMExports` | `rex/xbdm/xbdm_exports.h` |

You cannot replace `rexkernel`, because some of its interfaces are not public.

A core module follows these rules:

- The object must exist until the program ends, because a [reload](module-lifecycle.md#reload) creates a new app object but keeps the core modules. Use a static object and not a member of the app class.
- In `REX_NEEDS`, the module can list only interfaces of other core modules and the interfaces that the [SDK implements itself](index.md#other-interfaces), except `rex::IAppInfo`.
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
| `library 'foo-storage' serves module 'foo-storage-file', the names must match` | Use the same name in `REX_MODULE_NAME`, in `rexglue_add_module` and in the code or setting that loads the module. |
| `module 'bar-play-time' requires foo::IStorage version 1, which the host and the earlier modules do not serve` | Load a module that implements the interface. Add its name in `OnModules`. |
| `... which is served only at version 2` | The program stopped because it looked up a different version of an interface than the one a module implements. Rebuild the program and its modules with the same headers. |
| `... serve it only at version 2` | A module did not start because it needs a different version of an interface. Rebuild the program and its modules with the same headers. |
