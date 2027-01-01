# CMake

The SDK includes a CMake package that connects a project to code generation, compiles the recompiled code and copies the files that the program needs at runtime.

[`rexglue init`](cli.md#init) writes a `CMakeLists.txt` that uses the package, and most projects only add their own source files to it. This page lists the functions, variables, presets and build options for projects that need more control.

## Project File

This is the `CMakeLists.txt` of a project named `foobar`:

```cmake
cmake_minimum_required(VERSION 3.30)
project(foobar LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Find the SDK.
if (REXSDK_DIR)
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else ()
  find_package(rexglue 0.17.0 REQUIRED CONFIG)
endif ()

# Connect the project to code generation.
rexglue_project(foobar OUTPUT_DIR generated/default)

# Build your own code. Add your source files here.
set(FOOBAR_HOST_SOURCES src/foobar_hooks.cpp)
add_library(foobar_common OBJECT ${FOOBAR_HOST_SOURCES})
rexglue_setup_host_library(foobar_common)

# Build the program.
if (WIN32)
  add_executable(foobar WIN32 src/main.cpp)
else ()
  add_executable(foobar src/main.cpp)
endif ()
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
  SUPPORTED_DRIVERS rex::gpu-xenos-d3d12 rex::gpu-xenos-vulkan rex::apu-sdl3 rex::hid-sdl3
                    rex::ui-sdl3
  ON_DEMAND_MODULES rex::gpu-xenos-null
)
target_link_libraries(foobar PRIVATE foobar_common)
```

The first build runs `rexglue codegen`, which generates the C++ code and the list of generated files. CMake then configures the project again and compiles the code. Later builds run codegen only when one of its inputs or the SDK version changes.

A project links one SDK target, `rex::sdk`, which includes all SDK libraries. The project functions link it for you.

## Module List

The call to [`rexglue_setup_target`](#rexglue_setup_target) contains the list of [modules](../modules/index.md) that the program uses. The build copies these modules, and a setting can select only a module in the list. The list has three parts:

| Argument | Modules |
|---|---|
| `REQUIRED_MODULES` | Modules that start with the program. The program does not start if one of them fails to start. |
| `SUPPORTED_DRIVERS` | [Host modules](../modules/index.md#host-modules) and other modules that a setting selects. A system tries its modules in the order of the list. |
| `ON_DEMAND_MODULES` | Modules that start only when a setting or a call to `Load` names them. |

Write an SDK module as a target, which is its name with `rex::` in place of `rex`. For example, the target of `rexgpu-xenos-vulkan` is `rex::gpu-xenos-vulkan`. Write your own module with the name from [`rexglue_add_module`](#rexglue_add_module), and call that function first.

These rules apply:

- A module appears in the list once.
- When a module requires another module, the list contains both. For example, `rex::ui` requires `rex::apu` and `rex::gpu`. A [replacement](../modules/creating-modules.md#replace-an-sdk-module) counts as the module that it replaces.
- A list for `rexglue_setup_target` contains `rex::kernel` and `rex::ui`.
- `SUPPORTED_DRIVERS` and `ON_DEMAND_MODULES` can contain modules of another platform, such as `rex::gpu-xenos-d3d12` on Linux. They are ignored there.

The configure step stops with an error if the list breaks a rule or contains an unknown module.

## Finding the SDK {#sdk-discovery}

A project uses either an installed SDK or an SDK source tree.

For an installed SDK, `find_package(rexglue)` finds the install folder without any setup, because the SDK registers it with CMake during the install. If several SDKs are installed, or CMake reports `Could not find a package configuration file provided by "rexglue"`, pass the install folder:

```
cmake --preset linux-amd64 -DCMAKE_PREFIX_PATH=/path/to/rexglue-sdk/out/install/linux-amd64
```

As an alternative, set `rexglue_DIR` to the `lib/cmake/rexglue` folder of the install.

Install the SDK in the configuration that your project uses. A Release or MinSizeRel project uses a RelWithDebInfo SDK when the install has no Release libraries, and a RelWithDebInfo project uses a Release SDK in the same way.

The version in `find_package` is the oldest SDK that the project accepts. CMake accepts a newer version only if it has the same major version.

To build the SDK from source as part of your project, set `REXSDK_DIR` to the source folder, such as a Git submodule:

```
cmake --preset linux-amd64 -DREXSDK_DIR=/path/to/rexglue-sdk
```

### C++ Standard Library on Linux

On Linux, a project must use the same C++ standard library as the installed SDK, at the same major release. `find_package(rexglue)` checks this. If the project uses Clang with another release of libstdc++, the package looks for the correct release in `/usr/lib/gcc` and adds the `--gcc-install-dir` flag for you.

Call `find_package(rexglue)` in the top level `CMakeLists.txt` and outside any function. Otherwise the flag does not apply to the whole project.

If the correct release is not installed, the configure step stops with an error that names both libraries. Use one of these solutions:

- Install the `g++` and `libstdc++` development packages of the release in the error, such as `g++-13` and `libstdc++-13-dev`.
- Set `REXSDK_DIR` to build the SDK from source with the compiler of your project.

The package sets these variables, which contain the compiler and library that built the SDK:

| Variable | Value |
|---|---|
| `REXGLUE_CXX_COMPILER_ID` | The compiler, such as `Clang` |
| `REXGLUE_CXX_COMPILER_VERSION` | The version of the compiler |
| `REXGLUE_STDLIB` | `libstdc++`, `libc++` or `unknown`. Linux only. |
| `REXGLUE_LIBSTDCXX_RELEASE` | The major release of libstdc++, or empty for another library. Linux only. |

## Runtime Files

A program needs the libraries and modules of the SDK next to its executable or in a [library folder](#library-folder). [`rexglue_setup_target`](#rexglue_setup_target) copies them after each build.

| Group | Files |
|---|---|
| SDK libraries | `rexbase`, `rexppc`, `rexkernel`, `rexapp`, `rexxam`, `rexxbdm`, and `TracyClient` if the SDK was built with Tracy |
| Modules | Every module in the [module list](#module-list), except modules with `COMPILED_IN` |
| SDL | `SDL3`, with the versioned file name on Linux and macOS, such as `libSDL3.so.0` |
| Vulkan on macOS | The Vulkan loader, MoltenVK (the library that runs Vulkan on macOS) and the JSON file that gives the loader the path of MoltenVK, in a `vulkan` folder |
| Windows only | The DLLs of other shared libraries that the program links, and the PDB files |

To leave out a module, remove it from the module list. To leave out an SDK library or SDL, for example because your installer provides it, pass its name to `EXCLUDE`. It accepts `rexbase`, `rexppc`, `rexkernel`, `rexapp`, `TracyClient` and `SDL3`:

```cmake
rexglue_setup_target(
  foobar
  EXCLUDE SDL3
  # The module list follows.
)
```

To install the files with your program, get their paths from [`rexglue_get_runtime_files`](#rexglue_get_runtime_files).

### Direct3D 12 Runtime

On Windows, a program whose [module list](#module-list) contains `rex::gpu-xenos-d3d12` or `rex::gpu-xd3d` gets the file `D3D12Core.dll` in a folder named `D3D12` next to the other runtime files. This is the Direct3D 12 Agility SDK, which gives the program the same Direct3D 12 version on every PC. Release the folder with your program.

To leave out the folder, pass `NO_AGILITY_SDK`. With `NO_COPY`, the program expects the folder, and you copy the file yourself.

### Library Folder

By default, the runtime files are next to the executable. To put them in a folder of their own, pass the name of the folder to `LIBRARY_FOLDER`:

```cmake
rexglue_setup_target(
  foobar
  LIBRARY_FOLDER bin
  # The module list follows.
)
```

The program folder then has this layout:

```
foobar.exe
bin/
  rexbase.dll
  rexkernel.dll
  SDL3.dll
  ...
```

The folder also contains your modules and the DLL modules of the game. The name can contain letters, digits, `_` and `-`. It must start with a letter or a digit, and it cannot be the name of the executable.

- On Windows, the build writes a manifest into the folder, such as `bin/bin.manifest`. The program does not start without it. Release it with the program and do not rename the folder.
- The manifest lists the DLLs that are in the folder when the executable is linked. Windows does not find a DLL that you add later, unless your code loads it by its full path.
- After you add `LIBRARY_FOLDER` to an existing project, delete the build folder. Otherwise the old copies stay next to the executable.
- Android ignores the option.

To install such a program, keep the same layout:

```cmake
rexglue_get_runtime_files(foobar foobar_runtime_files)
install(TARGETS foobar RUNTIME DESTINATION .)
install(FILES ${foobar_runtime_files} DESTINATION bin)
```

## Cache Variables

These variables control how the recompiled code is compiled. They do not affect your own code.

| Variable | Description |
|---|---|
| `REXGLUE_RECOMP_OPTIMIZATION` | Optimization level: `O0`, `O1`, `O2` or `O3`. |
| `REXGLUE_RECOMP_DEBUG_INFO` | Debug information: `line-tables-only`, `full` or `none`. |
| `REXGLUE_RECOMP_MAX_FILE_SIZE` | Maximum size of a generated source file in bytes. See [Limits](cli.md#limits) for the default. |

The first two variables are empty by default. For each one that is empty, the build configuration determines the value:

| Configuration | Optimization | Debug information |
|---|---|---|
| Debug | `O1` | `line-tables-only` |
| Release | Flags of the CMake configuration | `none` |
| RelWithDebInfo | Flags of the CMake configuration | `line-tables-only` |

For example, to step through recompiled code in a debugger, compile it without optimization and with full debug information:

```
cmake --preset win-amd64 -DREXGLUE_RECOMP_OPTIMIZATION=O0 -DREXGLUE_RECOMP_DEBUG_INFO=full
```

## Project Functions

A project calls these functions in its `CMakeLists.txt`. Call `rexglue_project` before `rexglue_setup_host_library` and `rexglue_setup_target`.

`rexglue_add_module` and `rexglue_get_runtime_files` do not need `rexglue_project`. You can use them in a program without a manifest, which you set up with [`rexglue_configure_target`](#rexglue_configure_target).

### `rexglue_project`

Connects the project to its manifest and to code generation.

```
rexglue_project(<name> [OUTPUT_DIR <folder>])
```

| Argument | Description |
|---|---|
| `<name>` | The project name. The manifest must be `<name>_manifest.toml` in the project folder. |
| `OUTPUT_DIR` | The folder of the generated code. It must match `out_directory_path` of the entrypoint in the [manifest](manifest.md), or the top level `out_directory_path` in a manifest with [variants](manifest.md#variants). The default is `generated`. |

The function creates the target `<name>_codegen`, which runs codegen, and the targets of all DLL modules in the manifest.

If your executable target does not have the name of the CMake project, set `REXGLUE_HOST_TARGET` to the name of the target before the call. DLL modules are built into the folder of its [runtime files](#runtime-files).

After the call, your `CMakeLists.txt` can read these variables:

| Variable | Value |
|---|---|
| `REXGLUE_ENTRYPOINT_GENERATED_SOURCES` | Generated source files of the entrypoint |
| `REXGLUE_ENTRYPOINT_INCLUDE_DIR` | Folder of the generated headers |
| `REXGLUE_ENTRYPOINT_PREFIX` | File prefix of the generated code |
| `REXGLUE_SHADER_CACHE_SOURCE` | The generated `shader_cache.cpp`, or empty if the manifest has no [`[shaders]`](manifest.md#shaders) section |

### `rexglue_setup_host_library`

Prepares a library that contains your own code, or a module that `rexglue_add_module` added. The library or module can then include SDK headers and generated headers, and it builds after codegen.

```
rexglue_setup_host_library(<target>)
```

### `rexglue_setup_target`

Turns an executable into the program of the project. It adds the recompiled code, the shader cache and the SDK, and copies the [runtime files](#runtime-files).

```
rexglue_setup_target(<target>
  [NO_COPY]
  [NO_AGILITY_SDK]
  [LIBRARY_FOLDER <name>]
  [EXCLUDE <name>...]
  REQUIRED_MODULES <module>...
  [SUPPORTED_DRIVERS <module>...]
  [ON_DEMAND_MODULES <module>...])
```

| Argument | Description |
|---|---|
| `<target>` | The executable target, or a shared library in an [Android](android.md) build. |
| `EXCLUDE` | The names of SDK libraries that are not copied, or `SDL3`. |
| `LIBRARY_FOLDER` | The name of a folder beside the executable that receives the runtime files. See [Library Folder](#library-folder). |
| `NO_COPY` | Copies no runtime files. You cannot combine it with `EXCLUDE` or `LIBRARY_FOLDER`. |
| `NO_AGILITY_SDK` | Uses the Direct3D 12 version of Windows instead of the copy in the SDK. See [Direct3D 12 Runtime](#direct3d-12-runtime). |
| `REQUIRED_MODULES` | Required. The modules that start with the program. See [Module List](#module-list). |
| `SUPPORTED_DRIVERS` | The modules that a setting selects. |
| `ON_DEMAND_MODULES` | The modules that start only by name. |

If the project has a `metadata/icons` folder, such as the one from [`rexglue init achievements`](cli.md#init-achievements), its files are embedded in the program.

The recompiled code is compiled in a separate target, `<name>_recompiled`, where `<name>` is the name from `rexglue_project`.

### `rexglue_add_module`

Builds a [module](../modules/creating-modules.md) as a shared library, or as a part of the program with `COMPILED_IN`. Add its name to the [module list](#module-list) of the program to use it.

```
rexglue_add_module(<name>
  [COMPILED_IN]
  [KEEP_ON_RELOAD]
  [REPLACES_MODULE <module>]
  <source>...
  [REQUIRES_MODULES <module>...]
  [SUPPORTED_PLATFORMS <system>...])
```

| Argument | Description |
|---|---|
| `<name>` | The module name, as in `REX_MODULE_NAME`. The target has the same name. A name has 1 to 63 characters, which are letters, digits, `-`, `_` and `.`. |
| `<source>` | One or more source files. |
| `COMPILED_IN` | Compiles the sources into each program that lists the module. |
| `KEEP_ON_RELOAD` | The module continues to run during a [reload](../modules/module-lifecycle.md#reload). Such a module can only be in `REQUIRED_MODULES`. |
| `REPLACES_MODULE` | The module that this one replaces, such as `rex::apu`. |
| `REQUIRES_MODULES` | Modules that a list with this module must contain too. |
| `SUPPORTED_PLATFORMS` | The systems that the module supports, as values of `CMAKE_SYSTEM_NAME`, such as `Windows`. The module is not built on other systems. |

```cmake
rexglue_add_module(foo-storage-file file_storage.cpp)
```

The function links the SDK. Call it before `rexglue_setup_target`. A build of the program builds the modules in its list. If the program uses `NO_COPY`, the module is built but not copied.

### `rexglue_get_runtime_files`

Gets the paths of the copied runtime files, for use in install rules.

```
rexglue_get_runtime_files(<target> <out_var>)
```

| Argument | Description |
|---|---|
| `<target>` | The executable target. |
| `<out_var>` | The variable that receives the list. |

```cmake
rexglue_get_runtime_files(foobar foobar_runtime_files)
install(FILES ${foobar_runtime_files} TYPE BIN)
```

Call it after `rexglue_setup_target` or `rexglue_configure_target`. The list can contain generator expressions, so use it only in commands that accept them, such as `install(FILES)`.

The list contains the SDK libraries, the modules, SDL, and the manifest of a [library folder](#library-folder) on Windows. It does not contain the `vulkan` folder on macOS, or the `D3D12` folder, the PDB files and other DLLs on Windows. Install the `D3D12` folder with a separate `install(DIRECTORY)` rule.

## Android

### `rexglue_add_android_apk`

Adds a target that builds a signed Android app from the program. The function is available only in an SDK package that was built for Android. See [Android](android.md) for the complete steps.

```
rexglue_add_android_apk(<name>
  TARGET <library>
  PACKAGE <id>
  LABEL <text>
  [LIBRARIES <target or file>...])
```

| Argument | Description |
|---|---|
| `<name>` | The name of the target and of the APK. |
| `TARGET` | Required. The shared library that contains the program. |
| `PACKAGE` | Required. The Android package name, such as `com.example.foobar`. |
| `LABEL` | Required. The app name that the device shows. |
| `LIBRARIES` | More shared libraries to include, as targets or file paths. |

The APK contains the program, its [runtime files](#runtime-files), `libc++_shared.so` and the libraries from `LIBRARIES`. The build writes it to `<name>/<config>/<name>.apk` in the build folder.

The configure step stops if an argument or a required tool is missing. See [Troubleshooting](android.md#troubleshooting).

## Functions for Additional Targets

The project functions call the functions in this section for you. Use them for targets that you set up yourself, such as a second executable or a shared library.

### `rexglue_configure_target`

Applies the SDK compile settings to an executable and copies the [runtime files](#runtime-files). It does not add recompiled code. Use it for a program that uses the SDK without a manifest.

```
rexglue_configure_target(<target>
  [NO_COPY]
  [NO_AGILITY_SDK]
  [LIBRARY_FOLDER <name>]
  [EXCLUDE <name>...]
  REQUIRED_MODULES <module>...
  [SUPPORTED_DRIVERS <module>...]
  [ON_DEMAND_MODULES <module>...])
```

The arguments are the same as for [`rexglue_setup_target`](#rexglue_setup_target). Link `rex::sdk` yourself. The [module list](#module-list) does not have to contain `rex::kernel` or `rex::ui`. On Windows, the function selects the discrete GPU for the program on systems with two GPUs.

### `rexglue_configure_module_target`

Applies the SDK compile settings to the shared library of a DLL module. The files that codegen generates call it for each `[[modules]]` entry of the manifest.

```
rexglue_configure_module_target(<target> [HOST <host_target>])
```

| Argument | Description |
|---|---|
| `<target>` | The library target. |
| `HOST` | The executable target. The library is built into the folder of the [runtime files](#runtime-files), and building the executable builds the library. |

### `rexglue_apply_target_settings`

Applies the CPU and linker flags that the SDK and the recompiled code need.

```
rexglue_apply_target_settings(<target>)
```

| Platform | Flags |
|---|---|
| All x86_64 platforms | `-msse4.1` |
| Linux x86_64 | `-mcmodel=medium`, and the LLD linker with `--no-relax` |
| Linux aarch64 | `-march=armv8-a` |

On Linux x86_64, the configure step stops if LLD is not installed.

To set the flags yourself, get them as lists. `rexglue_cpu_flags(<out_var>)` returns the compiler flags, and `rexglue_link_flags(<out_var>)` returns the flag that selects LLD. On Linux x86_64, add the linker flag `-Wl,--no-relax` too, because the list does not contain it.

### `rexglue_apply_recomp_settings`

Applies the compiler options for recompiled code and a precompiled header to a target. Call [`rexglue_project`](#rexglue_project) first.

```
rexglue_apply_recomp_settings(<target> <pch_header>)
```

### `rexglue_recomp_options`

Gets the compiler options for recompiled code, based on the [cache variables](#cache-variables).

```
rexglue_recomp_options(<options_var> <optimized_var>)
```

| Argument | Description |
|---|---|
| `<options_var>` | Receives the options for all configurations, as generator expressions. |
| `<optimized_var>` | Receives `ON` if a configuration sets an optimization level. |

### `rexglue_link_host_allocator`

Makes a library use the memory allocator of the SDK.

```
rexglue_link_host_allocator(<target>)
```

Call it for each shared library of your own that exchanges objects such as `std::string` or `std::unique_ptr` with the SDK. Without it, one library can free memory that belongs to the allocator of another. The function has no effect on a static library. Targets from `rexglue_setup_target`, `rexglue_configure_target` and `rexglue_add_module` need no call.

### `rexglue_set_rpath`

Sets the folders in which a target searches for shared libraries, on Linux and macOS. These are the folder of the target and the library folder of an install.

```
rexglue_set_rpath(<target> <origin> [<folder>])
```

`<origin>` is `$ORIGIN` on Linux and `@executable_path` on macOS. `<folder>` is a folder inside the folder of the target. The target searches it first.

### `rexglue_embed_metadata`

Embeds all files of a folder in the program. Read them with `rex::ppc::FindEmbeddedMetadataAsset` from `rex/ppc/image.h`.

```
rexglue_embed_metadata(<target> DIRECTORY <folder> [PREFIX <prefix>])
```

| Argument | Description |
|---|---|
| `<target>` | The target that receives the files. |
| `DIRECTORY` | Required. The folder to embed. |
| `PREFIX` | Text to add in front of each file path. With the prefix `icons`, the path of `foo.png` is `icons/foo.png`. |

### `rexglue_add_codegen`

Adds a target that runs `rexglue codegen` when an input changes. [`rexglue_project`](#rexglue_project) calls it for the manifest of the project.

```
rexglue_add_codegen(<target> MANIFEST <file> OUTPUT_DIR <folder> WORKING_DIRECTORY <folder>
                    TOOL <command...> [MAX_FILE_SIZE <bytes>] [SOURCES <file>...]
                    [BYPRODUCTS <file>...] [LISTS_RECORD <file>])
```

| Argument | Description |
|---|---|
| `<target>` | The name of the target. |
| `MANIFEST` | The [project manifest](manifest.md). |
| `OUTPUT_DIR` | The folder of the generated code, as in [`rexglue_project`](#rexglue_project). |
| `WORKING_DIRECTORY` | The folder to run the tool in. |
| `TOOL` | The command that runs the tool, such as `$<TARGET_FILE:rex::rexglue>`. |
| `MAX_FILE_SIZE` | The maximum size of a generated source file in bytes. |
| `SOURCES` | Generated files that other targets compile. |
| `BYPRODUCTS` | Other generated files. Codegen runs again if one of them is missing. |
| `LISTS_RECORD` | A file with the generated file lists of the last configure step. If codegen changes the lists, CMake configures the project again. |

## Presets

`CMakePresets.json` in the SDK source folder defines presets that build the SDK. Each configure preset builds into `out/build/<preset>` and installs into `out/install/<preset>`.

| Configure preset | Build host | Configurations |
|---|---|---|
| `win-amd64`, `win-arm64` | Windows | debug, release, relwithdebinfo |
| `linux-amd64`, `linux-arm64` | Linux | debug, release, relwithdebinfo |
| `mac-amd64`, `mac-arm64` | macOS | debug, release, relwithdebinfo |
| `linux-amd64-tsan` | Linux | debug, with ThreadSanitizer |
| `android-arm64` | Linux or macOS with the Android NDK | debug, release, relwithdebinfo |

The name of a build preset is the name of the configure preset and the configuration, such as `win-amd64-release`. The build preset of `linux-amd64-tsan` has no suffix. Every build preset has a test preset with the same name, except the Android presets.

```
cmake --preset win-amd64
cmake --build --preset win-amd64-release
```

A project from `rexglue init` has the same configure and build presets for Windows, Linux and macOS, except `linux-amd64-tsan`. It has no test presets. On Linux, its presets call the compilers `clang-20` and `clang++-20`, and the presets of the SDK call `clang` and `clang++`.

## SDK Build Options

These options apply when you build the SDK itself.

| Option | Default | Description |
|---|---|---|
| `REXGLUE_BUILD_TESTS` | `ON` if the SDK is the top level project | Adds the unit tests. Build the target `rextest_check_all` to run them, or `rextest_benchmark_all` to run the benchmarks. |
| `REXGLUE_BUILD_PPC_TESTS` | `OFF` | Adds the tests of PowerPC instructions, which need a PowerPC toolchain. |
| `REXGLUE_ENABLE_TRACY` | `ON` | Adds support for the Tracy profiler, except in the release configuration. |
| `REXGLUE_GPU_METAL` | `OFF` | macOS only. Builds the Metal backend of the [XD3D renderer](../devices/xd3d.md#metal). Needs macOS 26, Xcode 26 and the Metal toolchain of Xcode. |
| `REXGLUE_ENABLE_PERF_COUNTERS` | `ON` | Adds the performance counters and their overlay, except in the release configuration. |
| `REXGLUE_ENABLE_SANITIZERS` | `OFF` | Builds with UndefinedBehaviorSanitizer. |
| `REXGLUE_ENABLE_TSAN` | `OFF` | Builds with ThreadSanitizer. |
| `REXGLUE_VERIFY_HEADERS` | `OFF` | Adds targets that compile each public header alone. |
| `REXGLUE_GCC_INSTALL_DIR` | empty | The GCC installation whose libstdc++ Clang uses, such as `/usr/lib/gcc/x86_64-linux-gnu/13`. Linux only. |
| `REX_PHYSICAL_OFFSET_IN_CODE` | `ON` for a native build on a system with memory pages larger than 4 KB, otherwise `OFF` | Selects how the code translates guest addresses at or above `0xE0000000`. Linux and Android on aarch64 only. See [Address Translation](../runtime/memory.md#address-translation). |

When you install the SDK over an existing install, unchanged files keep their time stamps. Your projects then rebuild only the code that depends on a changed file.

## Updating a Project

A project from an older SDK can include the file `generated/rexglue.cmake`, which the SDK no longer uses. The configure step then stops with an error that lists the changes for your project. Make them once:

1. Delete `generated/rexglue.cmake`, and `codegen.d` in the folder of the generated code.
2. In `CMakeLists.txt`, replace `include(generated/rexglue.cmake)` with these lines:

    ```cmake
    if (REXSDK_DIR)
      add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
    else ()
      find_package(rexglue 0.17.0 REQUIRED CONFIG)
    endif ()
    rexglue_project(foobar OUTPUT_DIR generated/default)
    ```

    Use the name of your project, and the `out_directory_path` of the entrypoint in your manifest.

3. If the compiler reports an error at `kPPCImageConfig` or `PPCImageConfig` in `src/main.cpp`, pass the recompiled module to the `TitleApp` constructor instead:

    ```cpp
    FoobarApp() : TitleApp("foobar", GetRecompiledModule()) {}
    ```
