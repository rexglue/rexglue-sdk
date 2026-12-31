# API Reference

The [API pages](../../api) list the public C++ classes, functions and macros of the SDK, which are the declarations in the headers under `include/rex`. They are generated from the comments in the headers.

The other pages of this site explain how to use these parts together. The first time that a page names a class or a macro, the name links to its API page.

## Where to Start

| Task | Start with | Header | Guide |
|---|---|---|---|
| Write a program that runs a game | `rex::app::TitleApp` | `rex/app/title_app.h` | [App Lifecycle](../app/app-lifecycle.md) |
| Write a tool that does not run a game | `rex::app::App` | `rex/app/app.h` | [App Lifecycle](../app/app-lifecycle.md) |
| Replace or extend a function of the game | `REX_HOOK` | `rex/ppc/hook.h` | [Hooks](../codegen/hooks.md) |
| Access the loaded game | `REX_RUNTIME()` | `rex/kernel/title_runtime.h` | [Runtime](../runtime/index.md) |
| Read or write guest memory | `REX_GUEST_MEMORY()` | `rex/kernel/title_runtime.h` | [Guest Memory](../runtime/memory.md) |
| Read or write one value in guest memory | `REX_GUEST_LOAD`, `REX_GUEST_STORE` | `rex/kernel/memory_view.h` | [Guest Memory](../runtime/memory.md) |
| Use graphics, audio, input or the UI | `REX_INTERFACE` | `rex/module.h` | [Modules](../modules/index.md) |
| Write a module | `rex::IModule` | `rex/module.h` | [Creating Modules](../modules/creating-modules.md) |
| Read or change a setting | `REX_SETTINGS()` | `rex/settings_registry.h` | [Settings](../app/settings.md) |
| Get the folders of the program | `REX_PATHS()` | `rex/path_settings.h` | [Filesystem](../filesystem/filesystem.md) |
| Write to the log | `REXLOG_INFO` | `rex/logging/log_category.h` | [Logging](../app/logging.md) |
| Handle an error | `rex::Result` | `rex/result.h` | [Errors](errors.md) |

`REX_RUNTIME()` and `REX_GUEST_MEMORY()` return null when no game is loaded, and `REX_INTERFACE` returns null when no running module implements the interface. Check the result before you use it.

## Kernel Services

`rex::kernel::TitleRuntime` gives you access to the services of the loaded game, such as its filesystem, objects and downloadable content. Each accessor returns a reference that is valid until the game unloads. Do not store the reference. Call the accessor again each time you need the service.

See [Kernel Services](../runtime/kernel.md) for examples.

## Generated Code

The API pages include the macros that generated code uses, such as `DEFINE_REX_FUNC`, `REX_LOAD_U32` and `REX_STORE_U32`. Codegen defines them in the generated headers, and you need them only to read [generated code](../codegen/generated-code.md).

## Internal Names

Names in a `detail` namespace and macros that start with `REX_DETAIL_` are internal. The API pages do not list them, and they can change in any version.
