# Graphics

The Xbox 360 GPU, Xenos, runs command buffers that the game writes into guest memory. The commands are PM4 packets, which hold register writes, draws, copies, fences and frame swaps. The game passes them to the GPU through the ring buffer, a circular buffer in guest memory whose read and write positions are GPU registers.

The SDK's graphics system runs those commands on a host graphics API and presents the frames in the window. `App::GetGraphics()` returns it as `IGraphicsSystem`, and the `rexgpu` system library provides it. See [System Libraries](../app/modules.md#system-libraries) for what `rexgpu` requires.

## Drivers

The graphics system does not draw. A graphics driver, an `IGraphicsDriver` in a separate driver module, does the work on the host GPU. A driver for the Xenos command stream is an `IXenosGraphicsDriver`, which adds the calls for the ring buffer and the GPU registers.

The `gpu.driver` setting selects the driver by its name. See [gpu](../reference/cvars.md#gpu) in the Settings Reference for every value and [Driver Modules](../appendix/binaries-and-modules.md#driver-modules) for the modules.

The setting can hold several names, separated by commas. The graphics system uses the first driver that loads and opens the host GPU, so a list can name a second driver for a machine that cannot run the first. Startup fails when none works. With `none` the game runs and draws nothing.

[`rexglue_configure_target`](../reference/cmake.md#runtime-files) copies every built graphics driver module next to the executable, so each value of `gpu.driver` can load.

A project can provide its own graphics driver, for example one that draws the game from [hooks](../codegen/hooks.md) and does not run the Xenos command stream. Write the driver as a module (see [Write a Module](../app/modules.md#write-a-module)) and set `gpu.driver` to its name. A program that draws with its own renderer and no driver sets `gpu.driver` to `none` in `OnConfigure`. A game that writes Xenos commands needs a Xenos driver (see [Without a Xenos Driver](#without-a-xenos-driver)).

`gpu.d3d12.adapter` and `gpu.vulkan.device` choose the host GPU by its index when the machine has more than one. The default of both, -1, lets the driver choose. `gpu.d3d12.adapter = -2` selects WARP, the software adapter of Direct3D. Both are read once, when the driver starts.

## Picture and Frame Rate

These settings change the picture and the frame rate. See [gpu](../reference/cvars.md#gpu) and [gpu.xenos](../reference/cvars.md#gpuxenos) in the Settings Reference for the type, default and range of each.

- `gpu.resolution_scale_x` and `gpu.resolution_scale_y` multiply the resolution that the game draws at.
- `gpu.anisotropic_override` sets the anisotropic filter in place of the choice of the game.
- `gpu.vsync` makes each present wait for the vertical blank of the display.
- `gpu.frame_limit` limits the presents per second.
- `gpu.vblank_rate` sets the rate of the vblank that the game sees. It has no effect while `gpu.vsync` is off (see [Threads](#threads)).
- `gpu.xenos.vertex_math` and `gpu.xenos.texture_fetch` select between fast shaders and results that match the console.
- `gpu.xenos.present_aspect` sets the aspect ratio of the presented image in place of that of the video mode. A change applies on the next frame.

`gpu.xenos.present_aspect` is for a game whose picture changes shape while it runs. A game that renders wider than 16:9 and plays 16:9 movies can set it to `16:9` at run time while a movie is on screen, and to empty afterwards. With `gpu.xenos.present_letterbox` on, the bars keep this ratio. With it off, the image fills the window, and the ratio only changes how much `gpu.xenos.present_allow_overscan_cutoff` cuts off.

## Xenos Drivers

The three Xenos drivers, for Direct3D 12, Vulkan and no GPU, derive from `XenosGraphicsDriverBase` in the static library `rexgpu-xenos-base`. The base class holds what all three share:

- The current values of the GPU registers.
- The command processor, which reads the ring buffer and runs the PM4 packets on the `GPU Commands` thread.
- The `gpu.xenos.*` settings.
- The shader cache.

When a game attaches, the driver starts the `GPU Commands` thread, and when it detaches, the driver stops the thread. The shader cache opens at attach for the [title](../reference/glossary.md#title) ID, under `app.cache_root`, when that setting is not empty and `gpu.xenos.store_shaders` is on. See [Shader Cache](../filesystem/folders-and-storage.md#shader-cache) for its files.

### Null Xenos Driver

`NullXenosGraphicsDriver`, selected with `gpu.driver = xenos-null`, runs the command stream with no host GPU. It executes fences, memory writes, register writes and interrupts, and skips draws, copies and swaps. It draws nothing, even when a window is open.

Use the null driver to run a game on a machine without a usable GPU. To run it without a window, set `ui.driver` to `none` as well.

## Without a Xenos Driver

A program can launch a game with a graphics driver that is not a Xenos driver, or with none. The graphics system then handles the GPU register accesses of the game:

- A few registers return fixed values, and the video mode registers return the size of the current video mode. Any other register returns the last value written to it.
- Read pointer write back is a GPU feature through which the game sees how far the GPU has read the ring buffer. The GPU copies its read position to a guest address that the game chose. After `EnableReadPointerWriteBack`, each write to the ring buffer write pointer is copied to that address, as if the GPU had read every command immediately.

No PM4 packet runs. A game that waits for a fence that a PM4 packet writes waits forever.

## Presenting

A driver presents frames through two objects. The graphics provider holds the connection to the host GPU, and the presenter shows the finished frames in the window.

- The driver creates the graphics provider when it loads, with or without a window. If that fails, the graphics system tries the next driver that `gpu.driver` names.
- With a window, the first `SetSurface` call creates the presenter. If that fails, the program does not start.

The graphics system makes the present calls of a driver from one thread, the present thread. The ring buffer and register calls of a Xenos driver come from guest threads. The present thread runs this loop:

```mermaid
flowchart TD
    W["WaitForFrame"] --> N{"Window changed?"}
    N -- yes --> U["SetSurface"]
    N -- no --> Z{"Resize pending?"}
    U --> Z
    Z -- yes --> R["ResizeSurface"]
    Z -- no --> B{"BeginPresent"}
    R --> B
    B -- true --> O["Draw UI overlays"]
    B -- false --> S["Sleep 5 ms"] --> W
    O --> E["EndPresent"]
    E --> L{"Frame limit?"}
    L -- yes --> T["Sleep to next present"] --> W
    L -- no --> W
```

The graphics system calls `SetSurface` again, on the present thread, each time the native window of the program changes. An Android app gets a new native window when it returns from the background. While it has none, the driver receives a window of type `NativeWindow::Type::kNone`, which has no surface. The driver receives a window of the same type when it detaches, and releases the window then. When a call from the present thread returns an error, the graphics system logs a warning and the loop continues. See [Native Window](ui.md#native-window) for the window types.

`BeginPresent` returns false while the window is minimized, has no surface or the surface is lost, and the loop then waits 5 ms before it tries again. The UI overlays are the UI system's debug, settings, achievements and console windows, which it draws on top of the frame.

`IGraphicsSystem::GetFrameStats` returns `frame_time_ms` and `fps` over the last second, and `frame_count` since launch. A program that presents with its own renderer instead of a driver calls `IGraphicsSystem::ReportFrame` once per present, so these counts stay correct.

## Frame Events {#frame-events}

A module that serves `rex::gpu::IFrameEvents` from `rex/gpu/graphics_system.h` receives a call at the end of each frame of the game. List the interface in `REX_SERVES`.

```cpp
class MyModule final : public rex::Module, public rex::gpu::IFrameEvents {
 public:
  REX_MODULE_NAME(kMyModule)
  REX_SERVES(rex::gpu::IFrameEvents)

  void OnTitleFrame(const rex::gpu::FrameInfo& frame) override {
    // frame.number is 1 for the first frame after the launch.
  }
};
```

- `OnTitleFrame` runs on the guest thread that ends the frame, so it can call functions of the game. The game waits until it returns.
- The kernel ends a frame when the game calls `VdSwap`. A program whose hooks replace that call ends its frames with `IGraphicsSystem::EndTitleFrame`, once for each frame, on a guest thread.
- A module that [loads during a game](../app/modules.md#loading-a-module-at-runtime) receives the frames from then on. A module that unloads during a game can be inside the call when its `Shutdown` runs.

## MMIO Block

Recompiled code reaches the GPU registers through the MMIO block at `0x7FC80000`. `TitleRuntime::Launch` routes the block (`MMIOBlock::kGPU`) to the graphics system after the graphics system has attached the game. The graphics system passes each access to a Xenos driver, and handles it without one (see [Without a Xenos Driver](#without-a-xenos-driver)). See [MMIO Blocks](../runtime/memory.md#mmio-blocks).

## Threads

The graphics system makes the present calls and draws the UI overlays on the present thread. With any graphics driver, it raises the vblank of the emulated GPU on `GPU VSync` while a game is attached. A Xenos driver runs the PM4 command stream on `GPU Commands`, from attach to detach. See [Thread List](../appendix/thread-list.md) for every thread.

The vblank rate is `gpu.vblank_rate`, or the refresh rate of the video mode when that setting is 0. With `gpu.vsync` off, a vblank comes every millisecond. Each vblank calls `IGraphicsDriver::OnVBlank`, which raises the graphics interrupt of the game. A driver overrides `OnVBlank` to do something else at each vblank. See [Host Threads](writing-a-driver.md#host-threads) for the calls it can make into the game, and [Startup Order](../app/app-lifecycle.md#startup-order) for when the graphics system starts.

## Xenos Helpers

A project can replace the rendering functions of a game with its own renderer, through [hooks](../codegen/hooks.md). Such a renderer reads the textures and the draw state of the game from guest memory. The public headers in `rex/xenos` decode them.

| Header | API reference | Use |
| --- | --- | --- |
| `rex/xenos/texture.h` | [Texture layout and tiling](https://docs.rexglue.com/api/texture_8h.html) | Locate texture data with `rex::xenos::GuestTextureLayout`, `GetGuestTextureLayout` and `GetPackedMipOffset`. Read tiled blocks with `GetTiledOffset2D` or `GetTiledOffset3D`, and convert their byte order with `CopySwapBlock`. |
| `rex/xenos/fetch.h` | [Fetch constants](https://docs.rexglue.com/api/fetch_8h.html) | Read `rex::xenos::TextureFetch`, the texture descriptor of the game, with its sampler fields such as filtering, clamping and border color. |
| `rex/xenos/format.h` | [GPU formats](https://docs.rexglue.com/api/format_8h.html) | Map `TextureFormat` and the render target formats to host formats. `rex::xenos::FormatInfo` gives the block dimensions and size of a texture format. |
| `rex/xenos/state.h` | [Draw state](https://docs.rexglue.com/api/state_8h.html) | Translate primitive types, blend factors and operations, depth comparisons and stencil operations to host draw state. |
