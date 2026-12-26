# Binaries and Modules

This page lists the compiled files of the SDK. A game needs most of them next to its executable (see [Runtime Files](../reference/cmake.md#runtime-files)).

- A linked library is on the link line of the program, through the `rex::sdk` CMake target.
- An [SDK module](../reference/glossary.md#sdk-module) is a library that `rex::Init` loads by name at startup. Some libraries are both.
- A driver module is an SDK module that provides a driver.

None of these is a [DLL module](../reference/glossary.md#dll-module), which is a XEX of the game.

## SDK Libraries

The program links the first seven libraries of the table. At startup `rex::Init` loads the eight system libraries by name, in the order of [Interfaces of the System Libraries](#system-libraries). Three of them, `rexkernel`, `rexxam` and `rexxbdm`, are among the linked seven and are in the process when `rex::Init` looks them up. `rex::Init` finds every one of the eight by its file, and a missing file fails startup with "module '<name>' not found" (see [Where Modules Load From](../app/modules.md#where-modules-load-from)). See [Introduction](../index.md#runtime) for how the libraries fit together.

| Library | Linked | Loaded by name | Purpose |
|---|---|---|---|
| `rexbase` | Yes | No | Settings, logging, `rex::Init`, ImGui and the platform layer |
| `rexppc` | Yes | No | What recompiled code needs at runtime, which is the routing of the MMIO blocks, the registry of recompiled code, exception handling, and the guest stack and detour frames |
| `rexxenos` | Yes, as a static library | No | The register, format and texture layout definitions of the Xenos GPU, and the shader front end that parses, analyzes and disassembles microcode |
| `rexapp` | Yes | No | `App`, `TitleApp`, the command line and the entry macros |
| `rexkernel` | Yes | Yes | `TitleRuntime`, the kernel exports, guest memory, and guest audio with XMA decoding |
| `rexxam` | Yes | Yes | The XAM exports |
| `rexxbdm` | Yes | Yes | The XBDM exports |
| `rexfilesystem` | No | Yes | The filesystem |
| `rexhid`, `rexapu`, `rexui`, `rexgpu` | No | Yes | The input, audio, UI and graphics systems |

The systems load the [driver modules](#driver-modules) that the settings select by name too. The `rexglue` tool creates projects and recompiles the XEX. It is a separate program and is never loaded into a game.

## Driver Modules

See [Modules and Interfaces](../app/modules.md#selecting-drivers) for how a system selects a driver.

| Module | Driver | Purpose |
|---|---|---|
| `rexui-sdl3` | `sdl3` | Creates the window and delivers its events, message boxes and file dialogs through SDL3. |
| `rexhid-sdl3` | `sdl3` | Reads input devices through SDL3, on every platform. |
| `rexhid-xinput` | `xinput` | Reads controllers through XInput. Windows only. |
| `rexapu-sdl3` | `sdl3` | Plays audio through SDL3. |
| `rexgpu-xenos-d3d12` | `xenos-d3d12` | Renders graphics through Direct3D 12. Windows only. |
| `rexgpu-xenos-vulkan` | `xenos-vulkan` | Renders graphics through Vulkan. |
| `rexgpu-xenos-null` | `xenos-null` | Processes the GPU commands of the game and draws nothing, so a game runs without a host GPU. |

## Interfaces of the System Libraries {#system-libraries}

`rex::Init` loads these eight libraries by name. Their needs give the start order of the table. The first four are [core modules](../app/modules.md#core-modules). A library starts after every library that serves an interface it requires, and fails to start when neither the SDK nor a library serves one. `rexgpu` starts after `rexui`. See [Start Order](../app/modules.md#start-order) for the rules.

| Library | Serves | Requires |
|---|---|---|
| `rexfilesystem` | `IFileSystemFactory` | `ILogger` |
| `rexxam` | `IXAMTitleLifecycle`, `IXAMTitleServices`, `IXAMLanguage`, `IXAMExports` | `ISettingsRegistry`, `ILogger` |
| `rexxbdm` | `IXBDMExports` | none |
| `rexkernel` | `IKernelControl`, `ICoreUnload`, `IObjectTable`, `IThreadRegistry`, `IModuleRegistry`, `INotificationBroadcaster`, `IOverlappedDispatcher` | `ISettingsRegistry`, `ILogger`, `IFileSystemFactory`, `IXAMLanguage`, `IXAMTitleLifecycle`, `IXAMTitleServices` |
| `rexhid` | `IInputSystem` | `ISettingsRegistry`, `ILogger` |
| `rexapu` | `IAudioSystem` | `ISettingsRegistry`, `ILogger` |
| `rexui` | `IUISystem`, `IUIControl`, `IUIThread` | `IAppInfo`, `ISettingsRegistry`, `ILogger` |
| `rexgpu` | `IGraphicsSystem`, `IGraphicsControl` | `ISettingsRegistry`, `ILogger` |

- `IUIControl`, `IGraphicsControl`, `IXAMExports`, `IXBDMExports`, `IKernelControl` and `ICoreUnload` are private interfaces. Any module can serve one, and only the app and the kernel can find it.
- A module that replaces `rexui` or `rexgpu` serves every interface in the row of that library. `rex/ui/ui_control.h` and `rex/gpu/graphics_control.h` declare the private ones.
- `rexkernel`, `rexhid`, `rexapu`, `rexui` and `rexgpu` serve `IModuleEvents` in addition to the table. A module that replaces one of them can leave it out (see [Module Events](../app/modules.md#module-events)).
- `rex/xam/xam_exports.h` and `rex/xbdm/xbdm_exports.h` declare `IXAMExports` and `IXBDMExports`.
- The headers of `IKernelControl` and `ICoreUnload` are not installed.
- The app serves `IAppInfo` itself, from a module that is compiled into the program. A `TitleApp` adds its recompiled module, which serves `IRecompiledImage`, at the first `Load`.
