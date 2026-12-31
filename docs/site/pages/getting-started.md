# Getting Started

In this tutorial, you build and install the SDK, create a project for an Xbox 360 executable, and build and run it. You need the files of a game that you have the right to use, including its executable. Xbox 360 executables are XEX files, and the main one is usually named `default.xex`.

## Install the Tools

Select your system and follow the steps.

=== "Windows"

    1. Install [Visual Studio 2026](https://visualstudio.microsoft.com/downloads/) with the **Desktop development with C++** workload. Under **Optional**, select **C++ Clang Compiler for Windows**. The SDK needs Clang 22 or newer, so update Visual Studio if its version is older.
    2. Open an x64 Developer PowerShell from a PowerShell window:

        ```
        & 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\Launch-VsDevShell.ps1' -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
        ```

        This path is the default for the Community edition. See [Developer PowerShell](https://learn.microsoft.com/en-us/visualstudio/ide/reference/command-prompt-powershell?view=visualstudio#developer-powershell) for other editions and folders.

    Run all commands in this tutorial from this shell. It provides Clang, CMake and Ninja. You need [Git](https://git-scm.com/downloads) to download the SDK.

=== "Linux"

    These steps are for Ubuntu 24.04. On another distribution, install the same tools with its package manager.

    1. Install Clang 20 from the LLVM package repository:

        ```
        sudo apt update
        sudo apt install wget gnupg lsb-release
        wget https://apt.llvm.org/llvm.sh
        chmod +x llvm.sh
        sudo ./llvm.sh 20
        ```

    2. Make it the default Clang, because the build of the SDK calls `clang` and `clang++`:

        ```
        sudo update-alternatives --install /usr/bin/clang clang /usr/bin/clang-20 200
        sudo update-alternatives --install /usr/bin/clang++ clang++ /usr/bin/clang++-20 200
        ```

    3. Install the other tools and libraries:

        ```
        sudo apt install git pipx ninja-build lld-20 g++-13 libstdc++-13-dev \
          libgtk-3-dev libx11-xcb-dev libxss-dev \
          libwayland-dev libwayland-bin wayland-protocols libxkbcommon-dev libdecor-0-dev \
          libasound2-dev libpulse-dev libpipewire-0.3-dev
        ```

    4. Install CMake with `pipx`, because the CMake package of Ubuntu 24.04 is too old. Then open a new terminal:

        ```
        pipx install cmake
        pipx ensurepath
        ```

=== "macOS"

    You need macOS 13.3 or newer.

    1. Install Xcode 26 or newer, which includes Apple Clang 17 or newer.
    2. Install CMake and Ninja with `brew install cmake ninja`.
    3. Install the [Vulkan SDK](https://vulkan.lunarg.com/sdk/home) 1.4.328 or newer. Run `source setup-env.sh` from its folder in the shell that you build from.

CMake must be version 3.30 or newer.

## Build and Install the SDK

1. Clone the repository with its submodules:

    ```
    git clone --recursive https://github.com/rexglue/rexglue-sdk.git
    cd rexglue-sdk
    ```

2. Configure, build and install the SDK. On Windows, the first command downloads the Direct3D 12 Agility SDK from nuget.org. The last command adds the `rexglue` tool to the `PATH` of this shell:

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

3. Check that the shell finds the tool:

    ```
    rexglue --help
    ```

    The command prints a list of commands.

To use `rexglue` in other shells, add the `bin` folder to the `PATH` of your user account. See [CMake](reference/cmake.md#presets) for the presets of other processors.

## Create a Project

1. Go to the folder that you keep your projects in and create a project named `foobar`:

    ```
    rexglue init --project-name foobar --project-root foobar
    ```

    A project name starts with a letter and contains only letters, digits and underscores.

2. Copy the game files into `foobar/assets`, with `default.xex` at the top of that folder. If the executable has another name, change `file_path` in the `[entrypoint]` section of `foobar_manifest.toml`.

3. Change to the project folder. Run the rest of the commands from there:

    ```
    cd foobar
    ```

The project contains these files:

| File | Purpose |
|---|---|
| `foobar_manifest.toml` | The [project manifest](reference/manifest.md), with the path of the XEX and the options for code generation |
| `CMakeLists.txt`, `CMakePresets.json` | The build files |
| `src/main.cpp` | The app class of your program |
| `src/foobar_hooks.cpp` | A place for your own code, such as [hooks](codegen/hooks.md) |

See [Command Line](reference/cli.md#init) for the other options of `rexglue init`.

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

The build runs `rexglue codegen`, which recompiles the XEX into C++ in the folder `generated/default`. It then compiles the C++ code with your own. The result is the program `foobar` in `out/build/<preset>/Debug`, with the SDK libraries next to it.

The first build can stop with analysis errors. The next section shows how to fix them. If the build succeeds, continue with [Run the Project](#run-the-project).

The build creates the `generated` folder again when it is missing or out of date. Exclude it from version control.

## Fix Analysis Errors

To recompile a game, code generation must find the start of each function. It finds most of them without help, but it can miss a function that the game reaches only through a pointer, such as a callback. If other code calls or jumps into code that belongs to no known function, code generation reports an error and writes no files:

```
=== ANALYSIS ERRORS ===
UnresolvedCall (1):
  0x82001234 from 0x82000F00: bl 0x82001234 from 0x82000F00 has a target in no function
Total: 1 errors
Failed: Validation failed: 1 unresolved calls, 0 millicode errors (after 4.2s)
```

The first address is the target of the call or jump. The second is the instruction that makes it. To fix the error:

1. Find the start of the missing function:
    - For `bl`, which is a call, the target address is the start.
    - For `b`, which is a jump, the target can be in the middle of a function. Open the XEX in a disassembler and find the first instruction of the function that contains the target.
2. Add the start address to the `[entrypoint.functions]` table in `foobar_manifest.toml`:

    ```toml
    [entrypoint.functions]
    0x82001234 = {}
    ```

3. Build the project again. Repeat these steps if the build reports more errors.

You can give the length of a function in bytes with `size` if code generation cannot find its end, and set a name with `name`:

```toml
[entrypoint.functions]
0x82001234 = {}
0x82004320 = { size = 0x240 }
0x82009998 = { name = "LoadConfig" }
```

See [Project Manifest](reference/manifest.md#functions) for the other keys. The summary includes millicode errors, which come from the register save and restore helpers that the original compiler added. See [Code Generation](codegen/index.md) for these.

## Run the Project

Start the program and set `title.game_root` to the folder of the game files:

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

The program opens a window and starts the game. If it does not, read the log file in the `logs` folder. See [Logging](app/logging.md) for its location.

You can change any setting on the command line in the same way, such as `--gpu.vsync=false`. See [Settings](app/settings.md) for the list.

## Next Steps

- [Hooks](codegen/hooks.md) shows how to replace a function of the game with your own code.
- [App Lifecycle](app/app-lifecycle.md) explains the app class in `src/main.cpp`.
- [Creating Modules](modules/creating-modules.md) shows how to add a module to your program.
- [Android](reference/android.md) shows how to build the project as an Android app.

## Troubleshooting

### Building the SDK

| Message | Solution |
|---|---|
| `Git submodule '<name>' is not initialized.` | Run `git submodule update --init --recursive` in the SDK folder. |
| `ReXGlue requires the Clang compiler` | Configure with a preset, which selects Clang. If the build folder was configured with another compiler, delete the folder first. |
| `ReXGlue requires Clang 20 or newer` | Install Clang 20. On Linux, run `clang --version` to check that `clang` is this version. |
| `ReXGlue requires Clang 22 or newer on Windows` | Update Visual Studio 2026, or install LLVM 22 or newer. |
| `ReXGlue requires AppleClang 17 or newer` | Install Xcode 26 or newer. |
| `ReXGlue links with lld on Linux x86_64.` | Install `lld-20`. |
| `fxc.exe, which compiles the Direct3D 12 shaders, was not found.` | Add a Windows 10 or Windows 11 SDK in the Visual Studio Installer. |
| `Could not find _moltenvk_dylib` or `Could NOT find Vulkan`, on macOS | Install the Vulkan SDK 1.4.328 or newer and source its `setup-env.sh` in this shell. |

Configure again after each of these changes.

### Building the Project

| Message | Solution |
|---|---|
| `Could not find a package configuration file provided by "rexglue"` | Run the install step of the SDK again, or add `-DCMAKE_PREFIX_PATH=<folder>` to the configure command. The folder is the install folder of the SDK, such as `out/install/win-amd64`. |
| `The ReXGlue SDK package was built against libstdc++ 13, but the C++ compiler of this project ...` | Your project and the SDK package must use the same major version of the C++ standard library. The released Linux packages use libstdc++ 13, so install `g++-13` and `libstdc++-13-dev`. See [CMake](reference/cmake.md#c-standard-library-on-linux) for other solutions. |
| `This project includes generated/rexglue.cmake, which an earlier SDK wrote.` | Make the two edits that the message lists. See [Updating a Project](reference/cmake.md#updating-a-project). |

### Running the Project

| Message | Solution |
|---|---|
| `--game_data_root was not provided` | Set `title.game_root` to the folder of the game files, or to a content package or disc image of the game. The message uses an older name of this setting. |
| `--game_data_root <path> does not exist` | Check the path in `title.game_root`. A relative path starts from the folder that you run the command in. |
| `unknown setting '<name>' from CommandLine` | The program ignores this option. Check the name in [Settings](app/settings.md). |
