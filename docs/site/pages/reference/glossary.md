# Glossary

This page explains the acronyms and the SDK terms that the other pages use. The site shows a tooltip for the acronyms and for some of the terms where they appear.

## Acronyms

### APC

Asynchronous procedure call, a function queued to run on a guest thread.

### APU

The Xbox 360 audio hardware and its register block at `0x7FEA0000`.

### CPU

The central processor, here the PowerPC CPU of the Xbox 360.

### D3D12

Direct3D 12.

### DLL

Dynamic link library. A DLL that a game loads is recompiled as a DLL module.

### DPC

Deferred procedure call, work that the kernel queues to run on the `Kernel Dispatch` thread.

### EDRAM

The embedded memory of the Xenos GPU that render targets are drawn into.

### GDFX

Game Disc File System, the filesystem of an Xbox 360 disc image.

### GPU

The graphics processor, here the Xenos GPU of the Xbox 360.

### HID

Human interface device. The `hid.*` settings cover input devices.

### IRQL

Interrupt request level, the kernel priority level that a guest thread runs at, kept in its [PCR](#pcr). Deferred procedure calls run only while the level is below the dispatch level.

### LFE

Low frequency effects, the subwoofer channel of a surround stream.

### MMIO

Memory mapped I/O, device registers that a game reads and writes at memory addresses. The GPU block is at `0x7FC80000` and the APU block at `0x7FEA0000`.

### MnK

Mouse and keyboard. The `hid.mnk_*` settings turn them into a gamepad.

### MSVC

Microsoft Visual C++, the compiler that built the game code that ReXGlue recompiles.

### PCR

Processor control region, the kernel data structure of a guest thread, one for each guest thread. Guest code reaches it through register r13.

### PM4

The packet format of the GPU command stream.

### PPC

PowerPC, the CPU architecture of the Xbox 360.

### SDL3

Simple DirectMedia Layer 3, the window, input and audio library behind the `-sdl3` driver modules.

### SEH

Structured exception handling, which is `__try`, `__except` and `__finally` in the source of the game.

### STFS

Secure Transacted File System, the package format of downloaded content and saves.

### SVOD

Secure Virtual Optical Drive, the package format of a disc installed to storage.

### TLS

Thread local storage.

### TOML

The text format of the manifest and the config file.

### VMX128

The vector instruction set of the Xbox 360 CPU, with 128 vector registers.

### XAM

Xbox Application Manager, the part of the Xbox 360 system software with the services that games use, such as input, UI, content, profiles and achievements. `rexxam` implements its exports.

### XBDM

The Xbox 360 debug monitor module, `xbdm.xex`.

### XDBF

The data section of a title executable with achievements, strings and icons.

### XEX

The Xbox 360 executable format.

### XInput

The Windows gamepad API behind `rexhid-xinput`.

### XMA

The Xbox 360 compressed audio format, a variant of Windows Media Audio Professional that the console decodes in hardware.

### XUID

The 64 bit ID of a user profile.

## SDK Terms

### Binary

A XEX that codegen recompiles, which is the entrypoint or a [DLL module](#dll-module).

### Chunk

A piece of a function that the compiler placed away from the function body. See [`[functions]`](manifest.md#functions).

### Codegen

The step, run by `rexglue codegen`, that analyzes the PowerPC code of the XEX files in the manifest and writes the C++ that replaces them. See [Codegen Pipeline](../codegen/codegen-pipeline.md).

### Console Overlay

The UI overlay that shows the log and takes commands. Its hotkey is the backtick key, set by `ui.bind.console`. See [Overlays and Dialogs](../devices/ui.md#overlays-and-dialogs).

### Container

A file that holds a file tree, which is an STFS or SVOD package or a GDFX disc image.

### Detour

A function hook that wraps the original function. Its body must call the original on every path, and the original stays callable as `__imp__name`. See [Hooks](../codegen/hooks.md).

### DLL Module

A XEX of the game other than the entrypoint, such as a DLL that the game loads while it runs. Codegen recompiles it as its own binary, named by its DLL file name without the extension. Not an [SDK module](#sdk-module).

### Driver

The host implementation a system runs, such as SDL3 audio or Vulkan graphics.

### Driver Context

What a driver receives from the SDK, which is an `IDriverContext` when it starts and the game interfaces when a game attaches. See [Writing a Driver](../devices/driver-context.md).

### Driver Module

A shared library that provides drivers, such as `rexapu-sdl3`, `rexhid-xinput` or `rexgpu-xenos-vulkan`. A program loads it by name and never links it.

### Entrypoint

The main XEX of a project, the `[entrypoint]` table of the manifest. Every other binary is a DLL module. The address where a binary starts running is its [start address](#start-address).

### FFmpeg

The media library that decodes XMA audio.

### Function Table

The table in guest memory that maps a guest address to its recompiled host function. See [Function Table](../codegen/generated-code.md#function-table).

### Game Root

The folder that holds the entrypoint and the DLLs of a game, or a package or disc image file that holds them. `[project].game_root` sets it for codegen, and `title.game_root` sets it for the running program.

### Graphics Family

The type of graphics driver a program requires, `kXenos` or `kNone`.

### Guest

The Xbox 360 side, which is the recompiled code with its memory, threads and paths.

### Headless

The state of the UI system when it has no window. That is the case when `ui.driver` is `none`, when the UI driver reports no display, or when the window failed to open. Prompts are then canceled immediately. See [Headless](../devices/ui.md#headless).

The setting `kernel.headless` is separate. It makes the system dialogs of the game return immediately.

### Hook

Host code that replaces or runs inside a recompiled function. A function hook replaces a whole function, a detour calls the original as well, and a mid function hook runs at one instruction. See [Hooks](../codegen/hooks.md).

### Host

The PC side, which is the operating system, the devices and the native program.

### Idle Pad

A virtual gamepad on user 0 that never presses anything, so a game that waits for a controller starts without one. See [Input](../devices/input.md).

### Image

The address range that a binary is loaded at.

### ImGui

Dear ImGui, the immediate mode GUI library that draws the UI overlays.

### Interface

A class declared with `REX_DECLARE_INTERFACE` that a module provides and code finds by name and version. See [Interfaces](../app/modules.md#interfaces).

### Jump Table

The branch targets of a `bctr` instruction, which codegen recompiles as a `switch`.

### Kernel Export

A host function that takes the place of a function that a game imports from `xboxkrnl`, XAM or XBDM.

### Kernel Module

One of `xboxkrnl.exe`, `xam.xex` and `xbdm.xex`, which the runtime creates. A kernel export belongs to one of them.

### Kernel Services

The objects, threads, files and memory that the runtime provides to a game through the kernel exports. See [Kernel Services](../runtime/kernel.md).

### Layer

One of three things, depending on the page:

- In settings, the source that wrote a value, which is default, title, file, environment, command line, runtime or lock. A value from the same or a higher layer replaces it. See [Layers](../app/settings.md#layers).
- In the manifest, the [shared layer](#shared-layer) holds the keys that apply to every binary.
- In the filesystem, one of the sources a mount reads in order, such as a VFS overlay laid over the game source. See [VFS Overlays](../filesystem/filesystem.md#vfs-overlays).

### Link

A short name such as `game:` that stands for a device path. See [Links and Mounts](../filesystem/filesystem.md#links-and-mounts).

### Log Category

A `LogCategory`, a named log channel with its own level. See [Logging](../app/logging.md).

### Manifest

The TOML file that lists the binaries `rexglue codegen` recompiles and their settings. See [Project Manifest](manifest.md).

### Module

One of four things, depending on the page:

- An [SDK module](#sdk-module), a part of the SDK that the app loads. The app pages mean this.
- A [driver module](#driver-module), a shared library that provides drivers.
- A [DLL module](#dll-module), a XEX of the game other than the entrypoint. The manifest, the `rexglue` commands and the codegen pages mean this.
- A [kernel module](#kernel-module), one of `xboxkrnl.exe`, `xam.xex` and `xbdm.xex`.

### Mount

A device path mapped to a source of files, which is a host folder, a package or disc image file, files in host memory, a null device or a file tree from a [provider](#provider). See [Links and Mounts](../filesystem/filesystem.md#links-and-mounts).

### Overlay

In the UI, an SDK window that ImGui draws on top of the game and that a hotkey shows and hides. See [Overlays and Dialogs](../devices/ui.md#overlays-and-dialogs). In the filesystem, a [VFS overlay](#vfs-overlay).

### Pin

A reference from `IObjectTable::Get` that keeps a kernel object valid for the length of a call. See [Kernel Services](../runtime/kernel.md).

### Present Thread

The thread that shows finished frames in the window. See [Graphics](../devices/graphics.md).

### Provider

A class of your project that implements `IFileSystemProvider` and supplies a file tree from code, as the game, a VFS overlay or a mount. See [File System Providers](../filesystem/filesystem.md#file-system-providers).

The graphics provider is unrelated. It is the object of a graphics driver that holds the connection to the host GPU. See [Presenting](../devices/graphics.md#presenting).

### Recipient

The read and write functions that receive the game's accesses to a GPU or APU register block. See [Attaching a Recipient](../runtime/memory.md#attaching-a-recipient).

### Register Sharing

A property of a recompiled function that uses the register values of its caller and has none of its own. Codegen sets it for code that continues the work of its caller, such as a handler block of an SEH scope that the compiler emitted as a separate function. The manifest key is `share_registers`.

### rexglue

The command line tool that creates projects and recompiles the XEX of a game into C++. See [Command Line](cli.md).

### SDK Module

An object that implements `rex::IModule`, which `rex::Init` connects and initializes. Most SDK modules live in a shared library that the app loads by name. See [Modules and Interfaces](../app/modules.md). Not a [DLL module](#dll-module) or a [kernel module](#kernel-module), which are parts of the game.

### Settings Class

A class derived from `SettingOwner` that declares settings.

### Settings Overlay

The UI overlay that lists every setting and changes it. Its hotkey is F4, set by `ui.bind.settings`. See [Overlays and Dialogs](../devices/ui.md#overlays-and-dialogs).

### Shared Layer

The manifest keys outside `[project]`, `[entrypoint]` and `[[modules]]`, which apply to every binary. See [Layout](manifest.md#layout).

### Shim

An SDK function that replaces a library function inside the game, such as `memcpy`. A shim is a function hook that the SDK provides. See [Shims](../runtime/shims.md).

### spdlog

The logging library behind the SDK log.

### Stamp

A file in which codegen stores a fingerprint of its inputs, to skip a binary when nothing changed. See [Incremental Output](../codegen/codegen-pipeline.md#incremental-output).

### Start Address

The address of the function where a binary starts running. Codegen names that function `xstart`.

### System

One of `IInputSystem`, `IAudioSystem`, `IUISystem` or `IGraphicsSystem`, which connect the game to the host through drivers.

### System Library

One of the eight libraries that an `App` loads by name at every start, which are `rexfilesystem`, `rexhid`, `rexapu`, `rexui`, `rexgpu`, `rexxam`, `rexxbdm` and `rexkernel`. Each holds one SDK module. See [System Libraries](../app/modules.md#system-libraries).

### Title

The Xbox 360 game program that is recompiled and run. A title is the game, in Xbox 360 terms, and SDK names use `Title`.

### Title Workspace

The memory that XAM allocates from on behalf of the game, through `ITitleWorkspace`. See [Title Workspace](../runtime/kernel.md#title-workspace).

### Tool Mode

A runtime with no image selector, which tools such as `rexglue` use to read a XEX. It loads the kernel and mounts the game files, but installs no recompiled code.

### UI Thread

The thread that called `App::Init`.

### User

On the input pages and in the XAM exports, one of the four controller slots, 0 to 3, that a game reads input from. Elsewhere, the person who runs the program.

### Variant

A release of a title whose executable differs from another release, such as a Western and an Asian release whose functions sit at other addresses. One project can build every variant into one executable. The executable runs the variant whose section digest matches the game files. See [Variants](../codegen/variants.md).

### VFS Overlay

A read only source of files laid over a mount. Its files replace those below it. See [VFS Overlays](../filesystem/filesystem.md#vfs-overlays).

### Video Mode

The display mode that the game reads, which is the resolution and refresh rate it renders for. See [UI](../devices/ui.md).

### Write Watch

A one shot watch on a physical page that calls its listeners on the next write, including host writes through `GuestMemory`.

### Xenos

The GPU of the Xbox 360. A Xenos graphics driver emulates it on Direct3D 12 or Vulkan, and the `gpu.xenos.*` settings apply to both.

### XThread

The kernel thread object of a guest thread.
