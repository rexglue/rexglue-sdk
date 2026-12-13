# API Reference

The [API pages](../../api/) document the public C++ interface of the SDK, which is every class, function and macro declared in the headers under `include/rex`. Doxygen generates them from the headers and their comments.

The guide pages on this site explain how the parts fit together. The first mention of a class or macro on a guide page links to its API page.

The API pages cover the macros that generated code uses, such as `DEFINE_REX_FUNC` and the load and store macros `REX_LOAD_U32` and `REX_STORE_U32`. Names in a `detail` namespace and macros that start with `REX_DETAIL_` are internal and are not listed.

## Where to Start

| To do this | Start at |
|---|---|
| Write the app class of a game | `rex::app::TitleApp` in `rex/app/title_app.h`. `rexglue init` writes a `TitleApp` subclass into `src/main.cpp`. See [App Lifecycle](../app/app-lifecycle.md). |
| Write a tool that runs no game | `rex::app::App` in `rex/app/app.h`, the base class of `TitleApp` |
| Write a hook | `rex/ppc/hook.h`, which every source file that defines hooks includes. See [Hooks](../codegen/hooks.md). |
| Reach the loaded game from a hook or an [SDK module](glossary.md#sdk-module) | `REX_RUNTIME()` in `rex/kernel/title_runtime.h`. It returns the `TitleRuntime`, or null when no game is loaded. See [Runtime Lifecycle](../runtime/lifecycle.md). |
| Read or write guest memory | `REX_GUEST_MEMORY()` in the same header. It returns the guest memory of the loaded game, or null. See [Guest Memory](../runtime/memory.md). |
| Read one value of guest memory from any thread | `REX_GUEST_LOAD` and `REX_GUEST_PTR` in `rex/kernel/memory_view.h`. See [From Any Thread](../runtime/memory.md#from-any-thread). |
| Use a system such as input or the UI from any code | `REX_INTERFACE(T)` in `rex/module.h`, or the macro of the system, such as `REX_UI()`. It returns the interface `T` of a loaded SDK module, or null. See [Finding an Interface](../app/modules.md#finding-an-interface). |
| Read or write a setting | `REX_SETTINGS()` in `rex/settings_registry.h`, which returns the settings registry. See [Settings](../app/settings.md). |
| Read the folders of the program | `REX_PATHS()` in `rex/path_settings.h`, which returns the `PathSettings` |
| Write to the log | The log macros in `rex/logging/log_category.h`. `REX_LOGGER()` in `rex/logging/logger.h` returns the logger. See [Logging](../app/logging.md). |

## Kernel Services

`TitleRuntime` gives access to the kernel services of the loaded game, such as the filesystem, the object table and the content manager. Each accessor returns a reference that is valid from `Load` until `Unload`. Do not keep one in a variable that outlives the game. Call the accessor again after the next `Load`. See `TitleRuntime` in the API pages for every accessor, [Runtime Lifecycle](../runtime/lifecycle.md) for `Load` and `Unload`, and [Kernel Services](../runtime/kernel.md) for what the services do.
