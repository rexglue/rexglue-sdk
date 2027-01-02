# XD3D Renderer

XD3D is the Direct3D library of the Xbox 360. Its types and functions are similar to Direct3D 9 on Windows, but it is a different API. Each game that uses it contains its own copy. The XD3D renderer replaces the functions of this library. It draws each call of the game with Direct3D 12 or Vulkan and does not emulate the GPU of the console.

You can change how the renderer draws. Derive from one of its classes to change the resolution of a render target, add a shader effect or replace a texture.

The renderer needs the addresses of the Direct3D functions in the game and the shaders of the game. The [Xenos graphics modules](graphics.md#choosing-a-graphics-module) need neither, so use them to run a game without this work.

## Setting Up the Renderer

1. Add the renderer to the [module list](../reference/cmake.md#module-list) of your program, in place of the Xenos graphics modules:

    ```cmake
    rexglue_setup_target(mygame
      REQUIRED_MODULES
        rex::kernel rex::xam rex::xbdm rex::filesystem
        rex::ui rex::gpu rex::apu rex::hid
      SUPPORTED_DRIVERS
        rex::gpu-xd3d
        rex::apu-sdl3 rex::hid-sdl3 rex::ui-sdl3
    )
    ```

    The list selects the renderer and the [shader layout](../reference/shader-layout.md) that it uses.

2. Find the Direct3D functions of the game with a disassembler, and add their addresses to the [`[shim]`](../reference/manifest.md#shim) table of the manifest. The following command lists the names:

    ```
    rexglue list shim --group xd3d
    ```

    ```toml
    [shim]
    D3DDevice_Swap = 0x82100000
    D3DDevice_CreateTexture = 0x82100400
    D3DDevice_GetTexture = 0
    ```

    Set a function to 0 when the game does not contain it. The build stops and lists the functions that the renderer requires if `[shim]` has no entry for them. See [XD3D Shims](../runtime/shims.md#xd3d).

3. Add the shaders of the game to the manifest:

    ```toml
    [shaders]
    input = "assets"
    out_directory_path = "generated/shaders"
    ```

    See [Shaders](../shaders/index.md) for the requirements.

4. Build and start the program. If something is missing, the build stops, and the [error message](#troubleshooting) names it.

The renderer uses Direct3D 12 on Windows and Vulkan on other systems. The setting [`gpu.xd3d.host_api`](../app/settings.md#gpu-xd3d) selects another API.

## Changing the Renderer

The class `rex::gpu::xd3d::RenderDevice` represents the XD3D device of the game. It has a manager class for each area:

| Class | Area |
|---|---|
| `StateManager` | Render states, sampler states, render targets and the bound shaders, textures and buffers |
| `DrawManager` | Draws, clears, shader constants and full screen passes |
| `TextureManager` | Textures, surfaces and resolves |
| `BufferManager` | Vertex and index buffers |
| `ShaderManager` | Shaders, vertex declarations and pipelines |
| `QueryManager` | Occlusion queries |
| `PresentManager` | Swaps, the window and gamma |

Most functions of a manager run one Direct3D function of the game. The managers have further functions for common changes, such as `GetSurfaceScale` for the resolution of a surface and `Draw` for a draw. To change the renderer, override functions in a class that derives from the manager. All other functions keep their behavior.

The following example draws surfaces with a width of 512 pixels or less, such as shadow maps, at twice their width and height:

```cpp
// render_device.cpp
#include <rex/gpu/xd3d.h>

class MyTextures final : public rex::gpu::xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

 protected:
  rex::Vec2 GetSurfaceScale(const rex::gpu::xd3d::TitleSurfaceInfo& surface) override {
    if (surface.width <= 512) {
      return {2.0f, 2.0f};
    }
    return TextureManager::GetSurfaceScale(surface);
  }
};

class MyDevice final : public rex::gpu::xd3d::RenderDevice {
 public:
  MyDevice() { SetTextureManager(std::make_unique<MyTextures>(*this)); }
};
```

A [module](../modules/creating-modules.md) makes the device available to the renderer. Declare a `DeviceModule` with your device class at the end of the same source file:

```cpp
REX_DECLARE_MODULE(rex::gpu::xd3d::DeviceModule<MyDevice>)
```

Compile the file as a module of the program, and link the library of the renderer:

```cmake
rexglue_add_module(mygame-xd3d
  COMPILED_IN src/render_device.cpp
  REQUIRES_MODULES rex::gpu-xd3d
)
target_link_libraries(mygame-xd3d PRIVATE rex::gpu-xd3d)
```

Then add `mygame-xd3d` to `REQUIRED_MODULES` in the module list.

An override can call the function of its base class to keep the original behavior and add to it. The header `rex/gpu/xd3d.h` documents all functions.

### Common Changes

| Goal | Function |
|---|---|
| Choose the resolution of a frame | `TextureManager::ComputeRenderSize` |
| Change the resolution of one surface | `TextureManager::GetSurfaceScale` |
| Change the multisampling of one surface | `TextureManager::GetSurfaceSampleCount`. Give a color surface and its depth surface the same count, because a draw leaves out a depth surface with another count. |
| Smooth the edges of an alpha test, such as those of leaves, with samples that you added | `DrawManager::OverrideDrawState`. Set `alpha_to_coverage` in a state that has an alpha test, does not blend and does not write alpha. |
| Change the host format of a surface | `TextureManager::GetSurfaceFormat` |
| Apply a setting of your own that these functions read | `TextureManager::RecreateRenderTargets` |
| Use another texture in place of a texture of the game | `TextureManager::GetHostTexture` |
| Load a texture before the game draws with it | `TextureManager::GetHostTexture`. Call it after the game wrote the texels. |
| Change the filter of a texture | `DrawManager::OverrideSamplerState` |
| Change the blend, depth or raster state or the viewport of draws | `DrawManager::OverrideDrawState`. All draws with the same state, shaders and targets in a frame get the same change. |
| Change the vertices that the game passes with a draw, such as those of `DrawVerticesUP` | `DrawManager::Draw`. Change the vertices that `draw.GetVertices` returns, which are in the byte order of the game, then call the function of the base class. |
| Replace a shader of the game in every draw | `ShaderManager::ReplaceShader` with a [replacement shader](../reference/shader-layout.md#replacement-shaders). Call it before the game creates the shader. |
| Draw with a pixel shader of your own | `ShaderManager::CreateHostShader` once with a [replacement shader](../reference/shader-layout.md#replacement-shaders), then `DrawManager::OverrideDrawState`. Set `pixel_shader_hash` of the state to the hash that `ShaderManager::GetShaderHash` returns for the shader. |
| Show the progress of the pipelines that are built in the background, for example on a loading screen | `ShaderManager::GetPipelineProgress`. The work is finished when `built` equals `total`. |
| Build a pipeline before the game draws with it | `ShaderManager::PreparePipeline`. Set `elements` in place of `declaration` when the game builds the vertex declaration itself or has not created it with `CreateVertexDeclaration` yet. |
| Skip a draw | `DrawManager::Draw`. Return without a call to the function of the base class. |
| Fill constants that you added to the [shader layout](../reference/shader-layout.md#shared-constants) | `DrawManager::FillSharedConstants`. Call `DrawManager::MarkSharedConstantsDirty` when a value that this function reads changes, such as a setting of your own. |
| Draw a full screen effect | `DrawManager::DrawFullscreenPass` with a [full screen shader](../reference/shader-layout.md#full-screen-shaders) |
| Change the aspect ratio of the image in the window | `PresentManager::ComputePresentAspectRatio` |
| Read the aspect ratio of the image in the window, for example to place a menu | `PresentManager::GetPresentAspectRatio` |
| Show another texture in the window, or skip a frame | `PresentManager::ShowFrame` |
| Run the game without a wait for the vertical blank | `PresentManager::SetPresentationInterval` with the value `0x80000000`. The game then runs as fast as the window shows its frames, which is the refresh rate of the display when [`gpu.vsync`](../app/settings.md#gpu) is on. While the window is minimized, the game draws one frame for each vertical blank. Call the function again after the game sets an interval of its own. [`gpu.frame_limit`](../app/settings.md#gpu) continues to limit the game. |
| Change how long the game waits after a frame | `PresentManager::WaitAfterSwap`. The function of the base class waits for the vertical blank or the window, as the interval of the game requires, and for `gpu.frame_limit`. To wait until a time of your own, call `rex::platform::SleepUntil` from `rex/platform/thread.h`. |
| Show a frame of your own between two frames of the game | `PresentManager::WaitAfterSwap`. Return without a call to the function of the base class while you swap this frame. In a game with asynchronous swaps, for which `PresentManager::HasAsynchronousSwaps` returns true, your frame takes as long as a frame of the game. |
| Show the time that the GPU needs for a frame | `RenderDevice::GetGPUFrameTime` |
| Name a group of commands in a GPU capture and in [Tracy](../contributing/profiling-with-tracy.md#gpu-zones) | `RenderDevice::BeginGPUEvent` |

In a function that your own code calls, get the running device with `REX_XD3D_RENDER_DEVICE()` from `rex/gpu/xd3d.h`. The macro returns null when no game is loaded or another graphics module runs.

## Replacing XD3D Functions Without the Renderer

The renderer derives from `rex::kernel::xd3d::DeviceBase`, which calls the original functions of the game. The Xenos graphics modules use this base class, so the shims do not change what they draw.

To write a renderer of your own, derive from `rex::kernel::xd3d::DeviceBase` and its manager classes, such as `DrawManagerBase`, and return the device from `GetXD3DDevice` in your [graphics module](graphics.md#writing-a-graphics-module).

## Limits

The renderer does not support these features:

- The texture formats CTX1 and DXT3A
- Reading a render target on the CPU
- Drawing to a mip level other than the first
- Filling cube and volume textures with a function
- Command buffers. A draw that the game records with a device of the type `D3DDEVTYPE_COMMAND_BUFFER` is not visible.
- The display settings of `gpu.xenos`. The settings of [`gpu.xd3d`](../app/settings.md#gpu-xd3d) set the render size and the aspect ratio.

The renderer reads the memory of a texture or a buffer again when the game unlocks it. If the game writes to a texture without a call to Direct3D, call `TextureManager::ReloadTexture`.

The host has no sRGB format of one component. For an `8` texture (formats 2, 8 and 9) with the gamma sign mode on every component that the swizzle selects, the renderer keeps a second texture. It holds the linear value of each texel in 255ths, as a fetch constant slot returns it. A [fast slot](../reference/host-textures.md#views-of-fast-and-fetch-constant-slots) reads the second texture.

The renderer creates the second texture when it reads the memory of a texture that has the sign mode. Both textures get the texels of each read. The renderer reads the memory at these times:

- When it loads a texture whose header the game built itself
- When the game unlocks the texture. For a texture that the game created with a Direct3D function, the lock must not be read only. With several locks at the same time, one lock that is not read only is enough for each unlock that follows.
- At a call to `TextureManager::ReloadTexture`
- At the first draw that reads the texture through a fast slot after it got the sign mode, if it has no second texture. If the game holds only read only locks of a texture that it created with a Direct3D function, this is the first draw after the last unlock.

A write of `WriteHostTexture` to a texture with a second texture goes to both textures.

The renderer does not see a lock of a texture whose header the game built itself. If such a texture gets the sign mode during a lock, both textures hold the texels that the memory had at the first draw through a fast slot, until the unlock.

These textures have no second texture, and a fast slot reads their stored values:

- A volume texture in a 2D fetch, which reads its first slice
- A texture that the game created with a Direct3D function, before the first unlock of a lock of it that is not read only
- A texture that the game created with a Direct3D function and holds a lock of, if it had no second texture before the lock. If one of the locks is not read only, the next unlock ends this. A call to `TextureManager::ReloadTexture` ends it during the lock.
- A texture that a resolve, a draw, a clear or a full screen pass wrote, or that `WriteHostTexture` wrote while it had no second texture, until the game unlocks it. For a texture that the game created with a Direct3D function, the unlock of a read only lock does not end this.
- A texture with a level whose memory the renderer could not read at the load, until a load that reads every level

Every other format without an sRGB format needs [`[[fetch_constant_texture]]`](../reference/shader-layout.md#accuracy) for the gamma sign mode.

### Value Textures

A fast slot returns the sample of the host texture. Without more steps, the result is wrong for a texture with the biased sign mode, the integer number format or an exponent bias. The renderer then writes a warning that starts with `The texture` and names the sign modes, the number format and the exponent bias.

Add a [`[[value_texture]]`](../reference/shader-layout.md#value-textures) entry to the shader layout to get the values of the console for these textures:

```toml
[[value_texture]]
```

Build the shaders again after this change. The fetches of the marked slots then scale the sample with the rows of `g_TextureValues`. At each draw, the renderer writes the rows of every slot from the bound texture and its fetch constant. A title without the entry has no such constant, and the renderer does no work for it.

The renderer gives these values:

- The exponent bias of every format
- The biased sign mode and the integer number format of the formats with 8 bit components (`8`, `8_8`, `8_8_8_8`, DXT1, DXT2/3, DXT4/5, DXN and DXT5A) and with 16 bit components (`16`, `16_16` and `16_16_16_16`)

A texture that needs none of them gets rows that return the sample unchanged, as does a slot with a project texture from `SetHostTexture`.

The rows do not give these values, and the renderer writes a warning that ends with `which the value rows do not give`:

- Signed integers
- Signed components in a texture that has unsigned components too
- The gamma sign mode of a texture without an sRGB format and without a second texture
- The biased sign mode or the integer number format of any other format
- Biased integers on a fetch constant slot

The renderer checks a texture when the title binds it, and it checks it as a texture of a fast slot. It writes no warning for a biased integer on a fetch constant slot.

List such a slot in [`[[exact_texture]]`](../reference/shader-layout.md#accuracy). If the `slots` keys of the entries end before the slot of a texture that needs rows, the warning ends with `the [[value_texture]] rules hold no rows for slot` and the slot number. The renderer writes no warning for a shader or a slot below that number that the entries leave out.

With an entry, a resolve changes too. A resolve into a texture with the integer number format and 8 or 16 bit components stores the color divided by 255 or 65535, and the rows of a value slot multiply by the same number. Each of these resolves copies the pixels. Every shader that reads such a texture must multiply:

- Fetches of marked slots multiply, on fast and on fetch constant slots.
- A slot or a shader that the entries leave out, an exact slot, a shader from `ReplaceShader` or `CreateHostShader` and a full screen pass read the divided color. Mark every slot that reads such a texture, and multiply in your own shaders.

The results differ from the console in these cases:

- The biased sign mode and its lower limit apply to the filtered sample. The console applies them to each texel.
- The console rounds a biased 8 bit value to a multiple of 2^-14. The result is within 0.000031 of it.
- For the block formats, the host does not round the interpolated colors to 8 bits. A biased value can differ by up to 0.004.
- The border color of a biased component goes through the rows too.
- If a slot is fast in one shader of a draw and a fetch constant slot in the other, both shaders get the rows of the fetch constant slot.
- A slot has one set of rows, which are those of the texture that is bound to it.
- A draw into a texture stores the color as it is. If the texture has the integer number format, a value slot multiplies it by 255 or 65535.

## Troubleshooting

| Error message | Solution |
|---|---|
| `the driver rexgpu-xd3d requires an address or 0 in [shim] of the entrypoint for ...` | Add the address of each listed function to `[shim]`, or 0 if the game does not contain it. |
| `the driver rexgpu-xd3d requires ... in [xd3d] of the entrypoint` | The SDK does not know the Direct3D version of the game. Set the offset in the [`[xd3d]`](../reference/manifest.md#xd3d) table. |
| `the driver rexgpu-xd3d requires a [shaders] section` | Add the section to the manifest. |
| `shader layout: base 'reference' does not fit the driver rexgpu-xd3d` | Remove the key `base` from the layout file. |
| `the XD3D renderer did not start` | Add `rex::gpu-xd3d` to `SUPPORTED_DRIVERS` in the module list. If it is there, check that the setting `gpu.driver` does not select another module. |
| `shader ... is not in the shader cache` in the log | The game uses a shader that `shadergen` did not find or refused. See [Shaders](../shaders/index.md#troubleshooting). |
| `more than one module provides an XD3D renderer` | Keep one module with a render device in the module list. |
| `Direct3D function ... was called and the project lists no address for it in [shim]` in the log | Add the address of the function to `[shim]`. |
| `... was called on a recording device` in the log | The game records draws in a command buffer, which the renderer does not support. See [Limits](#limits). |
| `The XD3D renderer did not stop` in the log | A thread of the game did not end when the game was unloaded. Restart the program before you load another game. |
| `The command thread of the XD3D renderer did not end` in the log | The graphics driver did not return from a call. Restart the program before you load another game. |
