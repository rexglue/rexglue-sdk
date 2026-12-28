# Graphics

The graphics system displays the output of a game in the window of your program. Xbox 360 games send their draw commands to a GPU called Xenos. The SDK reads these commands and runs them on the GPU of your computer with Direct3D 12 or Vulkan.

Most projects need no graphics code. You can select the graphics module, change the display settings and run code at the end of each frame. For a larger change, you can replace the graphics of a game with your own renderer.

## Choosing a Graphics Module

A graphics module draws the game with one host API. The [module list](../reference/cmake.md#module-list) of your program contains the graphics modules that it supports, and the SDK uses the first one that starts. The `gpu.driver` setting selects another one. For example, the following command starts the program `mygame` with Vulkan:

```
mygame --gpu.driver=rexgpu-xenos-vulkan
```

| Goal | Value |
|---|---|
| Draw with Direct3D 12 on Windows | `xenos-d3d12` |
| Draw with Vulkan | `xenos-vulkan` |
| Try Direct3D 12 first and use Vulkan if it fails | `xenos-d3d12,xenos-vulkan` |
| Run the game without a usable GPU | `xenos-null` |
| Draw the Direct3D calls of the game without GPU emulation | `xd3d`, the [XD3D renderer](xd3d.md) |
| Use a module that you write | The name of the module without the prefix `rexgpu-` |
| Run without a graphics module | `none` |

See [Host Modules](../modules/index.md#host-modules) for the rules of the setting.

The null module, `rexgpu-xenos-null`, processes the commands of the game but draws nothing. This is useful for automated tests. To run without a window as well, set `ui.driver` to `none`:

```
mygame --gpu.driver=rexgpu-xenos-null --ui.driver=none
```

On a computer with several GPUs, select one with `gpu.d3d12.adapter` or `gpu.vulkan.device`.

## Display Settings {#picture-and-frame-rate}

The following settings change the image and the frame rate. See [Settings](../app/settings.md#gpu) for their values and defaults.

| Goal | Setting |
|---|---|
| Draw the game at a higher resolution | `gpu.resolution_scale_x` and `gpu.resolution_scale_y`, or `gpu.xd3d.render_size` |
| Make textures sharper at steep angles | `gpu.anisotropic_override` |
| Prevent tearing | `gpu.vsync` |
| Limit the frame rate | `gpu.frame_limit` |
| Change the display refresh rate that paces the game | `gpu.vblank_rate` |
| Smooth jagged edges | `gpu.xenos.swap_post_effect` or `gpu.xd3d.msaa` |
| Fill the window instead of adding black bars | `gpu.xenos.present_letterbox` |
| Change the aspect ratio of the image | `gpu.xenos.present_aspect` or `gpu.xd3d.present_aspect` |
| Follow the calculations of the console more closely | `gpu.xenos.vertex_math`, `gpu.xenos.pixel_math` and `gpu.xenos.texture_fetch` |

The `gpu.xenos` settings apply only to the Xenos graphics modules of the SDK, and the `gpu.xd3d` settings only to the [XD3D renderer](xd3d.md).

Many games wait for the vertical blank, the signal that a display sends after each refresh. The SDK sends this signal to the game at the rate of `gpu.vblank_rate`. `gpu.vsync` does not change this rate. To run such a game faster than its display rate, increase `gpu.vblank_rate`.

### Changing the Aspect Ratio

You can change `gpu.xenos.present_aspect` while the game runs, and the change applies to the next frame. This helps when a game draws wider than 16:9 but plays 16:9 movies. Set the value to `16:9` when a movie starts and clear it when the movie ends.

The aspect ratio determines the size of the black bars. When `gpu.xenos.present_letterbox` is off, the image fills the window. The aspect ratio then affects only how much of the edges `gpu.xenos.present_allow_overscan_cutoff` can cut off.

## Frame Events {#frame-events}

To run code at the end of each frame of the game, implement `rex::gpu::IFrameEvents` in a [module](../modules/creating-modules.md):

```cpp
#include <rex/gpu/graphics_system.h>

class FrameCounter final : public rex::Module, public rex::gpu::IFrameEvents {
 public:
  REX_MODULE_NAME(rex::ModuleName{"foo-frame-counter"})
  REX_SERVES(rex::gpu::IFrameEvents)

  void OnTitleFrame(const rex::gpu::FrameInfo& frame) override {
    // frame.number is 1 for the first frame after the game starts.
  }
};

REX_DECLARE_MODULE(FrameCounter)
```

The SDK calls `OnTitleFrame` on the thread of the game that ends the frame, so you can call functions of the game from it. The game waits until the function returns.

If you unload the module during a game, a call to `OnTitleFrame` can be in progress when `Shutdown` starts. Protect the data that both functions use, for example with a mutex.

### Frame Statistics

`GetFrameStats` returns the average frame time and the frame rate over the last second, and the total number of frames:

```cpp
#include <rex/gpu/graphics_system.h>
#include <rex/logging/log_category.h>

if (auto* graphics = REX_GRAPHICS()) {
  const rex::gpu::FrameStats stats = graphics->GetFrameStats();
  REXLOG_INFO("{:.1f} fps, {:.2f} ms", stats.fps, stats.frame_time_ms);
}
```

## Using Your Own Renderer

If the game draws with [XD3D](../reference/glossary.md#xd3d), the Direct3D library of the Xbox 360, start with the [XD3D renderer](xd3d.md) and override the functions that you want to change. For other games, or to write everything yourself, replace the rendering functions of the game with [hooks](../codegen/hooks.md). You can build such a renderer in two ways:

- As a graphics module. The SDK then handles the present loop, the overlays and changes of the window. See [Writing a Graphics Module](#writing-a-graphics-module).
- As part of your program, without a graphics module. Your code then presents the frames.

To run without a graphics module, set `gpu.driver` to `none` in the app class of your program:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  REX_TRY_VOID(TitleApp::OnConfigure(settings));
  return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "none");
}
```

Your renderer then makes these calls:

| Call | When to call it |
|---|---|
| `GetNativeWindow` on `rex::ui::IUISystem` | To create the surface that you draw to. See [Using the Window in Your Own Renderer](ui.md#native-window). |
| `DrawOverlays` on `rex::ui::IUISystem` | Once for each frame that you present, to draw the overlays of the SDK. Your renderer implements `rex::IOverlayRenderer` for this call. See [Drawing Overlays with Your Own Renderer](ui.md#drawing-overlays-with-your-own-renderer). |
| `CountTitleFrame` on `rex::gpu::IGraphicsSystem` | Once for each frame that you present, to keep the frame statistics correct. |
| `EndTitleFrame` on `rex::gpu::IGraphicsSystem` | At the end of each frame of the game, if your hooks replace the code that calls `VdSwap`, the kernel function that ends a frame. Call it on a thread of the game to send the [frame events](#frame-events). |

### Games Without a Xenos Module

A game controls the GPU through [hardware registers](../runtime/memory.md#mmio-blocks). If you use no graphics module, or one that does not run Xenos commands, the SDK handles the reads and writes of these registers itself. The registers for the video mode return the current video mode, and most others return the last value that the game wrote. The SDK reports each command as read immediately, but does not run it.

Your hooks must therefore replace all code that waits for the GPU to finish a command. Otherwise, the game waits forever.

### Reading Xenos Data {#xenos-helpers}

A renderer often needs the textures and the draw state that the game keeps in its memory. The headers in `rex/xenos` help you read them:

| Header | Contents |
|---|---|
| [`rex/xenos/texture.h`](https://docs.rexglue.com/api/texture_8h.html) | Location, tiling and byte order of texture data |
| [`rex/xenos/fetch.h`](https://docs.rexglue.com/api/fetch_8h.html) | Texture descriptors, with the size, format, filter and clamp modes |
| [`rex/xenos/format.h`](https://docs.rexglue.com/api/format_8h.html) | Texture, render target and vertex formats |
| [`rex/xenos/state.h`](https://docs.rexglue.com/api/state_8h.html) | Primitive types, blend modes, and depth and stencil operations |

See [Shaders](../shaders/index.md) to use the shaders of the game in your renderer, and [Host Textures](../reference/host-textures.md) to create the textures.

## Writing a Graphics Module

A graphics module implements `rex::gpu::IGraphicsDriver` from `rex/gpu/graphics_driver.h`, and its name starts with `rexgpu-`. [Creating Modules](../modules/creating-modules.md) explains how to build and load it.

The following class declares the functions that most graphics modules need:

```cpp
#include <rex/gpu/graphics_driver.h>

class MyRenderer final : public rex::Module, public rex::gpu::IGraphicsDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName{"rexgpu-myrenderer"})
  REX_SERVES(rex::gpu::IGraphicsDriver)

  // Create and destroy the device.
  rex::Result<void> Init() override;
  void Shutdown() override;

  // Follow the window.
  rex::Result<void> SetSurface(const rex::NativeWindow& window) override;
  void ResizeSurface(rex::u32 width, rex::u32 height) override;

  // Follow the game.
  rex::Result<void> AttachTitle(const rex::TitleInfo& info, rex::IPhysicalMemory& memory,
                                rex::IPhysicalWriteWatch& watch,
                                rex::IGuestInterrupts& interrupts) override;
  void DetachTitle() override;

  // Present frames.
  rex::gpu::FrameStatus WaitForFrame(rex::u32 timeout_ms) override;
  bool BeginPresent() override;
  void RenderOverlays(ImDrawData& draw_data) override;
  void EndPresent() override;
};

REX_DECLARE_MODULE(MyRenderer)
```

Add the module to `SUPPORTED_DRIVERS` in the [module list](../reference/cmake.md#module-list) to use it. If your hooks need to call the renderer, define an interface of your own and add it to `REX_SERVES`.

### Creating the Device

Create the device in `Init` and return an error if the computer cannot run it. The SDK then tries the next graphics module. The window is not open yet, so create only what does not depend on it.

If the module presents through a Vulkan surface, override `RequiresVulkanSurface` to return true. The SDK then opens a window that supports Vulkan.

### Host Window

The SDK passes the window to `SetSurface` after `Init`. If the function returns an error at this point, the program does not start. When the program runs without a window, the SDK does not call `SetSurface`, and `BeginPresent` must return false.

The window can change while the program runs. An Android app loses its window when it goes to the background and gets a new one when it returns. The SDK calls `SetSurface` again after each change. If one of these later calls returns an error, the SDK logs a warning and continues to call `BeginPresent`. Return false there until you have a surface.

A window of the type `rex::NativeWindow::Type::kNone` means that there is nothing to draw to. Release the previous window in this case. The SDK passes the same type before it shuts the module down.

After the window changes size, the SDK calls `ResizeSurface` before the next frame. Both sizes are 0 while the window is minimized.

### Presenting Frames {#presenting}

The SDK presents frames in a loop on a thread of its own, the present thread. In each pass, it calls these functions of the module:

1. `WaitForFrame` waits until the game finishes a frame or the time in `timeout_ms` is over. Set `new_frame` in the result when there is a new frame. The frame statistics count these frames.
2. `BeginPresent` draws the next frame of the game, or the last one again when there is no new frame, into the next image of the swap chain. Return false when there is nothing to draw to, such as when the window is minimized. The SDK then skips the rest of the pass.
3. `RenderOverlays` draws the overlays of the SDK on top of the frame. The draw data comes from ImGui and is valid only during the call.
4. `EndPresent` shows the image.

The loop runs even when no game is running, so the overlays remain visible. The SDK applies `gpu.frame_limit` between passes. If your module slows the game down to this limit, set `title_paced` in the result of `WaitForFrame`, and the SDK presents the frame without another wait. Your module applies the other display settings that it supports, such as `gpu.vsync`.

### Game Launch and End

The SDK calls `AttachTitle` when a game launches, before the main thread of the game starts. The arguments give the module access to the game:

| Argument | Purpose |
|---|---|
| `info` | Contains the title ID and the video mode of the game. |
| `memory` | Reads and writes the [physical memory](../runtime/memory.md#physical-memory) of the console, which the GPU uses. |
| `watch` | Reports when the game changes memory that you copied to the host GPU. See [Write Watches](../runtime/memory.md#write-watches). |
| `interrupts` | Starts threads that can call functions of the game, and sends graphics interrupts. |

An error from `AttachTitle` cancels the launch, and the SDK calls `DetachTitle` to clean up.

The SDK calls `DetachTitle` when the game ends. The function can run more than once, and another game can launch after it. Do the following before `DetachTitle` returns:

- Stop using the arguments of `AttachTitle` and all memory that you accessed through them.
- Destroy every `rex::ScopeGuard` that you received from `watch` and `interrupts`. The game cannot finish unloading while one of them exists.
- If your hooks call the module, refuse new calls and wait for the running ones.

### Threads

The SDK calls the functions of a graphics module on several threads. Protect the data that they share:

| Thread | Functions |
|---|---|
| UI thread | `Init`, `Shutdown`, `AttachTitle`, `DetachTitle`, and the first and last call to `SetSurface` |
| Present thread | `WaitForFrame`, `BeginPresent`, `RenderOverlays`, `EndPresent`, `ResizeSurface`, and `SetSurface` after the window changes |
| `GPU VSync` | `OnVBlank` |
| Threads of the game | Calls from your hooks, and the register functions of a [Xenos module](#running-xenos-commands) |

The present thread runs while the UI thread calls `AttachTitle` and `DetachTitle`.

Some host libraries must be called on the UI thread. See [UI Thread](../app/app-lifecycle.md#ui-thread) to run code there from another thread.

### Calling the Game

Functions of the game can run only on threads that the SDK prepares for them. Call `StartHostThread` on `rex::IGuestInterrupts` to start such a thread. It returns a guard. When you destroy the guard, the SDK requests a stop through the `std::stop_token` of the thread and waits for the thread to end.

The following code in `AttachTitle` starts a thread:

```cpp
// worker_ is a rex::ScopeGuard member of the module. Reset it in DetachTitle.
auto thread = interrupts.StartHostThread("My Renderer", [this](std::stop_token stop) {
  while (!stop.stop_requested()) {
    // Wait for work with a timeout, then process it.
  }
});
if (!thread) {
  return std::unexpected(thread.error());
}
worker_ = std::move(*thread);
```

On this thread, you can make these calls:

| Function | Purpose |
|---|---|
| `RaiseGraphicsInterrupt` | Calls the graphics interrupt function that the game registered. It does nothing if the game has not registered one. |
| `RunInterruptRoutine` | Calls a function of the game by its address, with up to five arguments. |

On any other thread, except in `OnVBlank`, both functions return an error.

The SDK calls `OnVBlank` at each vertical blank while a game runs. By default, it sends the graphics interrupt to the game. Override it if your hooks replace the interrupt code of the game.

### Running Xenos Commands

To write a module that processes the GPU commands of a game, derive from `rex::gpu::IXenosGraphicsDriver` in `rex/gpu/xenos_graphics_driver.h` instead. `REX_SERVES` continues to list `rex::gpu::IGraphicsDriver`. The interface adds these functions:

| Function | When the SDK calls it |
|---|---|
| `InitializeRingBuffer` | When the game sets up the ring buffer, the area of its memory where it writes GPU commands. |
| `EnableReadPointerWriteBack` | When the game provides an address where the module writes how far it has read the ring buffer. |
| `ReadRegister` | When the game reads a GPU register. |
| `WriteRegister` | When the game writes a GPU register, such as the end position of new commands in the ring buffer. |

The register functions receive the index of the register, not its address. The index is the offset of the register in the GPU block, in bytes, divided by four. See [MMIO Blocks](../runtime/memory.md#mmio-blocks) for the address of the block.

## Troubleshooting

| Problem | Solution |
|---|---|
| The program does not start and reports an error of a graphics module. | None of the graphics modules could run. The message contains the reason for each one. Update the GPU driver of the operating system or try another module. |
| The video output pauses, or objects appear late. | The graphics module creates pipelines in the background and skips draws until their pipelines are ready. To wait for each pipeline instead, set `gpu.xenos.async_shader_compilation` to `false`. |
| The game stops responding, and the log contains `VdInitializeRingBuffer has no Xenos graphics driver to run it`. | The game sends GPU commands, but your graphics module does not run them. Replace the code that waits for the GPU with hooks or use a Xenos graphics module. |
| The program stops responding when a game ends. | Destroy all guards from `watch` and `interrupts` in `DetachTitle`. |
