# CMake

A project builds with CMake. This page lists the CMake functions, cache variables, presets and options of the SDK. The examples use the project `foobar` from [Getting Started](../getting-started.md).

All functions come from the SDK package. They are available after `find_package(rexglue CONFIG REQUIRED)`, or after `add_subdirectory` of the SDK source. The project's `CMakeLists.txt` does one of the two (see [SDK Discovery](#sdk-discovery)).

A host executable is the native program that a project builds. It links the SDK and the recompiled code, and loads the [SDK modules](glossary.md#sdk-module) at runtime.

The `CMakeLists.txt` that `rexglue init` writes for `foobar`, whose entrypoint is `default.xex`, calls the three project functions in this order:

```cmake
cmake_minimum_required(VERSION 3.25)
project(foobar LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (REXSDK_DIR)
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else ()
  find_package(rexglue 0.16.0 REQUIRED CONFIG)
endif ()
rexglue_project(foobar OUTPUT_DIR generated/default)

set(FOOBAR_HOST_SOURCES src/foobar_hooks.cpp)

add_library(foobar_common OBJECT ${FOOBAR_HOST_SOURCES})
rexglue_setup_host_library(foobar_common)

if (WIN32)
  add_executable(foobar WIN32 src/main.cpp)
else ()
  add_executable(foobar src/main.cpp)
endif ()

rexglue_setup_target(foobar)
target_link_libraries(foobar PRIVATE foobar_common)
```

## Finding the SDK

### SDK Discovery

The project's `CMakeLists.txt` finds the SDK in one of two ways:

- When the cache variable `REXSDK_DIR` points to an SDK source folder, such as a submodule, it adds that folder with `add_subdirectory` and builds the SDK with the project.
- Otherwise it finds an installed SDK with `find_package(rexglue)`. CMake searches `CMAKE_PREFIX_PATH` first and then the user package registry, which every install fills.

`rexglue init` writes no paths from your machine into the presets and never writes to the registry. For an SDK source tree inside the project, it sets `REXSDK_DIR` to `${sourceDir}/<folder>`. Otherwise it prints how to point CMake at the SDK.

The number in `find_package(rexglue <version> REQUIRED CONFIG)` is the SDK version that wrote the project. CMake accepts that version or a newer one with the same major version.

- To require another version, edit the number.
- To select one install when several are present, set `rexglue_DIR` to its `lib/cmake/rexglue` folder, or `CMAKE_PREFIX_PATH` to its prefix.
- When CMake finds no package, it reports `Could not find a package configuration file provided by "rexglue"`. Set `CMAKE_PREFIX_PATH` to the SDK install folder.

### Compiler Check

An installed SDK stores what it was built with. `rexglueConfig.cmake` sets these variables:

| Variable | Meaning |
|---|---|
| `REXGLUE_CXX_COMPILER_ID` | `CMAKE_CXX_COMPILER_ID` of the SDK build, such as `Clang`. |
| `REXGLUE_CXX_COMPILER_VERSION` | `CMAKE_CXX_COMPILER_VERSION` of the SDK build. |
| `REXGLUE_STDLIB` | Linux only. `libstdc++`, `libc++` or `unknown`. |
| `REXGLUE_LIBSTDCXX_RELEASE` | Linux only. The major release of libstdc++ (`_GLIBCXX_RELEASE`). It is empty for another library. |

On Linux, a project that uses an installed SDK must use the same C++ standard library as the SDK, at the same major release. `find_package(rexglue)` and `rexglue_configure_target` check this, and no setting turns the check off.

1. The check compares `REXGLUE_STDLIB` and `REXGLUE_LIBSTDCXX_RELEASE` with the standard library of the project's C++ compiler.
2. On a libstdc++ mismatch with Clang, `find_package(rexglue)` looks for the GCC install of the SDK's release in `/usr/lib/gcc/<processor>-linux-gnu/<release>`. When the folder exists, it adds `--gcc-install-dir=<that folder>` to `CMAKE_C_FLAGS` and `CMAKE_CXX_FLAGS` and checks again. The project then needs no flag.
3. When the folder is missing or the second check differs too, the configure stops with an error that gives both libraries and the fix.

Call `find_package(rexglue)` at the top level of the project's `CMakeLists.txt`. Inside a function or a subdirectory, the added flags do not reach the rest of the project.

To fix a mismatch, install the `g++` and `libstdc++` development packages of the release that the error gives, such as `g++-13` and `libstdc++-13-dev`. Or set `REXSDK_DIR` to build the SDK from source with the compiler of the project.

## Project Functions

The `CMakeLists.txt` that `rexglue init` writes calls these functions. They are defined in `rexglue_project.cmake` of the SDK package. Call `rexglue_project` first. `rexglue_setup_target`, `rexglue_setup_host_library` and `rexglue_apply_recomp_settings` stop with an error that gives the missing call when it has not run.

### `rexglue_project`

```
rexglue_project(<name> [OUTPUT_DIR <folder>])
```

Connects a project to codegen. The project's `CMakeLists.txt` calls it after it finds the SDK and before the other project functions.

| Argument | Meaning |
|---|---|
| `<name>` | The project name. The manifest must be `<name>_manifest.toml` in the project folder. |
| `OUTPUT_DIR` | The output folder of the entrypoint, relative to the project folder. It must be the `out_directory_path` of `[entrypoint]` in the manifest. In a project made by `rexglue init` that is `generated/<name of the XEX>`. In a manifest with [variants](manifest.md#variants), it is the top level `out_directory_path`. The default is `generated`. |

On a fresh clone the generated files do not exist. The first build runs codegen, which writes `sources.cmake`. That file is a configure dependency, and CMake generates the build files again before the generated sources compile.

If the executable target is not named after the CMake project, set `REXGLUE_HOST_TARGET` to its name before the call. DLL modules build into the folder of that target.

The call does these steps:

- Sets `REXGLUE_HOST_TARGET` to `PROJECT_NAME` unless the project set it before the call.
- Declares the `REXGLUE_RECOMP_MAX_FILE_SIZE` cache variable and stops when it is not a byte count.
- Calls `rexglue_recomp_options`, which sets `REXGLUE_RECOMP_OPTIONS` and `REXGLUE_RECOMP_OPTIMIZED`.
- Includes `sources.cmake` from the output folder, and writes an empty one first when codegen has not run. It then sets `REXGLUE_ENTRYPOINT_GENERATED_SOURCES`, `REXGLUE_ENTRYPOINT_PREFIX` and `REXGLUE_ENTRYPOINT_INCLUDE_DIR`, and puts the compiler options for the recompiled code on the generated sources.
- Includes `shaders.cmake` from the output folder, and creates it empty when codegen has not written it. It sets `REXGLUE_SHADER_CACHE_SOURCE` to the generated `shader_cache.cpp` of the [`[shaders]`](manifest.md#shaders) manifest section, or to nothing. The source is an output of the codegen step, and `rexglue_setup_target` compiles it into the host target. The two binary files and `shared_constants.h` beside it are byproducts of the step, so the build reruns codegen when one of them is missing.
- Calls `rexglue_add_codegen` for `foobar_codegen`.
- Includes `dll_targets.cmake` when codegen has written it.

`rexglue_project`, `rexglue_setup_host_library` and `rexglue_setup_target` are macros. The variables above, and the ones that `sources.cmake` and `dll_targets.cmake` set, stay visible to the project's `CMakeLists.txt`. `rexglue_apply_recomp_settings` is a function.

### `rexglue_setup_host_library`

```
rexglue_setup_host_library(<library>)
```

Applies the SDK settings, the include paths and the codegen dependency to a library that compiles against the SDK, and links it to `rex::sdk`. The project's `CMakeLists.txt` calls it on `foobar_common`, the library that the generated `CMakeLists.txt` builds from your sources in `src`.

`rex::sdk` is the one target a project links. It collects `rex::base`, `rex::ppc`, `rex::xenos`, `rex::kernel`, `rex::xam`, `rex::xbdm` and `rex::app`.

### `rexglue_setup_target`

```
rexglue_setup_target(<target> [NO_COPY] [LIBRARY_FOLDER <name>] [EXCLUDE <name>...])
```

Makes an executable the host executable of the project. It adds the generated sources of the entrypoint to the target, links `rex::sdk`, and calls [`rexglue_configure_target`](#rexglue_configure_target) with the `NO_COPY`, `LIBRARY_FOLDER` and `EXCLUDE` arguments. Call [`rexglue_project`](#rexglue_project) first.

```mermaid
flowchart TD
    A["rexglue_setup_target"] --> B{"Generated sources?"}
    B -->|yes| C["Build object library"]
    B -->|no| D["Depend on codegen"]
    C --> D
    D --> E["Add includes, link rex::sdk"]
    E --> F{"metadata/icons?"}
    F -->|yes| G["Embed metadata"]
    F -->|no| H["Configure target"]
    G --> H
```

- The generated sources build into the object library `foobar_recompiled`, which the target links.
- The include paths are the project root, `src` and the entrypoint output folder.
- If a `metadata/icons` folder exists, it is embedded with the prefix `icons`.

## Host Executable

### `rexglue_configure_target`

```
rexglue_configure_target(<target> [NO_COPY] [LIBRARY_FOLDER <name>] [EXCLUDE <name>...])
```

Makes an executable a host executable. It applies the compile settings, links the host allocator, and after each build copies the runtime files next to the executable, or into the `LIBRARY_FOLDER` beside it. The runtime files are the SDK libraries, SDK modules and third party libraries that the program loads, listed under [Runtime Files](#runtime-files).

| Argument | Meaning |
|---|---|
| `<target>` | The host executable target. |
| `NO_COPY` | Copies no runtime files. Cannot be combined with `LIBRARY_FOLDER` or `EXCLUDE`. |
| `LIBRARY_FOLDER` | Copies the [runtime files](#runtime-files) into this folder beside the executable. See [Library Folder](#library-folder). |
| `EXCLUDE` | Leaves the listed [runtime files](#runtime-files) out of the copy. A name is an SDK module or driver module target such as `rexhid-xinput`, a linked SDK library such as `rexbase`, or `SDL3`. |

For example, a project that uses neither XInput nor the null graphics driver leaves both out of its output folder:

```cmake
rexglue_setup_target(foobar EXCLUDE rexhid-xinput rexgpu-xenos-null)
```

Exclude a driver module only when no setting of the program selects it.

- Defines `REXGLUE_BUILD_CONFIG` as the build configuration.
- On Linux and macOS, the run path is the `LIBRARY_FOLDER` if set, the executable folder and the install library folder.
- On Windows, exports the symbols that select the discrete GPU on hybrid graphics systems.
- Any other argument is a configure error.

#### Library Folder

`LIBRARY_FOLDER` keeps the libraries out of the folder of the executable:

```cmake
rexglue_setup_target(foobar LIBRARY_FOLDER bin)
```

```
foobar.exe
bin/
  rexbase.dll
  rexkernel.dll
  SDL3.dll
  ...
```

- The folder holds every `.dll`, `.so` or `.dylib` of the [runtime files](#runtime-files), the `vulkan` folder on macOS, the PDB files on Windows, the modules of [`rexglue_add_module`](#rexglue_add_module), and the libraries that codegen builds from the DLL modules of the title.
- The name starts with a letter or a digit and holds letters, digits, `_` and `-`. It cannot be the name of the executable.
- On Linux and macOS the executable finds the folder through its run path.
- On Windows the folder is a private side-by-side assembly. The manifest in the executable names the folder, and `bin/bin.manifest` lists the DLLs in it. Release the manifest with the DLLs and keep the name of the folder. The program does not start without them.
- The build writes `bin.manifest` when it links the executable. Windows does not find a DLL that you copy into the folder later, unless your code loads it by its full path.
- Android ignores the argument, since an APK has one library folder.
- A build folder that was built without the argument keeps the old copies next to the executable. Delete them, or build in a clean folder.

`rexglue init --library-folder bin` writes the argument for a new project.

#### Runtime Files

| Group | Files |
|---|---|
| Linked SDK libraries | `rexbase` (with ImGui), `rexppc`, `rexkernel`, `rexapp`, and `TracyClient` when that target exists |
| SDK modules | `rexfilesystem`, `rexhid`, `rexapu`, `rexui`, `rexgpu`, `rexxam`, `rexxbdm` |
| Driver modules | `rexgpu-xenos-null`, `rexgpu-xenos-vulkan`, `rexapu-sdl3`, `rexhid-sdl3`, `rexui-sdl3`, and on Windows `rexgpu-xenos-d3d12` and `rexhid-xinput` |
| Third party libraries | SDL3, under its soname on Linux and macOS, such as `libSDL3.so.0`. On macOS, the Vulkan loader and MoltenVK with its ICD file, in a `vulkan` folder. |
| Project modules | The modules that the project adds with [`rexglue_add_module`](#rexglue_add_module) |
| Windows only | The DLLs of the linked shared libraries and their PDB files |

See [Binaries and Modules](../appendix/binaries-and-modules.md) for what each library and module does.

### `rexglue_get_runtime_files`

```
rexglue_get_runtime_files(<host_target> <out_var>)
```

Sets `out_var` to the libraries, modules and SDL3 that `rexglue_configure_target` copies, as absolute paths in the folder of the host executable or its [library folder](#library-folder). With a library folder on Windows, its manifest is in the list too. Call it after `rexglue_configure_target` and after each call to `rexglue_add_module`.

- Leaves out the Windows runtime DLLs and PDBs, the macOS `vulkan` folder and libraries the host links on its own.
- Entries can be generator expressions. Use the list only where CMake accepts them, such as `install(FILES)` and `file(GENERATE)`.

```cmake
rexglue_configure_target(mygame)
rexglue_get_runtime_files(mygame mygame_runtime_files)
install(FILES ${mygame_runtime_files} TYPE BIN)
```

With a library folder, install the files into a folder of the same name beside the executable:

```cmake
install(TARGETS mygame RUNTIME DESTINATION .)
install(FILES ${mygame_runtime_files} DESTINATION bin)
```

## Cache Variables

These cache variables apply to the recompiled sources only, not to your own code.

| Variable | Meaning |
|---|---|
| `REXGLUE_RECOMP_OPTIMIZATION` | Sets the optimization level to empty, `O0`, `O1`, `O2` or `O3`. When empty, the level is the default of the configuration (see [Defaults](#defaults)). |
| `REXGLUE_RECOMP_DEBUG_INFO` | Sets the debug info level to empty, `line-tables-only`, `full` or `none`. When empty, the level is the default of the configuration (see [Defaults](#defaults)). |
| `REXGLUE_RECOMP_MAX_FILE_SIZE` | Sets the largest generated source file in bytes. When empty, the default of the tool applies. See [Limits](cli.md#limits). |

### Defaults

| Configuration | Optimization | Debug info |
|---|---|---|
| Debug | `O1` | `line-tables-only` |
| Release | Uses the CMake build type flags | `none` |
| RelWithDebInfo | Uses the CMake build type flags | `line-tables-only` |

## Functions for Additional Targets

The project functions and the generated files call these functions for the targets of the project. Call them yourself only for additional targets of your own.

### `rexglue_add_module`

```
rexglue_add_module(<name> <source>...)
```

Builds a shared library for an [SDK module](../app/modules.md#write-a-module) of your project. The library gets the file name that the SDK expects, and each host executable gets a copy in its folder after a build.

| Argument | Meaning |
|---|---|
| `<name>` | The name of the module, as in `REX_MODULE_NAME`. The library target has the same name. |
| `<source>` | A source file of the module. |

For example, the following call builds the module `acme-storage-file`:

```cmake
rexglue_add_module(acme-storage-file file_storage.cpp)
```

- You can call it before or after `rexglue_configure_target`.
- A build of a host executable builds the modules too.
- With `NO_COPY`, a host executable gets no copy of the modules.

### `rexglue_configure_module_target`

```
rexglue_configure_module_target(<target> [HOST <host_target>])
```

Applies the compile settings and the host allocator to the shared library of a DLL module, and on Linux sets the run path. The `dll_targets.cmake` that codegen writes calls it for each DLL module.

| Argument | Meaning |
|---|---|
| `<target>` | The module library target. |
| `HOST` | The host target. The module builds into the folder of the host executable, and the host depends on the module. The host can be declared after the module. |

- Without `HOST`, the output goes to `CMAKE_RUNTIME_OUTPUT_DIRECTORY` when set.
- The module target copies no runtime files. The target of the host executable copies them.

### `rexglue_add_codegen`

```
rexglue_add_codegen(<target> MANIFEST <file> OUTPUT_DIR <folder> WORKING_DIRECTORY <folder>
                    TOOL <command...> [MAX_FILE_SIZE <bytes>] [SOURCES <file>...]
                    [BYPRODUCTS <file>...] [LISTS_RECORD <file>])
```

Defines a custom target that runs `rexglue codegen`. `rexglue_project` calls it to create `foobar_codegen`.

- The target reruns when an input in its dependency file, `<target>.d` in the build folder, or `MAX_FILE_SIZE` changes.
- The target writes `sources.cmake` and `shaders.cmake`. Both are configure dependencies. A change to either file regenerates the build files.
- With `LISTS_RECORD`, a step after codegen compares the generated lists with the ones the last configure read, and regenerates the build files when they differ. This covers a list that a build in another build folder writes during the configure.

| Argument | Meaning |
|---|---|
| `<target>` | The custom target. |
| `MANIFEST` | Points to the [project manifest](manifest.md). |
| `OUTPUT_DIR` | Points to the output folder that [`rexglue_project`](#rexglue_project) documents. It contains `codegen.build.stamp`, `sources.cmake` and `shaders.cmake`. |
| `WORKING_DIRECTORY` | Sets the folder the tool runs in. |
| `TOOL` | Gives the command that runs the tool, such as `$<TARGET_FILE:rex::rexglue>`. |
| `MAX_FILE_SIZE` | Passed as `--max_file_size_bytes`. |
| `SOURCES` | Lists the generated files as outputs of the step. |
| `BYPRODUCTS` | Lists the files the step writes that no target compiles. The step reruns when one of them is missing. |
| `LISTS_RECORD` | Points to the record of the generated lists, which `rexglue_project` writes to `<target>.lists.cmake` in the build folder. |

### `rexglue_embed_metadata`

```
rexglue_embed_metadata(<target> DIRECTORY <folder> [PREFIX <prefix>])
```

Embeds the files under a folder into the executable. With `DIRECTORY metadata/icons` and `PREFIX icons`, the program can read the embedded file as `icons/foo.png` through `FindEmbeddedMetadataAsset` from `rex/ppc/image.h`.

| Argument | Meaning |
|---|---|
| `<target>` | The target that receives the files. |
| `DIRECTORY` | Required. Points to the folder to embed. |
| `PREFIX` | Adds a prefix to the asset paths. |

### `rexglue_apply_target_settings`

```
rexglue_apply_target_settings(<target>)
```

Applies the CPU flags that the SDK and the generated code need:

- `-msse4.1` on x86_64
- `-mcmodel=medium` and the `--no-relax` link option on Linux x86_64
- `-march=armv8-a` on Linux aarch64

`rexglue_cpu_flags(<out_var>)` returns the compile flags as a list.

### `rexglue_link_host_allocator`

```
rexglue_link_host_allocator(<target>)
```

Makes the `operator new` and `operator delete` of the target call the shared host allocator of the SDK. One binary can then free memory that another binary allocated.

- Static libraries are skipped.
- `rexglue_configure_target`, `rexglue_add_module` and `rexglue_configure_module_target` call it.
- Call it on each shared library of your own that passes allocated objects, such as a `std::string` or a `std::unique_ptr`, to or from the SDK.

### `rexglue_set_rpath`

```
rexglue_set_rpath(<target> <origin> [<folder>])
```

Sets the run path to the target's folder and the install library folder. `<origin>` is `$ORIGIN` on Linux and `@executable_path` on macOS. `<folder>` is a folder in the target's folder, which is searched first.

### `rexglue_recomp_options`

```
rexglue_recomp_options(<options_var> <optimized_var>)
```

Computes the compiler options for the recompiled code for every configuration, each wrapped in `$<CONFIG:...>`.

| Argument | Meaning |
|---|---|
| `<options_var>` | Receives the options. |
| `<optimized_var>` | Receives `ON` when any configuration sets an optimization level. |

- It declares the [cache variables](#cache-variables).
- The options always include `-fasync-exceptions` on Windows and `-fasynchronous-unwind-tables` elsewhere.

### `rexglue_apply_recomp_settings`

```
rexglue_apply_recomp_settings(<target> <pch_header>)
```

Applies the precompiled header and the compiler options for the recompiled code to a target. Call [`rexglue_project`](#rexglue_project) first.

## Android App

### `rexglue_add_android_apk`

```
rexglue_add_android_apk(<name>
  TARGET <library>
  PACKAGE <id>
  LABEL <text>
  [LIBRARIES <target or file>...])
```

Adds the target `<name>`, which builds the signed Android app `<name>.apk` in `<name>/<config>` under the build folder of the calling `CMakeLists.txt`. Only an SDK package built for Android has this function, and `find_package(rexglue)` defines it. See [Android](../android.md) for the whole build.

| Argument | Meaning |
|---|---|
| `TARGET` | The shared library with the program, which the app loads first. Create it with `add_library(<library> SHARED ...)`. |
| `PACKAGE` | The Android package name of the app, such as `com.example.foobar`. |
| `LABEL` | The name that the device shows for the app. |
| `LIBRARIES` | More shared libraries for the APK, as targets or file paths. |

The APK holds these libraries for the ABI of the build:

- the `TARGET` library
- SDL3
- `libc++_shared.so` of the NDK
- every file that [`rexglue_get_runtime_files`](#rexglue_get_runtime_files) lists for `TARGET`
- every `LIBRARIES` entry

The function fails the configure when the build does not target Android, when an argument is missing, or when a tool it needs is missing. See [Troubleshooting](../android.md#troubleshooting) for the messages.

## Presets

`CMakePresets.json` in the SDK root defines these configure presets. Each one builds into `out/build` and installs into `out/install`, in a folder named after the preset, such as `out/install/linux-amd64`. A Windows, Linux or macOS preset is available only on its host system. The project presets that `rexglue init` writes have the same names, except `linux-amd64-tsan` and `android-arm64`.

| Configure preset | Host | Build presets |
|---|---|---|
| `win-amd64` | Windows | `win-amd64-debug`, `win-amd64-release`, `win-amd64-relwithdebinfo` |
| `win-arm64` | Windows | `win-arm64-debug`, `win-arm64-release`, `win-arm64-relwithdebinfo` |
| `linux-amd64` | Linux | `linux-amd64-debug`, `linux-amd64-release`, `linux-amd64-relwithdebinfo` |
| `linux-amd64-tsan` | Linux | `linux-amd64-tsan` (Debug only) |
| `linux-arm64` | Linux | `linux-arm64-debug`, `linux-arm64-release`, `linux-arm64-relwithdebinfo` |
| `android-arm64` | Linux or macOS, with the Android NDK | `android-arm64-debug`, `android-arm64-release` |
| `mac-amd64` | macOS | `mac-amd64-debug`, `mac-amd64-release`, `mac-amd64-relwithdebinfo` |
| `mac-arm64` | macOS | `mac-arm64-debug`, `mac-arm64-release`, `mac-arm64-relwithdebinfo` |

- `linux-amd64-tsan` is `linux-amd64` with `REXGLUE_ENABLE_TSAN` on.
- `android-arm64` builds the SDK for Android devices. See [Android](../android.md) for what it needs.
- Each build preset has a test preset with the same name, except the `android-arm64` build presets.

## SDK Build Options

These options apply when you build the SDK itself.

| Option | Default | Meaning |
|---|---|---|
| `REXGLUE_BUILD_TESTS` | `ON` when the SDK is the top level project | Adds the unit tests. The default target and `install` do not build them. Build the `rextest_check_all` target to build and run them, or `rextest_benchmark_all` to run the benchmarks. |
| `REXGLUE_BUILD_PPC_TESTS` | `OFF` | Builds the PPC instruction tests, which require the PPC toolchain. |
| `REXGLUE_ENABLE_SANITIZERS` | `OFF` | Builds with UndefinedBehaviorSanitizer. |
| `REXGLUE_ENABLE_TSAN` | `OFF` | Builds with ThreadSanitizer and adds a `-tsan` suffix to the output folder. |
| `REXGLUE_ENABLE_TRACY` | `ON` | Links Tracy and defines `REXGLUE_ENABLE_PROFILING` in every configuration except Release. |
| `REX_PHYSICAL_OFFSET_IN_CODE` | `ON` on Linux aarch64 when the page size of the build host is above 4 KiB, else `OFF` | Linux aarch64 only. Selects how guest addresses at or above `0xE0000000` are translated. See [Address Translation](../runtime/memory.md#address-translation). |
| `REXGLUE_ENABLE_PERF_COUNTERS` | `ON` | Builds the perf counter registry and its UI overlay in every configuration except Release. |
| `REXGLUE_GCC_INSTALL_DIR` | empty | Linux only. Adds `--gcc-install-dir=<dir>` to `CMAKE_C_FLAGS` and `CMAKE_CXX_FLAGS` before `project()`. Clang then compiles and links against that GCC install and its libstdc++, such as `/usr/lib/gcc/x86_64-linux-gnu/13`. The release CI sets it to GCC 13. Subprojects and the link line get the flag too. |
| `REXGLUE_VERIFY_HEADERS` | `OFF` | Creates the targets that compile each public header alone. clang-tidy checks the public headers only through these targets. |

## Install File Times

An install over an existing install changes the time of a file only when its content changed. A project built against the install then rebuilds only what depends on a changed header, library or package file.

## Updating a Project

A project made with an earlier SDK includes `generated/rexglue.cmake`. The SDK no longer writes or updates the file. Make these edits once:

1. Delete two files:
    - `generated/rexglue.cmake`
    - `generated/<name of the XEX>/codegen.d`, which an earlier SDK wrote with absolute paths. The dependency file is now in the build folder.
2. In `CMakeLists.txt`, replace the line `include(generated/rexglue.cmake)` with the lines below, for a project named `foobar` whose entrypoint is `default.xex`:

    ```cmake
    if (REXSDK_DIR)
      add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
    else ()
      find_package(rexglue 0.16.0 REQUIRED CONFIG)
    endif ()
    rexglue_project(foobar OUTPUT_DIR generated/default)
    ```

The `REXSDK_DIR` branch builds the SDK from a source folder. Leave it out when the project only uses an installed SDK. `OUTPUT_DIR` is the output folder that [`rexglue_project`](#rexglue_project) documents. Nothing under the output folder needs a place in version control.

A project that includes `generated/rexglue.cmake` stops at configure with an error that gives both edits, with the project's name and output folder filled in. A leftover `generated/rexglue.cmake` that `CMakeLists.txt` no longer includes does nothing.

### Recompiled Module

`TitleApp` takes the recompiled module of the project. A `src/main.cpp` that passes `kPPCImageConfig` to the `TitleApp` constructor, or `PPCImageConfig` with an earlier SDK, fails to compile at that line. Pass the module that the generated init header declares:

```cpp
FoobarApp() : TitleApp("foobar", GetRecompiledModule()) {}
```
