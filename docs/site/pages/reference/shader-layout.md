# Shader Binding Layout

The HLSL back end of [`shadergen hlsl`](cli.md#shadergen-hlsl) knows what a shader does, and the layout file names where each input of the emitted code lives in the host. A project that matches the reference layout needs no file. A project with its own constant buffers, vertex declarations or interpolators passes a TOML file with `--layout`.

Every key is optional. A key that is missing keeps its reference value, and a key the layout does not have is an error that names it.

## Keys

| Key | Default | Meaning |
|---|---|---|
| `header` | `rexglue_shader.hlsli` | The file every emitted shader includes. The command writes the reference header under this name. A project that has its own header defines the names listed below. |
| `exact_arithmetic` | `false` | Selects the console rules for multiply, max, min, reciprocal, reciprocal square root and log. The default emits plain HLSL. With `true` the shaders call `rexMul`, `rexMax`, `rexMin`, `rexLogc`, `rexRcpc`, `rexRcpf`, `rexRsqc`, `rexRsqf` and `rexAddress` from the header. |
| `trim_output` | `true` | Leaves out registers and components nothing reads, constants nothing uses and the temporaries of an instruction that writes one value. The shader computes the same values. `false` emits every instruction as the hardware executes it, for comparing outputs. |
| `bool_macro` | `BOOL_BIT` | The macro that tests a bool constant by its index in the unified file of 256 bools. Vertex bools are 0 to 127 and pixel bools 128 to 255. |
| `spec_constants_function` | `g_SpecConstants` | The function that returns the specialization constant mask. |
| `loop_constant_expression` | empty | The `int4` expression for a loop constant the shader does not define as a literal. `{index}` is replaced by the register index. When empty, a shader that reads such a loop constant is refused. |
| `alpha_test` | `true` | Adds the alpha test at the end of a pixel shader. |
| `alpha_test_spec_mask` | `2` | The specialization mask bit that turns the alpha test on. |
| `alpha_threshold` | `g_AlphaThreshold` | The float the alpha of the first colour output is compared against. |
| `half_pixel_offset` | `true` | Adds the half pixel offset at the end of a vertex shader. |
| `half_pixel_offset_value` | `g_HalfPixelOffset` | The `float2` the offset is read from. |
| `pixel_position_expression` | see the reference header | The `float4` expression for the register the shader header names for the pixel position. `iPos` and `iFace` are the position and front face inputs. |
| `shared_push_member`, `shared_block_name`, `shared_cbuffer_register` | `SharedConstants`, `SharedConstants`, `b2, space4` | Where the constants shared by both stages live, which is the push constant member on Vulkan and the block name and register on Direct3D 12. |
| `shared_constants_macro` | `DEFINE_SHARED_CONSTANTS` | The header macro that declares the shared constant buffer on Direct3D 12. |
| `descriptor_table_bytes` | `64` | The size in bytes of one table of texture or sampler indexes in the shared block. |

The float constants of each stage use a table of three keys:

```toml
[vertex_constants]
push_member = "VertexShaderConstants"
block_name = "VertexShaderConstants"
cbuffer_register = "b0, space4"

[pixel_constants]
push_member = "PixelShaderConstants"
block_name = "PixelShaderConstants"
cbuffer_register = "b1, space4"
```

## Vertex Inputs

A compiled vertex shader names its vertex elements by usage and usage index. The layout maps each pair to a host type and an input location. The table is for the whole title.

```toml
[[vertex_input]]
usage = "Position"
index = 0
type = "float4"
location = 0

[[vertex_input]]
usage = "TexCoord"
index = 0
type = "uint4"
location = 7
wrapper = "unpackHalf({value})"
```

| Key | Default | Meaning |
|---|---|---|
| `usage` | required | `Position`, `BlendWeight`, `BlendIndices`, `Normal`, `PointSize`, `Color`, `TexCoord`, `Tangent`, `Binormal`, `TessFactor` and the other names the shader container uses, ignoring case. |
| `index` | `0` | The usage index. |
| `type` | `float4` | The HLSL type of the input. An input of an integer type is read with `asfloat` when `wrapper` is empty. |
| `location` | `0` | The input location. |
| `wrapper` | empty | An expression that turns the input into a `float4`. `{value}` is the input and `{index}` the usage index. |

A table in the file replaces the whole reference table. A shader that fetches an element the table lacks is refused.

### Per Shader Override

A shader that declares an element differently from the rest of the title takes an override keyed by its hash. The override wins for that shader only, and the title table answers for every element the override does not list.

```toml
[[vertex_input_override]]
shader = "0x00112233AABBCCDD"

[[vertex_input_override.input]]
usage = "Position"
type = "uint4"
location = 4
```

`shader` is the hash that `shadergen info` prints, in hexadecimal.

## Interpolators

The interpolators of the emitted vertex and pixel shaders form a fixed signature. The container lists which interpolators a shader uses, and the layout states what each one is. The reference layout has `TexCoord` 0 to 15 followed by `Color` 0 and 1 with centroid interpolation. A shader that uses an interpolator the layout lacks is refused.

```toml
[[interpolator]]
usage = "TexCoord"
index = 0

[[interpolator]]
usage = "Color"
index = 1
centroid = true
```

A table in the file replaces the whole reference table.

## Names the Header Provides

The emitted files rely on these names, and the reference header defines all of them:

- `REX_FLT_MAX`, `SPEC_CONSTANT_ALPHA_TEST` and `REX_MAX_CUBE_MAP_DIRECTIONS`.
- For Vulkan, `g_PushConstants` with one 64 bit address member for each push member, `g_Booleans(word)`, `g_HalfPixelOffset`, `g_AlphaThreshold` and the specialization constant `g_SpecConstants`.
- For Direct3D 12, the macro named by `shared_constants_macro`, and the function `g_SpecConstants()`.
- The descriptor heaps `g_Texture2DDescriptorHeap`, `g_Texture3DDescriptorHeap`, `g_TextureCubeDescriptorHeap` and `g_SamplerDescriptorHeap`.
- `tfetch2D`, `tfetch3D`, `tfetchCube`, `getWeights2D` and `getWeights3D`, the struct `CubeMapData` and the function `cube`.

## Control Flow

The back end emits `if`, `else` and `for` when the jumps and loops of a shader nest, as with forward jumps over a then block, a then block that ends in a jump over an else block, and loop starts paired with loop ends. A shader with any other shape, such as a jump backwards, runs in a `while` loop over a `switch` on a program counter, with the same results.

A loop runs the count held in the low byte of its loop constant. The second byte is the start address and the third the step, and a read of the loop address inside the loop gets the start plus the step times the iteration.

## What the Back End Does Not Translate

The command refuses a shader that uses mini fetch, memory export, call or return, dynamic register indexing, a texture fetch with register LOD, register gradients or unnormalized coordinates, a fetch operation other than `tfetch` and `getWeights`, a 1D texture, or a loop constant with no literal and no `loop_constant_expression`. The refusal names the feature.

The edge flag and kill vertex exports are ignored. Texture filters, anisotropy and LOD bias are left to the host samplers.
