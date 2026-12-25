# Getting Started

Build and install the SDK, then create, build and run a project from an Xbox 360 executable.

The SDK's `rexglue` command line tool has two commands for projects. `rexglue init` creates a project, and `rexglue codegen` recompiles a XEX, the executable file format of the Xbox 360, into C++. The project build runs `rexglue codegen` for you, so you call `rexglue` yourself only to create the project.

## Install the Tools

Every system needs CMake 3.25 or newer and Ninja. The compiler differs by system:

| System | Compiler | With it |
|---|---|---|
| Windows | Clang 22 or newer | |
| Linux | Clang 20 or newer | lld 20 on x86_64, and the GCC 13 libstdc++ from `g++-13` and `libstdc++-13-dev` |
| macOS | Apple Clang 17 or newer | |

=== "Windows"

    1. Install [Visual Studio 2026](https://visualstudio.microsoft.com/downloads/) with the **Desktop development with C++** workload. Under **Optional**, select **C++ Clang Compiler for Windows**. If its Clang is older than 22, update Visual Studio. The workload includes a Windows SDK, whose `fxc` compiles the Direct3D 12 shaders.
    2. Open an x64 Developer PowerShell from a PowerShell window:

        ```
        & 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\Launch-VsDevShell.ps1' -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
        ```

        This is the default install folder for Visual Studio 2026 Community. The path changes with your edition and install location. See [Developer PowerShell](https://learn.microsoft.com/en-us/visualstudio/ide/reference/command-prompt-powershell?view=visualstudio#developer-powershell) in the Visual Studio docs.

        Run all commands on this page from this shell.

=== "Linux"

    1. Install Clang 20 and lld 20, and a GCC for its C++ standard library, libstdc++. The released SDK packages are built against libstdc++ 13, so install `g++-13` and `libstdc++-13-dev` to build projects against a released package. Such a project then uses GCC 13 when a newer GCC is installed next to it. An SDK that you build from source uses the newest GCC on the machine.
    2. Install the build dependencies. On Ubuntu 24.04 or newer:

        ```
        sudo apt install cmake ninja-build libgtk-3-dev libx11-xcb-dev libxss-dev \
          libwayland-dev libwayland-bin wayland-protocols libxkbcommon-dev libdecor-0-dev \
          libasound2-dev libpulse-dev libpipewire-0.3-dev
        ```

    The build needs no Vulkan SDK. The Vulkan headers and the Vulkan Memory Allocator are submodules of the repository.

=== "macOS"

    1. Use macOS 13.3 or newer, and install Xcode 26 or newer.
    2. Run `brew install cmake ninja`.
    3. Install the LunarG Vulkan SDK 1.4.328 or newer, and source its `setup-env.sh` in the shell you build from. macOS is the only platform that needs the Vulkan SDK to build. The ReXGlue install step copies the Vulkan loader and MoltenVK from it. The Vulkan headers and the Vulkan Memory Allocator are submodules of the repository.

## Build and Install the SDK

1. Clone the repository with its submodules.

    ```
    git clone --recursive https://github.com/rexglue/rexglue-sdk.git
    cd rexglue-sdk
    ```

2. Configure, build and install the SDK. The third command adds the `bin` folder of the install to `PATH`, and the shell then finds `rexglue`.

    === "Windows"

        ```
        cmake --preset win-amd64
        cmake --build out/build/win-amd64 --target install
        $env:PATH = "$PWD\out\install\win-amd64\bin;$env:PATH"
        ```

    === "Linux"

        ```
        cmake --preset linux-amd64
        cmake --build out/build/linux-amd64 --target install
        export PATH="$PWD/out/install/linux-amd64/bin:$PATH"
        ```

    === "macOS"

        ```
        cmake --preset mac-arm64
        cmake --build out/build/mac-arm64 --target install
        export PATH="$PWD/out/install/mac-arm64/bin:$PATH"
        ```

        On an Intel Mac, use `mac-amd64` in place of `mac-arm64`.

    The `PATH` change lasts for this shell only. Add the folder to your user `PATH` to keep it.

3. Run `rexglue --help`. It prints the list of commands. If the shell does not find `rexglue`, the `PATH` line did not run in this shell.

See [CMake](reference/cmake.md#presets) for the other presets, and [Android](android.md) to build a project as an Android app.

## Create a Project

A project is a folder with a CMake build that turns one XEX into a native program.

1. Create the project in a new folder `foobar`.

    ```
    rexglue init --project-name foobar --project-root foobar
    ```

2. Copy the game files into `foobar/assets`. The manifest names `assets/default.xex` as the executable. For an executable with another name, change `[entrypoint].file_path` in the manifest.
3. Change to the project folder. The commands on the rest of this page run from `foobar`.

    ```
    cd foobar
    ```

`rexglue init` writes these files into `foobar`:

- `foobar_manifest.toml`, the [project manifest](reference/manifest.md). It holds the path of the XEX and the settings for recompiling it.
- `CMakeLists.txt` and `CMakePresets.json`, the build files. `CMakeLists.txt` finds the SDK and calls `rexglue_project`, which connects the build to codegen.
- `src/main.cpp`, which declares the program, and `src/foobar_hooks.cpp`, for your own code.

A project name starts with a letter and contains only letters, digits and `_`, because it starts the names of the generated C++ files and functions. See [`init`](reference/cli.md#init) for all options.

The project finds the SDK without a path in its files. The install step of the SDK registered the install folder with CMake (the user package registry), and `find_package(rexglue)` reads it from there. When the folder is not registered, `init` prints it. Pass it at configure as `-DCMAKE_PREFIX_PATH=<folder>`.

## Build the Project

=== "Windows"

    ```
    cmake --preset win-amd64
    cmake --build --preset win-amd64-debug
    ```

=== "Linux"

    ```
    cmake --preset linux-amd64
    cmake --build --preset linux-amd64-debug
    ```

=== "macOS"

    ```
    cmake --preset mac-arm64
    cmake --build --preset mac-arm64-debug
    ```

    On an Intel Mac, use `mac-amd64` and `mac-amd64-debug`.

The build first runs `rexglue codegen`, which writes the generated C++ to `generated/default`, and then compiles it with your code. The `generated` folder is build output. The build writes it again when it is missing or out of date. Exclude it from version control. The program is `foobar` in `out/build/<preset>/Debug`, next to the SDK libraries that the build copies there.

## Fix Analysis Errors

The first build of a new project can stop in codegen. Codegen finds the functions of the XEX by following calls and branches from the functions it has at the start (see [Codegen Pipeline](codegen/codegen-pipeline.md#analysis)). It knows most functions from `.pdata`, a table of function starts in the XEX. A function that is missing from that table and is reached only through a pointer can stay unknown, for example:

- a virtual function of a class without RTTI data, since codegen finds the vtables, the tables of virtual function pointers, through the RTTI data
- a callback, passed to another function as an argument

Before codegen writes any file, it checks every direct call (`bl`) and branch (`b`). A target that is outside the current function and inside no function that codegen has found is an error. The log lists each error, and the build ends with a summary.

```
=== ANALYSIS ERRORS ===
UnresolvedCall (1):
  0x82001234 from 0x82000F00: bl 0x82001234 from 0x82000F00 has a target in no function
Total: 1 errors
Failed: Validation failed: 1 unresolved calls, 0 millicode errors (after 4.2s)
```

The first address is the target and the second is the instruction that branches to it. Codegen writes no generated files while an error remains.

The summary counts a second type of error, in the register save and restore helpers of the compiler (millicode). See [Restore Exits and Millicode](codegen/codegen-pipeline.md#restore-exits-and-millicode) for those.

To fix an error, add the missing function to the `[entrypoint.functions]` table of `foobar_manifest.toml`, then build again. The table under `[entrypoint]` applies to the main XEX, and the manifest page shows the same table for a DLL module. For a `bl`, the target address is the start of the missing function, so add that address. For a `b`, the target can be in the middle of a function. Open the XEX in a disassembler, go to the target address and find the first instruction of the function that contains it. Add that address.

```toml
[entrypoint.functions]
0x82001234 = {}
0x82004320 = { size = 0x240 }
0x82009998 = { name = "LoadConfig" }
```

- `{}` marks a function start. Codegen finds the end.
- `size` gives the length in bytes, for a function whose end codegen cannot find.
- `name` replaces the default name, which is `sub_` and the address, such as `sub_82009998`.

See [`[functions]`](reference/manifest.md#functions) for the other keys, and [Project Manifest](reference/manifest.md) for jump tables and the other tables.

## Run the Project

Start the program with the game root, the folder that contains `default.xex`. The game files are inside the project, so that folder is `assets`:

=== "Windows"

    ```
    out/build/win-amd64/Debug/foobar.exe --title.game_root=assets
    ```

=== "Linux"

    ```
    ./out/build/linux-amd64/Debug/foobar --title.game_root=assets
    ```

=== "macOS"

    ```
    ./out/build/mac-arm64/Debug/foobar --title.game_root=assets
    ```

`title.game_root` is a setting. Give any setting on the command line as `--name=value`, for example `--gpu.vsync=false`. Error messages call this setting `--game_data_root`, its older name. See the [Settings Reference](reference/cvars.md) for every setting.

## Troubleshooting

| Message | Fix |
|---|---|
| `ReXGlue requires the Clang compiler` | Configure with a preset, since the presets select Clang. If the build folder was configured with another compiler, delete it and configure again. |
| `ReXGlue requires Clang 20 or newer` | Install Clang 20 or newer. |
| `ReXGlue requires Clang 22 or newer on Windows` | Update Visual Studio 2026 to the version that provides Clang 22, or install LLVM 22 or newer. |
| `ReXGlue requires AppleClang 17 or newer` | Install Xcode 26 or newer. |
| `The ReXGlue SDK package was built against libstdc++ 13, but the C++ compiler of this project ... uses libstdc++ 14` | The Linux SDK packages are built against libstdc++ 13, and a project must use the same major version. With two versions in one process, the program crashes at startup. Install `g++-13` and `libstdc++-13-dev`. To use another compiler setup, set the CMake cache variable `REXSDK_DIR` to build the SDK from source with the project, where the check does not apply (see [SDK Discovery](reference/cmake.md#sdk-discovery)). A package built against another standard library, such as libc++, gives the same error with that library in the message. |
| `fxc.exe, which compiles the Direct3D 12 shaders, was not found` | Add a Windows 10 or Windows 11 SDK in the Visual Studio Installer and configure again. |
| `Could NOT find Vulkan` | Only macOS looks for the SDK. Install the LunarG Vulkan SDK 1.4.328 or newer and source its `setup-env.sh`. Older SDKs include a MoltenVK that reports less than Vulkan 1.4. |
| `Could not find a package configuration file provided by "rexglue"` | Install the SDK again, which registers it for CMake, or set the `CMAKE_PREFIX_PATH` environment variable, or pass `-DCMAKE_PREFIX_PATH=<folder>` at configure, with the SDK install folder, such as `out/install/win-amd64`. To build the SDK from source with the project, set the CMake cache variable `REXSDK_DIR` to the SDK source folder (see [SDK Discovery](reference/cmake.md#sdk-discovery)). |
| `This project includes generated/rexglue.cmake, which an earlier SDK wrote` | The project was made with an earlier SDK. Make the two edits that the message lists. See [Updating a Project](reference/cmake.md#updating-a-project). |
| `--game_data_root was not provided` | Pass `--title.game_root` with the folder of the game files, or with a disc image of the game. |
| `unknown setting '<name>' from CommandLine` | A warning, and the option is ignored. Check the name in the [Settings Reference](reference/cvars.md). |
