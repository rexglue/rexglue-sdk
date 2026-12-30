# Module Lifecycle

The SDK starts and stops modules in stages. In each stage, it calls one function of the module.

## Stages

Override the functions that your module needs. The SDK calls them in this order:

| Function | Purpose |
|---|---|
| `Connect` | Get the interfaces that the module uses and register its settings. |
| `PreInit` | Load the modules that your settings select. |
| `Init` | Open devices and start threads. |
| `Shutdown` | Stop threads, close devices, and remove callbacks and overlays. |
| `Disconnect` | Release the interfaces and unregister the settings. |

At startup, the SDK completes each stage for all of your modules before it begins the next one. When you load a module while the program runs, the module goes through `Connect`, `PreInit` and `Init` before `Load` returns.

The SDK applies the config file, the environment and the command line after `Connect` and before `PreInit`. Read your settings in `PreInit` or later. The SDK does not call `PreInit` in a [tool run](../app/app-lifecycle.md#tool-runs), so read the settings that `Init` needs in `Init`.

The same module object can start more than once, such as when you unload a module and load it again. Reset its member variables in `Shutdown`.

### Getting Interfaces in Connect

In `Connect`, get interfaces from the `factory` argument. At startup, `REX_INTERFACE` returns null until all modules are connected. This example gets an interface that the module lists in `REX_REQUIRES`:

```cpp
rex::Result<void> Backup::Connect(rex::IInterfaceFactory& factory) {
  storage_ = factory.Get<foo::IStorage>();
  return rex::Ok();
}

void Backup::Disconnect() {
  storage_ = nullptr;
}
```

The pointer is valid until `Disconnect`, because a module cannot unload while another module requires its interface. To register settings in `Connect`, see [Registering the Class](../app/settings.md#registering-the-class).

### Errors

`Connect`, `PreInit` and `Init` can return an error. An error during startup ends the program, and the log contains the reason. An error in a module that you load later makes `Load` fail, and the program continues.

A stage that fails must clean up after itself:

- If `Connect` returns an error, the SDK does not call `Disconnect`.
- If `PreInit` or `Init` returns an error, the SDK calls `Disconnect` but not `Shutdown`.

## Startup Order

The SDK starts the [core modules](index.md#sdk-modules) first and then the other modules in `REQUIRED_MODULES`, in the order of the [module list](../reference/cmake.md#module-list). To change the order, declare a dependency in the module class:

| Macro | Your module starts after | If there is no such module |
|---|---|---|
| `REX_REQUIRES(IStorage)` | Every module that implements `IStorage` | Your module fails to start. |
| `REX_START_AFTER_INTERFACE(IStorage)` | Every module that implements `IStorage` | Your module starts. |
| `REX_START_AFTER_MODULE(kFileStorage)` | The module with this name | Your module fails to start. |

Use `REX_REQUIRES` in most cases. Modules that depend on each other in a cycle cannot start, and the error message lists them.

In `Connect`, a module can use only the interfaces of modules that start before it. From `Init` on, it can use the interfaces of all loaded modules.

Modules stop in the reverse of the order in which they start.

## Game Events

To run code when a game starts or ends, derive your module from `rex::kernel::TitleEvents` and add `rex::kernel::ITitleEvents` to `REX_SERVES`:

| Function | When the SDK calls it |
|---|---|
| `OnTitleLaunch` | Before the main thread of the game starts. Return an error to cancel the launch. |
| `OnTitleUnload` | When the game ends, after all of its threads stop. You can access the memory of the game. |

If you load a module during a game, the SDK calls `OnTitleLaunch` before `Load` returns. If you unload a module during a game, the SDK calls `OnTitleUnload` with the reason `kModuleUnload`. The game continues to run, so its threads can use the module during this call.

`OnTitleUnload` receives the [reason](../runtime/index.md#unload-reasons) for the end of the game. If your `OnTitleLaunch` returns an error, the SDK does not call `OnTitleUnload` for your module, so clean up before you return the error.

To run code at the end of each frame, see [Frame Events](../devices/graphics.md#frame-events).

## Unloading

Call `Unload` on `rex::IModuleManager` to unload a module that you loaded with `Load`. Make the call on the UI thread:

```cpp
rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);

if (auto unloaded = modules->Unload(foo::kFileStorage); !unloaded) {
  REXLOG_WARN("{}", unloaded.error().message);
}
```

`Unload` unloads the modules that only this module loaded too.

`Unload` returns an error and unloads nothing in these cases:

- No running module has the name. The category of the error is `rex::ErrorCategory::kNotFound`.
- The module is in `REQUIRED_MODULES`.
- Another module lists one of its interfaces in `REX_REQUIRES`.
- Another module refuses the unload, as explained in the next section.
- The module contains the recompiled code of the loaded game.
- A game is starting or ending.
- The call comes from a lifecycle function or a module event.

During a game, the threads of the game can call the module after `Shutdown`. These calls must return safely. The library stays in memory until the game ends.

### Module Events

If your module uses another module but does not list its interface in `REX_REQUIRES`, derive your module from `rex::IModuleEvents` and add `rex::IModuleEvents` to `REX_SERVES`. The SDK calls these functions on the UI thread:

| Function | When the SDK calls it |
|---|---|
| `CheckModuleUnload` | Before a module unloads. Return an error to refuse. |
| `OnModuleLoad` | After `Load` starts a module while the program runs. Return an error to make `Load` fail and unload the module. |
| `OnModuleUnload` | Before a module shuts down. Release every pointer to it. |

## Reload

A program can start again in the same process, for example to apply settings that need a restart. Call `rex::app::RequestReload()` to [reload](../app/app-lifecycle.md#reload) it. The effect on a module depends on how it was loaded:

| Module | During a reload |
|---|---|
| The [core modules](index.md#sdk-modules) and modules with `KEEP_ON_RELOAD` | Continue to run. The SDK calls none of their lifecycle functions. |
| Other modules in `REQUIRED_MODULES`, and modules that a setting selects | Stop and unload. Their libraries then load again. |
| Modules compiled into your program | Stop and start again. The object stays the same, so its members keep their values. |
| Modules that you loaded with `Load` | Stop and unload. Call `Load` again to use them. |

## Library Files

The SDK searches two folders for module libraries, in this order:

1. The folder that contains the SDK libraries
2. The folder that contains your program

The file name depends on the platform and the build configuration. `rexglue_add_module` sets it for you:

| Platform | Release | RelWithDebInfo | Debug |
|---|---|---|---|
| Windows | `foo-storage-file.dll` | `foo-storage-filerd.dll` | `foo-storage-filed.dll` |
| Linux | `libfoo-storage-file.so` | `libfoo-storage-filerd.so` | `libfoo-storage-filed.so` |
| macOS | `libfoo-storage-file.dylib` | `libfoo-storage-filerd.dylib` | `libfoo-storage-filed.dylib` |

## Compatibility

A module works with every SDK build that has the same interface versions. Build your program and its modules with the same compiler, standard library and build configuration, because the interfaces use C++ standard library types.

The log contains the SDK build of each module library that loads. If a module fails to start and the builds differ, the error message ends with a line that lists them. Rebuild the modules whose build differs from `host`, which is your program.
