*[APC]: Asynchronous procedure call. A function that is queued to run on a guest thread.
*[APU]: The audio hardware of the Xbox 360.
*[CPU]: Central processing unit. The Xbox 360 has a PowerPC CPU.
*[D3D12]: Direct3D 12, the graphics API of Windows.
*[DLL]: Dynamic link library. A DLL of the game is called a DLL module.
*[DPC]: Deferred procedure call. A function that the kernel queues to run later, outside the thread that queued it.
*[DXC]: DirectX Shader Compiler, the tool that compiles HLSL for Direct3D 12 and Vulkan.
*[EDRAM]: Embedded DRAM. The memory on the GPU of the Xbox 360 that render targets are drawn to.
*[FFmpeg]: The media library that the SDK uses to decode XMA audio.
*[GDFX]: Game Disc File System, the file system of Xbox 360 game discs.
*[GPU]: Graphics processing unit. The GPU of the Xbox 360 is named Xenos.
*[HID]: Human interface device, such as a gamepad, keyboard or mouse.
*[ImGui]: Dear ImGui, the library that draws the overlays and dialogs of the SDK.
*[IRQL]: Interrupt request level, the priority at which kernel code runs on the Xbox 360. A thread at a high level delays DPCs.
*[LFE]: Low frequency effects, the subwoofer channel of surround sound.
*[MMIO]: Memory mapped input and output. Hardware registers that a game reads and writes at memory addresses.
*[MnK]: Mouse and keyboard.
*[MSVC]: Microsoft Visual C++. Xbox 360 games are compiled with a version of this compiler.
*[PCR]: Processor control region, a kernel data structure that guest code reaches through register r13. Each guest thread has its own.
*[PM4]: The format of the commands that a game sends to the Xbox 360 GPU.
*[PPC]: PowerPC, the CPU architecture of the Xbox 360.
*[SDL3]: Simple DirectMedia Layer 3, a library for windows, input and audio. The modules whose names end in -sdl3 use it.
*[SEH]: Structured exception handling, the __try, __except and __finally statements of MSVC.
*[spdlog]: The library that the SDK log uses.
*[STFS]: Secure Transacted File System, the package format of downloaded content and saved games.
*[SVOD]: Secure Virtual Optical Drive, the package format of a game disc that is installed to storage.
*[TLS]: Thread local storage, variables of which each thread has its own copy.
*[TOML]: The text format of the manifest and the config file.
*[VMX128]: The vector instruction set of the Xbox 360 CPU, with 128 registers.
*[XAM]: Xbox Application Manager, the system library of the Xbox 360 for profiles, achievements, content and dialogs. The module rexxam implements it.
*[XBDM]: Xbox Debug Monitor, the debug functions of Xbox 360 development kits. The module rexxbdm implements them.
*[XDBF]: The data format in a XEX that contains the achievements, texts and icons of the game.
*[Xenos]: The GPU of the Xbox 360. The Xenos graphics modules run its commands on Direct3D 12 or Vulkan.
*[XEX]: The executable format of the Xbox 360.
*[XInput]: The gamepad API of Windows. The module rexhid-xinput uses it.
*[XMA]: The compressed audio format of the Xbox 360.
*[XUID]: The 64 bit ID of a user profile.
*[XThread]: The kernel object of a guest thread.
*[core module]: An SDK module that loads once and runs until the program ends, such as the kernel and filesystem modules.
*[DLL module]: A DLL of the game, which is a XEX that the game loads while it runs. Codegen recompiles it as a separate binary. It is not related to an SDK module.
*[function table]: A table in guest memory that maps the address of each game function to its recompiled function.
*[game root]: The folder, package or disc image that contains the files of a game. The manifest sets it for codegen, and the setting title.game_root sets it for the running program.
*[host module]: An SDK module that connects the graphics, audio, input or UI system to a host API such as Vulkan or SDL3. A setting selects it.
*[idle pad]: A virtual gamepad that never presses a button. It lets a game that waits for a controller start without one.
*[jump table]: A table of code addresses that the compiler creates for a switch statement.
*[kernel export]: A function of the Xbox 360 system software that games import, such as NtCreateFile. The SDK implements these functions for the host.
*[present thread]: The thread that shows finished frames in the window.
*[register sharing]: A property of a recompiled function that uses the registers of its caller instead of its own. The handler blocks of SEH need it. The manifest key is share_registers.
*[title workspace]: The part of guest memory that XAM uses for the game.
*[tool mode]: The state of a runtime that loads a game without recompiled code, for tools that only read its files.
*[video mode]: The resolution and refresh rate that the game reads from the system.
*[VFS overlay]: A read only source of files that replace the files of the game with the same path. The game files do not change.
*[write watch]: A notification that a page of physical guest memory changed.
