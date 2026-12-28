# Shaders

Xbox 360 games contain shaders that are compiled for the Xenos GPU. A host GPU cannot run them. The `shadergen` commands of the `rexglue` tool translate them to HLSL and compile them for Direct3D 12, Vulkan and Metal when you build your project. The result is a shader cache that is built into your program.

Use `shadergen` when your project replaces the graphics of a game with its own Direct3D 12, Vulkan or Metal renderer. A project that uses the Xenos graphics modules of the SDK does not need it.

## Requirements

- For Direct3D 12 and Vulkan, the DirectX Shader Compiler (`dxc`). The SDK uses the copy in the Vulkan SDK or on the `PATH`.
- For Metal, a Mac with the Metal compiler of Xcode. The SDK finds it with `xcrun`.
- Game files that contain uncompressed shaders, such as the XEX.

## Inspecting Shaders

List and disassemble the shaders in the game files:

```
rexglue shadergen info assets
rexglue shadergen disasm assets --output disassembly
```

`info` prints the type and the hash of each shader. `disasm` writes one text file for each shader to the folder `disassembly`, with the hash as the file name. The hash identifies a shader in the messages of `shadergen`, in the shader cache and in the layout file.

Both commands search the folder and its subfolders. The tool decrypts and decompresses a XEX itself. In the XEX and in all other files, it finds only shaders that are stored whole and uncompressed. If a game packs its shaders into compressed archives, extract the archives first.

## Translating Shaders

Translate and compile the shaders:

```
rexglue shadergen build assets --output generated/shaders --emit-hlsl generated/hlsl
```

`--emit-hlsl` keeps the HLSL so that you can read it.

Without `--target`, the command builds the shaders for Direct3D 12 and Vulkan. For a Metal renderer, select the `metal` target:

```
rexglue shadergen build assets --output generated/shaders --target metal
```

The output folder contains these files:

| File | Contents |
|---|---|
| `shader_cache.cpp` | Source file that adds the cache to your program |
| `shader_cache_dxil.bin` | Shaders for Direct3D 12 |
| `shader_cache_spirv.bin` | Shaders for Vulkan |
| `shader_cache_metal.bin` | Shaders for Metal |
| `shared_constants.h` | C++ definition of the constants that your renderer fills |

See [Command Line](../reference/cli.md) for all options.

## Adding Shaders to the Build

Add a `[shaders]` section to the project manifest:

```toml
[shaders]
input = "assets"
out_directory_path = "generated/shaders"
```

Code generation now builds the shader cache, and CMake compiles it into your program. The cache is built again only when an input changes. `dxc` must be installed for every code generation run, even if the cache is up to date.

For a Metal renderer, add the `targets` key. Code generation then needs the Metal compiler in place of `dxc`:

```toml
[shaders]
input = "assets"
out_directory_path = "generated/shaders"
targets = ["metal"]
```

See [Project Manifest](../reference/manifest.md) for the other keys.

## Loading a Shader

The cache identifies each shader by its hash. Load the shaders for your graphics API once and look up each shader by its hash:

```cpp
#include <rex/xenos/shader_cache.h>

const rex::xenos::ShaderCache& cache = REX_SHADER_CACHE();

// Keep the result for as long as you use the shader data.
rex::Result<rex::xenos::ShaderObjects> shaders = cache.LoadSPIRV();

if (shaders) {
  if (const rex::xenos::ShaderCacheEntry* entry = cache.FindEntry(hash)) {
    std::span<const rex::u8> spirv = shaders->Get(*entry);
    // Create the shader module.
  }
}
```

Call `LoadDXIL` for Direct3D 12 and `LoadMetal` for Metal. The data of a Metal shader is a Metal library. See [Shader Cache](../reference/cli.md#shader-cache) for how to create the function from it.

To get the hash of a shader while the game runs, pass the bytes of its compiled shader file to `rex::xenos::GetShaderHash`. The microcode alone is not enough, and the function returns an error for data that is not a compiled shader.

`FindEntry` returns null when the shader is not in the cache. Your renderer must handle this case, because some shaders cannot be translated.

## Connecting the Shaders to Your Renderer

The translated shaders expect their inputs in fixed places. Your renderer provides:

- The vertex and pixel shader constants of the game
- The shared constants, as defined in `shared_constants.h`
- Descriptor heaps for textures and samplers, which are argument buffers on Metal
- Vertex buffers in the declared formats

[Shader Binding Layout](../reference/shader-layout.md) lists the default place of each input. [Host Textures](../reference/host-textures.md) explains how to create the textures. For Metal, start with the [Metal](../reference/shader-layout.md#metal) section of the layout reference.

To change the layout, create a `config` folder in your project, write the default layout to a file in it and edit the file:

```
rexglue shadergen layout --output config/shader_layout.toml
```

Then set the `layout` key in the `[shaders]` section to the path of the file. Most games need their own list of vertex inputs in this file.

## Accuracy

The Xenos GPU handles some calculations differently from a host GPU, such as the rounding of sums and products. By default, the translated shaders use the fast instructions of the host. To reproduce the console more closely at the cost of speed, set the [accuracy keys](../reference/shader-layout.md#accuracy) in the layout file.

## Troubleshooting

| Problem | Solution |
|---|---|
| No shaders are found. | Check for compressed game archives and extract them first. |
| `warning: refused <hash> ...` | The shader uses a feature that cannot be translated, and the message names it. The shader is not in the cache, and the build continues. A change to the layout file can fix some of these cases. See [Unsupported Features](../reference/shader-layout.md#what-the-back-end-does-not-translate). |
| `dxc` or the Metal compiler reports an error. | The build fails and writes no cache. Fix the reported shader, which is often caused by a change in the layout file. |
| `the Metal compiler was not found` | The message contains the `xcrun` query that failed and its output. Install Xcode with its Metal compiler, or select the correct Xcode with `xcode-select`. |
