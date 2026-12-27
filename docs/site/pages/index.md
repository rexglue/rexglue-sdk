# ReXGlue SDK

ReXGlue is an experimental toolset for studying Xbox 360 software and hardware. It recompiles the PowerPC code of an Xbox 360 executable, a XEX file, into C++ and builds that C++ into a native program. The SDK libraries take the place of the kernel, the system software and the devices of the console.

You can use the SDK to:

- Read the code of a game as C++, and run it in a debugger or a profiler.
- Replace or observe functions of the game with hooks written in C++.
- Study how a game uses the kernel, the memory and the GPU of the console.
- Replace parts of the SDK, such as the renderer or the audio output, with your own modules.

!!! note "Purpose"
    ReXGlue is for education and research. The SDK contains no game code or data. Use it only with executables that you have the right to use, and do not use it to clone or redistribute games.

## How It Works

```mermaid
flowchart LR
    xex["XEX"] --> codegen["rexglue codegen"]
    codegen --> gen["Generated C++"]
    gen --> compiler["C++ compiler"]
    own["Your code"] --> compiler
    compiler --> program["Program"]
    program --> sdk["SDK libraries"]
```

The `rexglue` command line tool creates a project and generates the C++ code. CMake compiles this code together with your own and links it to the SDK. When the program runs, it reads the other files of the game, such as textures and sounds, from a folder, a content package or a disc image.

## Supported Platforms

| Platform | Processor | Graphics API |
|---|---|---|
| Windows | x86-64, ARM64 | Direct3D 12, Vulkan |
| Linux | x86-64, ARM64 | Vulkan |
| macOS | x86-64, ARM64 | Vulkan, through MoltenVK |
| [Android](reference/android.md) | ARM64 | Vulkan |

## Where to Go Next

Start with [Getting Started](getting-started.md) to build the SDK and run your first project. The other sections cover one subject each:

| Section | Contents |
|---|---|
| [App](app/app-lifecycle.md) | The app class of your program, settings and logging |
| [Modules](modules/index.md) | The modules of the SDK, and how to write your own |
| [Code Generation](codegen/index.md) | How the SDK turns a XEX into C++, and how to hook functions |
| [Shaders](shaders/index.md) | How to translate the shaders of a game for your own renderer |
| [Runtime](runtime/index.md) | How a game loads and runs, its memory, the kernel and the filesystem |
| [Systems](devices/graphics.md) | Graphics, audio, input and UI |
| [Reference](reference/cli.md) | The command line, the project manifest, CMake, Android, errors and the API |
| [Contributing](contributing/index.md) | How to test, measure and submit changes to the SDK |

The [Glossary](reference/glossary.md) explains the terms that these pages use, such as guest, host and title.
