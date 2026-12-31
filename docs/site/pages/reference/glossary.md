# Glossary

This page explains the terms and acronyms that the other pages use. Move the pointer over an underlined term on any page to see a short explanation.

## SDK Terms

### Binary

An executable of the game that codegen recompiles. It is either the [entrypoint](#entrypoint) or a [DLL module](#dll-module).

### Chunk

A part of a function that the compiler placed away from the rest of the function. See [`[functions]`](manifest.md#functions).

### Codegen

Short for code generation, the step that translates the PowerPC code of a game to C++. The command `rexglue codegen` runs it. See [Code Generation](../codegen/index.md).

### Console Overlay

An [overlay](#overlay) that shows the log and accepts commands. The backtick key opens it by default. See [Settings](../app/settings.md#console-overlay).

### Container

A file that contains a file system, which is an [STFS](#stfs) or [SVOD](#svod) package or a [GDFX](#gdfx) disc image.

### Core Module

An [SDK module](#sdk-module) that starts once and runs until the program ends, such as the kernel and filesystem modules. See [Modules](../modules/index.md#sdk-modules).

### Detour

A [hook](#hook) that wraps a function of the game and calls the original function. See [Hooks](../codegen/hooks.md#detours).

### DLL Module

A DLL of the game, which is a [XEX](#xex) that the game loads while it runs. Codegen recompiles it as a separate [binary](#binary). It is not related to an [SDK module](#sdk-module).

### Entrypoint

The main [XEX](#xex) of the game, which runs first. The `[entrypoint]` table of the [manifest](manifest.md) contains its settings.

### Function Table

A table in [guest](#guest) memory that maps the address of each game function to its recompiled function. See [Function Table](../codegen/generated-code.md#function-table).

### Game Root

The folder, package or disc image that contains the files of a game. The [manifest](manifest.md#project) sets it for codegen, and the setting `title.game_root` sets it for the running program.

### Guest

The Xbox 360 side of a program. Guest code is the recompiled code of the game, and guest memory is the memory that this code uses. The opposite is the [host](#host).

### Headless

The state of a program that runs without a window. See [Running Without a Window](../devices/ui.md#headless).

### Hook

Your own C++ code that replaces a function of the game, wraps it, or runs at one of its instructions. See [Hooks](../codegen/hooks.md).

### Host

The PC side of a program, which includes the operating system, the devices and your own code. The opposite is the [guest](#guest).

### Host Module

An [SDK module](#sdk-module) that connects the graphics, audio, input or UI system to a host API such as Vulkan or SDL3. The [module list](#module-list) contains it, and a setting can select it. See [Host Modules](../modules/index.md#host-modules).

### Idle Pad

A virtual gamepad that never presses a button. It lets a game that waits for a controller start without one. See [Input](../devices/input.md#idle-pad).

### Image

The contents of a [binary](#binary) in guest memory, and the address range that they occupy.

### Interface

A C++ class of virtual functions that a [module](#module) implements and that other code uses to call the module. See [Modules](../modules/index.md).

### Jump Table

A table of code addresses that the compiler creates for a `switch` statement. See [`[[switch_tables]]`](manifest.md#switch_tables).

### Kernel Export

A function of the Xbox 360 system software that games import, such as `NtCreateFile`. The SDK implements these functions for the host. See [Kernel Services](../runtime/kernel.md#kernel-exports).

### Kernel Module

One of the system modules `xboxkrnl.exe`, `xam.xex` and `xbdm.xex` that a game imports functions from.

### Layer

One of the sources of a [setting](../app/settings.md#layers), such as the config file or the command line. If several layers set a value, the highest layer wins.

### Link

A short name for a device path, such as `game:` for the files of the game. See [Guest Paths](../filesystem/filesystem.md#links-and-mounts).

### Log Category

A named part of the log with its own level. See [Logging](../app/logging.md).

### Manifest

The TOML file that lists the binaries of a project and their settings. See [Project Manifest](manifest.md).

### MMIO Handler

The object that receives the accesses of the game to [MMIO](#mmio) registers. See [Attaching an MMIO Handler](../runtime/memory.md#attaching-an-mmio-handler).

### Module

A part of the SDK or of your program that loads separately and implements [interfaces](#interface). See [Modules](../modules/index.md). On pages about the manifest and the game itself, the word can mean a [DLL module](#dll-module) or a [kernel module](#kernel-module).

### Module List

The modules that a program uses, in the call to `rexglue_setup_target` in its `CMakeLists.txt`. See [Module List](cmake.md#module-list).

### Mount

A source of files at a guest path, such as a host folder or a disc image. See [Guest Paths](../filesystem/filesystem.md#links-and-mounts).

### Overlay

A window that the SDK draws on top of the game, such as the settings overlay. See [Overlays and Dialogs](../devices/ui.md#overlays-and-dialogs). For overlays of files, see [VFS overlay](#vfs-overlay).

### Pin

A C++ object that keeps a kernel object of the game alive while you use it. See [Kernel Objects and Handles](../runtime/kernel.md#kernel-objects-and-handles).

### Present Thread

The thread that shows finished frames in the window. See [Graphics](../devices/graphics.md#presenting).

### Provider

A class of your own that supplies files to the game from code. See [File System Providers](../filesystem/filesystem.md#file-system-providers).

### Register Sharing

A property of a recompiled function that uses the registers of its caller instead of its own. The handler blocks of [SEH](#seh) need it. The manifest key is [`share_registers`](manifest.md#functions).

### rexglue

The command line tool of the SDK. See [Command Line](cli.md).

### SDK Module

A [module](#module) that is part of the SDK, such as `rexgpu`. It is not related to a [DLL module](#dll-module), which is part of the game. See [SDK Modules](../modules/index.md#sdk-modules).

### Settings Class

A C++ class that declares settings. See [Settings](../app/settings.md).

### Settings Overlay

An [overlay](#overlay) that lists all settings and lets the user change them. The F4 key opens it by default. See [Settings](../app/settings.md#settings-overlay).

### Shader Cache

The translated shaders of a game that `rexglue shadergen build` creates and that are built into your program. See [Shader Cache](cli.md#shader-cache).

### Shared Settings {#shared-layer}

The settings in a manifest that apply to every binary. They are the shared layer of the manifest. See [Layout](manifest.md#layout).

### Shim

An SDK function that replaces a library routine inside the game, such as `memcpy`. See [Shims](../runtime/shims.md).

### Sink

An output of the log, such as the log file. See [Adding an Output](../app/logging.md#sinks).

### Stamp

A file that stores the state of the last codegen run. Codegen uses it to skip binaries that did not change. See [Incremental Output](../codegen/index.md#incremental-output).

### Start Address

The address of the first function that runs in a binary. Codegen names this function `xstart`.

### System

The graphics, audio, input or UI part of the SDK. Each system is an [SDK module](#sdk-module) with an interface, such as `rex::gpu::IGraphicsSystem`, and uses a [host module](#host-module).

### Title

The Xbox 360 term for a game. Names in the SDK use it, such as `TitleApp`.

### Title Workspace

The part of guest memory that [XAM](#xam) uses for the game. See [Title Workspace](../runtime/kernel.md#title-workspace).

### Tool Mode

The state of a runtime that loads a game without recompiled code, for tools that only read its files. See [Tool Mode](../runtime/index.md#tool-mode).

### UI Thread

The thread that runs the window and calls the functions of your app class. See [App Lifecycle](../app/app-lifecycle.md#ui-thread).

### User

The person who runs the program. In the input and profile functions of the Xbox 360, a user is one of four controller slots, numbered from 0 to 3.

### Variant

One release of a game, such as a regional version with its own XEX. A project can support several variants in one program. See [Variants](../codegen/variants.md).

### VFS Overlay

A read only source of files that replace the files of the game with the same path. The game files do not change. See [VFS Overlays](../filesystem/filesystem.md#vfs-overlays).

### Video Mode

The resolution and refresh rate that the game reads from the system. See [UI](../devices/ui.md#window-size-and-video-mode).

### Write Watch

A notification that a page of physical guest memory changed. See [Write Watches](../runtime/memory.md#write-watches).

### XThread

The kernel object of a guest thread.

## Acronyms

### APC

Asynchronous procedure call. A function that is queued to run on a guest thread.

### APU

The audio hardware of the Xbox 360.

### CPU

Central processing unit. The Xbox 360 has a [PowerPC](#ppc) CPU.

### D3D12

Direct3D 12, the graphics API of Windows.

### DLL

Dynamic link library. A DLL of the game is called a [DLL module](#dll-module).

### DPC

Deferred procedure call. A function that the kernel queues to run later, outside the thread that queued it.

### DXC

DirectX Shader Compiler, the tool that compiles HLSL for Direct3D 12 and Vulkan.

### EDRAM

Embedded DRAM. The memory on the GPU of the Xbox 360 that render targets are drawn to.

### FFmpeg

The media library that the SDK uses to decode [XMA](#xma) audio.

### GDFX

Game Disc File System, the file system of Xbox 360 game discs.

### GPU

Graphics processing unit. The GPU of the Xbox 360 is named [Xenos](#xenos).

### HID

Human interface device, such as a gamepad, keyboard or mouse.

### ImGui

Dear ImGui, the library that draws the overlays and dialogs of the SDK.

### IRQL

Interrupt request level, the priority at which kernel code runs on the Xbox 360. A thread at a high level delays [DPCs](#dpc).

### LFE

Low frequency effects, the subwoofer channel of surround sound.

### MMIO

Memory mapped input and output. Hardware registers that a game reads and writes at memory addresses. See [MMIO Blocks](../runtime/memory.md#mmio-blocks).

### MnK

Mouse and keyboard.

### MSVC

Microsoft Visual C++. Xbox 360 games are compiled with a version of this compiler.

### PCR

Processor control region, a kernel data structure that guest code reaches through register `r13`. Each guest thread has its own.

### PM4

The format of the commands that a game sends to the Xbox 360 GPU.

### PPC

PowerPC, the CPU architecture of the Xbox 360.

### SDL3

Simple DirectMedia Layer 3, a library for windows, input and audio. The modules whose names end in `-sdl3` use it.

### SEH

Structured exception handling, the `__try`, `__except` and `__finally` statements of MSVC.

### spdlog

The library that the SDK log uses.

### STFS

Secure Transacted File System, the package format of downloaded content and saved games.

### SVOD

Secure Virtual Optical Drive, the package format of a game disc that is installed to storage.

### TLS

Thread local storage, variables of which each thread has its own copy.

### TOML

The text format of the manifest and the config file. See [toml.io](https://toml.io).

### VMX128

The vector instruction set of the Xbox 360 CPU, with 128 registers.

### XAM

Xbox Application Manager, the system library of the Xbox 360 for profiles, achievements, content and dialogs. The module `rexxam` implements it.

### XBDM

Xbox Debug Monitor, the debug functions of Xbox 360 development kits. The module `rexxbdm` implements them.

### XDBF

The data format in a XEX that contains the achievements, texts and icons of the game.

### XD3D

The Direct3D library of the Xbox 360, which is linked into each game that uses it. The [XD3D renderer](../devices/xd3d.md) replaces it.

### Xenos

The GPU of the Xbox 360. The Xenos graphics modules run its commands on Direct3D 12 or Vulkan. See [Graphics](../devices/graphics.md).

### XEX

The executable format of the Xbox 360.

### XInput

The gamepad API of Windows. The module `rexhid-xinput` uses it.

### XMA

The compressed audio format of the Xbox 360.

### XUID

The 64 bit ID of a user profile.
