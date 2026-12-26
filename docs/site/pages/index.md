# ReXGlue SDK

ReXGlue is an experimental toolset for studying Xbox 360 software and hardware. It recompiles the PowerPC code of an Xbox 360 executable, the XEX, into C++ and compiles that C++ into a native PC program. The program runs against the SDK libraries, which take the place of the console's kernel, system software and devices.

!!! note "Purpose"
    ReXGlue is for education and research. It is not a tool for porting, cloning or redistributing existing games. The SDK contains no game code or data. Use it only with executables you have the right to use.

The SDK has build presets for Windows, Linux and macOS, each for x86-64 and ARM64, and one for Android on ARM64 (see [Android](android.md)). Graphics run on Direct3D 12 (Windows) or Vulkan.

The diagram shows the two stages, the build and the run. The [Glossary](reference/glossary.md) explains guest, host, title and the other SDK terms.

```mermaid
flowchart TB
    subgraph build["Build Time"]
        init["rexglue init"] --> manifest["Manifest"]
        xex["XEX"] --> codegen["rexglue codegen"]
        manifest --> codegen
        codegen --> gen["Generated C++"]
        gen --> compiler["C++ compiler"]
        own["Your code"] --> compiler
    end
    subgraph run["Runtime"]
        prog["Program"] -- links --> linked["SDK libraries"]
        linked -- loads --> systems["System libraries"]
        linked -- loads --> drivers["Driver modules"]
        systems -- calls --> drivers
        drivers -- calls --> host["Host APIs"]
    end
    compiler --> prog
```

## Build Time

The SDK's `rexglue` command line tool builds a program in two steps:

- `rexglue init` creates a project. It writes these files into the project folder.
    - The project manifest, a TOML file with the path of the XEX and the settings for recompiling it.
    - `CMakeLists.txt` and `CMakePresets.json`, the build files.
    - `src/main.cpp`, which declares the program class.
    - `src/<name>_hooks.cpp`, a file for your hooks.
- `rexglue codegen` reads the XEX and the manifest and writes the generated C++, with one C++ function for each PowerPC function it finds.

You build the project with CMake. The build runs `rexglue codegen` before it compiles, and runs it again when the manifest, an XEX or a hook source file changes. The C++ compiler then compiles the generated C++ together with your own code, such as hooks, into one executable that links the SDK.

A game can load further XEX files while it runs. The manifest lists each one as a [DLL module](reference/glossary.md#dll-module), and the build compiles it into a shared library next to the executable.

`rexglue` is a separate program. The build runs it, and the program it builds never links or loads it.

See [Getting Started](getting-started.md) for the commands and [Codegen Pipeline](codegen/codegen-pipeline.md) for what codegen does.

## Runtime

The program links the SDK through the `rex::sdk` CMake target. These are the linked libraries:

- `rexbase` provides settings, logging and the host platform code (threads, files, timers, sockets and dynamic libraries). It holds `rex::Init`, which loads the system libraries and the driver modules at startup.
- `rexppc` provides `PPCContext`, the guest register state that every recompiled function receives, and the routing of hardware register accesses.
- `rexxenos` holds the register, format and texture layout definitions of the Xenos GPU, and the shader front end that parses, analyzes and disassembles microcode. It is a static library.
- `rexkernel` provides the exports of `xboxkrnl`, the kernel of the console. It holds guest memory, the 32 bit address space of the console mapped into the host process, and `TitleRuntime`, which loads and runs the game.
- `rexxam` provides the exports of XAM, the part of the console's system software for profiles, UI and input.
- `rexxbdm` provides the exports of XBDM, the console's debug monitor.
- `rexapp` provides `App` and `TitleApp`, the base classes of the program.

At startup `App::Init` calls `rex::Init`, which works in three steps.

1. It loads the eight [system libraries](app/modules.md#system-libraries) by name. `rexxam`, `rexxbdm` and `rexkernel` are among the linked libraries. The program never links the other five.

    | Library | Provides |
    |---|---|
    | `rexfilesystem` | The filesystem that the game files are mounted in |
    | `rexhid` | `IInputSystem`, for input |
    | `rexapu` | `IAudioSystem`, for audio |
    | `rexui` | `IUISystem`, for the window and the UI |
    | `rexgpu` | `IGraphicsSystem`, for graphics |

2. It connects the eight as [SDK modules](reference/glossary.md#sdk-module). An SDK module serves interfaces that other code looks up by name (see [Modules](app/modules.md)).
3. It starts them. Each system loads the driver modules that its setting selects, such as `rexgpu-xenos-vulkan` when `gpu.driver` is `xenos-vulkan`. The settings are `apu.driver`, `hid.drivers`, `ui.driver` and `gpu.driver`.

The systems call the drivers, and the drivers call host APIs such as Direct3D 12, Vulkan, SDL3 and XInput.

`TitleApp` runs the game. It holds a `TitleRuntime`, and `TitleApp::LaunchTitle` calls two methods on it. `TitleRuntime::Load` maps guest memory, reads the XEX image and mounts the game files. `TitleRuntime::Launch` attaches the game to the graphics, audio, input and UI systems and starts its main thread. The class in your `main.cpp` derives from `TitleApp`, and the `REX_TITLE_APP` macro in that file makes the calls.

See [Binaries and Modules](appendix/binaries-and-modules.md) for every library and driver module.

## How Recompiled Code Reaches the Host

```mermaid
flowchart LR
    code["Recompiled code"] -- import call --> exports["Kernel exports"]
    code -- load and store --> mem["Guest memory"]
    code -- register access --> mmio["MMIO blocks"]
    exports --> services["Kernel services"]
    mmio -- GPU block --> gfx["Graphics system"]
    mmio -- APU block --> xma["XMA decoder"]
    gfx --> driver["Graphics driver"]
```

Recompiled code reaches the host in three ways:

- A call to an imported function is a call to the kernel export of the same name with an `__imp__` prefix. A call to `NtCreateFile` becomes a call to `__imp__NtCreateFile`. The SDK implements each export in `rexkernel`, `rexxam` or `rexxbdm`. The kernel exports call the kernel services of the runtime, which provide threads, objects, files and memory.
- A load or store reads or writes guest memory through `base`, the host pointer to guest memory that every recompiled function receives.
- A read or write of a hardware register goes to one of two memory mapped register ranges, the MMIO blocks, one for the GPU and one for the audio processor (APU). The runtime routes the GPU block to the graphics system, which passes the register to the graphics driver. The XMA decoder, which decodes the console's XMA audio format, handles the APU block.

## Where to Go Next

- [Getting Started](getting-started.md): install the tools, build the SDK and run a first project.
- [Code Generation](codegen/codegen-pipeline.md): how `rexglue codegen` turns the XEX into C++.
- [App](app/app-lifecycle.md): the `App` class, SDK modules, settings and logging.
- [Runtime](runtime/lifecycle.md): how `TitleRuntime` loads and runs the game, guest memory and the kernel services.
- [Filesystem](filesystem/filesystem.md): how guest paths reach host files.
- [Devices](devices/graphics.md): the graphics, audio, input and UI systems and their drivers.
- [Reference](reference/cli.md): the command line, the manifest, CMake and the API.
- [Appendix](appendix/binaries-and-modules.md): lookup tables for the libraries and driver modules, log categories, shims and threads.
