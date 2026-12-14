# Shader Binding Layout

The HLSL back end of [`shadergen hlsl`](cli.md#shadergen-hlsl) knows what a shader does, and the layout file names where each input of the emitted code lives in the host. A project that matches the reference layout needs no file. A project with its own constant buffers, vertex declarations or interpolators passes a TOML file with `--layout`.

Start from the file that [`shadergen layout`](cli.md#shadergen-layout) writes instead of typing keys from memory:

```
rexglue shadergen layout --output shader_layout.toml
```

It holds every key the layout accepts at its reference value, each with a one line comment on what it does and which placeholders its expression takes. The tables that are empty by default are examples in comments. The command and the parser read the same table of keys, so a key cannot be in one and missing from the other.

Every key is optional. A key that is missing keeps its reference value, and a key the layout does not have is an error that names it.

## Keys

| Key | Default | Meaning |
|---|---|---|
| `header` | `rexglue_shader.hlsli` | The file every emitted shader includes. The command serves the reference header as `rexglue_shader.hlsli`. A project header includes it or defines the [names the emitted files use](#names-the-header-provides). |
| `exact_arithmetic` | `false` | Selects the console rules for multiply, max, min, reciprocal, reciprocal square root and log. The default emits plain HLSL. With `true` the shaders call `rexMul`, `rexMax`, `rexMin`, `rexLogc`, `rexRcpc`, `rexRcpf`, `rexRsqc`, `rexRsqf` and `rexAddress` from the header. |
| `trim_output` | `true` | Leaves out registers and components nothing reads, constants nothing uses and the temporaries of an instruction that writes one value. The shader computes the same values. `false` emits every instruction as the hardware executes it, for comparing outputs. |
| `bool_macro` | `BOOL_BIT` | The macro that tests a bool constant by its index in the unified file of 256 bools. Vertex bools are 0 to 127 and pixel bools 128 to 255. |
| `spec_constants_function` | `g_SpecConstants` | The function that returns the specialization constant mask. |
| `loop_constant_expression` | empty | The `int4` expression for a loop constant the shader does not define as a literal. `{index}` is replaced by the register index. When empty, a shader that reads such a loop constant is refused. |
| `alpha_test` | `true` | Adds the [alpha test](#alpha-test) at the end of a pixel shader that writes the first color output. |
| `alpha_test_spec_mask` | `2` | The specialization mask bit that turns the alpha test on. |
| `half_pixel_offset` | `true` | Adds the half pixel offset at the end of a vertex shader. The offset reads `g_HalfPixelOffset` from the [shared constants](#shared-constants). |
| `pixel_position_expression` | see the reference header | The `float4` expression for the register the shader header names for the pixel position. `iPos` and `iFace` are the position and front face inputs. |
| `shared_push_member`, `shared_block_name`, `shared_cbuffer_register` | `SharedConstants`, `SharedConstants`, `b2, space4` | Where the constants shared by both stages live, which is the push constant member on Vulkan and the block name and register on Direct3D 12. |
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

## Shared Constants

The shared block holds the values that both stages read. It starts with four tables of texture and sampler indexes, each `descriptor_table_bytes` long. The `[[shared_constant]]` entries place the other values after the tables:

```toml
[[shared_constant]]
name = "g_BooleansArray"
type = "uint4"
offset = 256
count = 2

[[shared_constant]]
name = "g_HalfPixelOffset"
type = "float2"
offset = 288
```

| Key | Default | Meaning |
|---|---|---|
| `name` | required | The HLSL identifier of the value. The member of the C++ struct has the same name. |
| `type` | required | A `float`, `uint` or `int` scalar, or a vector of two to four of them such as `float2` or `uint4`. For an array, the type of one row. |
| `offset` | required | The offset in bytes from the start of the shared block. |
| `count` | a single value | The number of rows of an array, each 16 bytes. |

The reference table holds these values:

| Name | Type | Offset in bytes | Rows |
|---|---|---|---|
| `g_BooleansArray` | `uint4` | 256 | 2 |
| `g_HalfPixelOffset` | `float2` | 288 | single value |
| `g_AlphaTestReference` | `float` | 296 | single value |
| `g_AlphaTestFunction` | `uint` | 300 | single value |

A table in the file replaces the whole reference table. The reference header reads `g_BooleansArray`, `g_AlphaTestReference` and `g_AlphaTestFunction`. A vertex shader with `half_pixel_offset` reads `g_HalfPixelOffset`, and the command refuses it when the table lacks the value.

The command refuses a table with an entry that

- has a name that is not an HLSL identifier, or a name another entry has
- starts at an offset that is not a multiple of 4
- is a single value that crosses a 16 byte row
- is an array at an offset that is not a multiple of 16
- starts inside the descriptor tables, below four times `descriptor_table_bytes`
- overlaps another entry

The message gives the name of the entry.

The command writes two files from the table, one for the shaders and one for the host code:

- `shared_constants.hlsli`, which the reference header includes. `shadergen hlsl` writes it beside the reference header, and `shadergen build` serves it to DXC. On Vulkan it reads each value from the address in `g_PushConstants`. On Direct3D 12 it defines `REX_SHARED_CONSTANT_MEMBERS`, the members that each shader places in its shared constant buffer.
- `shared_constants.h`, which `shadergen build` writes to its output folder. It declares the struct `rex::shader::SharedConstants` with each value at its offset, checked with `static_assert`, and a constant `k<Usage><Index>Location` with the location of each entry of the [`[[vertex_input]]`](#vertex-inputs) table, such as `kPosition0Location`. A project includes it by its path from the project folder, such as `generated/shaders/shared_constants.h`.

## Alpha Test

A pixel shader that writes the first color output calls `rexAlphaTest` at the end with the alpha of that output. The reference header compares the alpha with `g_AlphaTestReference` by the function in `g_AlphaTestFunction` and discards the pixel when the compare fails. The functions are those of the console:

| `g_AlphaTestFunction` | The pixel passes when |
|---|---|
| 0 | never |
| 1 | the alpha is less than the reference |
| 2 | the alpha equals the reference |
| 3 | the alpha is less than or equal to the reference |
| 4 | the alpha is greater than the reference |
| 5 | the alpha differs from the reference or is NaN |
| 6 | the alpha is greater than or equal to the reference |
| 7 | always |

The compare is exact. A host with the alpha test off writes 7. A host that leaves the shared block at zero gets every pixel of these shaders discarded.

## Compile

`shadergen build` compiles the HLSL with DXC. The profiles and the DXC arguments are keys of the layout.

| Key | Default | Meaning |
|---|---|---|
| `vertex_profile` | `vs_6_0` | The DXC profile of vertex shaders. |
| `pixel_profile` | `ps_6_0` | The DXC profile of pixel shaders. |

The arguments are in one table for each target. Each has three lists that default to empty:

```toml
[compile.dxil]
arguments = ["-HV", "2021", "-all-resources-bound"]
pixel_arguments = ["-Qstrip_reflect"]

[compile.spirv]
arguments = ["-fvk-use-dx-layout"]
vertex_arguments = ["-fvk-invert-y"]
```

| Key | Meaning |
|---|---|
| `arguments` | Passed for every shader of the target. |
| `vertex_arguments` | Passed after `arguments` for vertex shaders. |
| `pixel_arguments` | Passed after `arguments` for pixel shaders. |

The command fixes only these arguments. They are `-E main`, the profile with `-T`, one `-I` for each include directory, and `-spirv` for the SPIR-V target. Everything else comes from the lists, in the order of the file.

## Specialization Mask

A project specializes a shader at run time with a mask of bits, which the emitted code reads through `spec_constants_function`. The translator reports which bits one shader reads, as the union of two sources:

- The alpha test bit, `alpha_test_spec_mask`, when a pixel shader ends with the alpha test.
- The `spec_mask` of every vertex input the shader fetches. The key is part of a `[[vertex_input]]` entry and of the entries of a per shader override, and it defaults to 0.

`shadergen info` prints the mask of each shader, and the summary of `shadergen build` prints it with the hash.

| Key | Default | Meaning |
|---|---|---|
| `variant_profile` | empty | The DXIL profile of a shader whose mask is not zero, for a project that builds those shaders as library variants and links them itself, for example `lib_6_3`. The shader is compiled without `-E`, because a library profile has no entry point. Empty compiles every shader with the profile of its stage. SPIR-V is not affected. |

```toml
variant_profile = "lib_6_3"

[[vertex_input]]
usage = "Position"
location = 0
spec_mask = 0x10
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
| `spec_mask` | `0` | The specialization mask bits a shader reads when it fetches this input. See [Specialization Mask](#specialization-mask). |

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

## Look Rules

A project changes how its shaders look by naming a function in its own HLSL header and telling the layout where to call it. The rules are keys of the layout file. The tool loads no code of the project.

### Compare Fetch

A shader that tests a depth map compares the fetched depth with a reference depth, and the result is 0 or 1 for each sample. A project that wants a filtered result calls its own function with the coordinate of the fetch instead. A `[[compare_fetch]]` rule does that for the fetches of one sampler:

```toml
[[compare_fetch]]
sampler = "ShadowMap"
function = "shadowCompare({texture}, {uv}, {ref})"
```

| Key | Default | Meaning |
|---|---|---|
| `sampler` | required | The name of the sampler in the shader container. `shadergen info` prints the names. |
| `function` | required | The expression of one compare, with a float result. `{texture}` is the texture descriptor index of the sampler, `{uv}` the coordinate of the fetch as a `float2`, and `{ref}` the component of the other operand. |
| `allow_unused` | `false` | Accepts a run in which the rule rewrites nothing. |

The back end follows the fetches and the compares of one shader in program order:

- A 2D fetch from the sampler stores its coordinate when it is not predicated, has a zero offset and stores the x component of the result in a register. The component of the register now holds a tap.
- A fetch stores the condition it ran under, which is none for an unconditional exec block, or the bool constant and its polarity for a conditional one. A fetch in a block under the predicate stores no tap, because the predicate changes while the shader runs.
- Any other write to a component of that register forgets the tap. A label, a jump, a loop start and a loop end forget every tap, because the tap is not stored on every path that reaches the compare.
- A compare uses a tap when the tap has no condition, or when the block of the compare has the same bool constant and polarity as the block of the fetch. Otherwise the compare is emitted as it is, and the tap stays for a later block.
- A vector greater-than or greater-or-equal compare whose first operand is a register that holds a tap in every component the result needs is emitted for each of those components as a call of the function. The result register must differ from both operand registers, and the first operand has no negation or absolute value.
- Any other compare is emitted as it is, and so is a fetch that a tap does not cover.

One rule stores at most eight fetches in one shader, and the saved coordinates live in an array of eight `float2` values in the shader. A ninth fetch is emitted as an ordinary fetch, and a compare that reads it is emitted as an ordinary compare. The summary reports how many fetches went beyond the limit.

A compare of one tap in the fifth sample reads:

```hlsl
compareUV0[4] = r0.xy;
r1.x = tfetch2D(ShadowMap_Texture2DDescriptorIndex, ShadowMap_SamplerDescriptorIndex, r0.xy, float2(0.0, 0.0)).x;
...
v = float4(shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[4], r3.x), 0.0, 0.0, 0.0);
```

The coordinate is saved before the fetch, because the shader can write the fetched value over the register that held the coordinate.

### Literal Rules

A shader keeps constants in its own literal table, and a look change sometimes needs one of them to depend on a value of the project. A `[[literal_rule]]` replaces a float literal with an expression. A rule matches a literal by its 32 bit pattern with `equals`, or by its distance from a list of anchors with `near`:

```toml
[[literal_rule]]
when_sampler = "ShadowMap"
stage = "pixel"
equals = 0x3A800000
expression = "({value} * g_ShadowScale)"

[[literal_rule]]
when_sampler = "ShadowMap"
stage = "pixel"
near = [0.5, 1.0]
within = 0.0029296875
expression = "({anchor} + ({value} - {anchor}) * g_ShadowScale)"
```

| Key | Default | Meaning |
|---|---|---|
| `when_sampler` | empty | Applies the rule only to shaders that have a sampler with this name. Empty applies it to every shader. |
| `stage` | both | `"vertex"` or `"pixel"`. |
| `equals` | one of `equals` and `near` | The 32 bit pattern of the literal, for example `0x3A800000`. |
| `near` | one of `equals` and `near` | A list of anchors. A literal matches when it differs from an anchor by at most `within` and is not equal to the anchor. The first anchor that matches is used. |
| `within` | required with `near` | The largest distance from an anchor. |
| `expression` | required | The HLSL expression that takes the place of the literal. `{value}` is the literal as an exact float, written `asfloat(0x...u)`. `{anchor}` is the anchor that matched, and only a `near` rule takes it. |
| `allow_unused` | `false` | Accepts a run in which the rule rewrites nothing. |

The rules are tried in file order, and the first one that matches a literal component rewrites it. Each component of a literal is matched on its own, and a shader that reads the same component many times counts one rewrite. A literal that is equal to an anchor keeps its value, so a rule with the anchors 0.5 and 1.0 leaves those two numbers as they are. The rewrite applies to the literal wherever the shader reads it, with the negation or absolute value of the operand kept outside the expression. A literal table entry with a rewritten component is declared as a `float4` of expressions:

```hlsl
float4 c7 = float4((asfloat(0x3A800000u) * g_ShadowScale), (0.5 + (asfloat(0x3F004000u) - 0.5) * g_ShadowScale), asfloat(0x3F000000u), asfloat(0x40000000u));
```

### Shadow Filtering Example

A project changes the shadow look of its pixel shaders in two steps. It filters each depth compare in its own function, and it scales the sample spread that the shader keeps in its literals. The rules together read like this.

```toml
[[compare_fetch]]
sampler = "ShadowMap"
function = "shadowCompare({texture}, {uv}, {ref})"

[[literal_rule]]
when_sampler = "ShadowMap"
stage = "pixel"
equals = 0x3A800000
expression = "({value} * g_ShadowScale)"

[[literal_rule]]
when_sampler = "ShadowMap"
stage = "pixel"
near = [0.5, 1.0]
within = 0.0029296875
expression = "({anchor} + ({value} - {anchor}) * g_ShadowScale)"
```

To write the rules, run `shadergen info` on the shaders. The listing of a shadow shader shows the sampler name `ShadowMap` in its texture bindings and the literal `0.0009765625 (0x3A800000)` in its float literals. The header of the project defines `shadowCompare` and `g_ShadowScale`.

A run over a folder then prints one line for each rule, and a rule with a misspelt sampler name fails the run with the list of the sampler names that the folder holds:

```
summary:
  files read: 120
  files repeating a shader: 0
  shaders written: 120
  shaders refused: 0
  rule [[compare_fetch]] number 1 (ShadowMap): 9 shaders, 36 rewrites
  rule [[literal_rule]] number 1 (equals 0x3A800000, sampler ShadowMap): 9 shaders, 9 rewrites
  rule [[literal_rule]] number 2 (near 0.5, 1 within 0.0029296875, sampler ShadowMap): 9 shaders, 41 rewrites
```

### Rule Checks

The command checks every rule so that a wrong name does not pass unnoticed:

- A key the layout does not have, a placeholder an expression does not take and a brace that never closes are errors. The message names the key, the position of the rule in the file and the set that is allowed.
- A rule that names a sampler no shader of the run has is an error. This holds for `sampler` and for `when_sampler`. The message lists the sampler names the run found, which catches a misspelt name.
- A rule that matched nothing in the whole run is marked `unused` in the summary, and the command exits with an error. A rule that is meant to match nothing in some runs sets `allow_unused = true`.
- The summary prints one line for each rule with the number of shaders it applied to and the number of rewrites it made:

```
summary:
  files read: 120
  files repeating a shader: 0
  shaders written: 120
  shaders refused: 0
  rule [[compare_fetch]] number 1 (ShadowMap): 9 shaders, 36 rewrites
```

The names a rule needs come from `shadergen info`. For every shader it prints the sampler name of each texture binding, and each float literal with its value and its 32 bit pattern in hexadecimal.

## Names the Header Provides

The emitted files rely on these names, and the reference header defines all of them:

- `REX_FLT_MAX`, `SPEC_CONSTANT_ALPHA_TEST` and `REX_MAX_CUBE_MAP_DIRECTIONS`.
- For Vulkan, `g_PushConstants` with one 64 bit address member for each push member, declared before the header includes `shared_constants.hlsli`, and the specialization constant `g_SpecConstants`.
- For Direct3D 12, the function `g_SpecConstants()`.
- The values of the [shared constants](#shared-constants), through `shared_constants.hlsli`. A project header that replaces the reference header includes that file itself.
- `g_Booleans(word)` and the macro named by `bool_macro`, `BOOL_BIT` in the reference header.
- `rexAlphaTest(alpha)`, which runs the [alpha test](#alpha-test).
- The descriptor heaps `g_Texture2DDescriptorHeap`, `g_Texture3DDescriptorHeap`, `g_TextureCubeDescriptorHeap` and `g_SamplerDescriptorHeap`, and the functions `getTexture2DDimensions` and `getTexture3DDimensions`.
- `tfetch2D`, `tfetch3D`, `tfetchCube`, `getWeights2D` and `getWeights3D`, the struct `CubeMapData` and the function `cube`.
- `tfetch2DLod`, `tfetch3DLod` and `tfetchCubeLod`, which take an explicit LOD as their last argument, and `tfetch2DBias`, `tfetch3DBias` and `tfetchCubeBias`, which take a bias of the computed LOD. See [Texture LOD](#texture-lod).

A cube map operation stores one direction in `CubeMapData`, which holds `REX_MAX_CUBE_MAP_DIRECTIONS` of them, 8 by default. A shader with more cube operations fails to compile with a message that names the number it needs. A project raises the limit with a compile argument, such as `-DREX_MAX_CUBE_MAP_DIRECTIONS=9` in the [`[compile]`](#compile) lists. A cube operation inside a loop counts once, and its later directions overwrite the last slot at run time.

## Control Flow

The back end emits `if`, `else` and `for` when the jumps and loops of a shader nest, as with forward jumps over a then block, a then block that ends in a jump over an else block, and loop starts paired with loop ends. A shader with any other shape, such as a jump backwards, runs in a `while` loop over a `switch` on a program counter, with the same results.

A loop runs the count held in the low byte of its loop constant. The second byte is the start address and the third the step, and a read of the loop address inside the loop gets the start plus the step times the iteration.

## Texture LOD

A texture fetch picks its LOD as Xenia does:

- A pixel shader fetch that uses the computed LOD calls `tfetch2D`, `tfetch3D` or `tfetchCube`. When the fetch also uses the LOD register or has a LOD bias, it calls the `Bias` form with their sum.
- Any other fetch, which is every vertex shader fetch and a fetch with `UseComputedLOD=false`, calls the `Lod` form. The LOD is the LOD register when the fetch uses it, plus the LOD bias of the instruction, or 0.
- `setTexLOD` writes the LOD register, a float named `tfetchLOD` that starts at 0.
- The LOD bias of the fetch constant is left to the host sampler.

A 1D texture is a 2D texture of height 1, as Xenia binds it. Its fetch reads the 2D descriptor table at the coordinate `float2(x, 0.0)`, and its weights are along x only.

## What the Back End Does Not Translate

The command refuses a shader that uses memory export, call or return, dynamic register indexing, a texture fetch with register gradients or unnormalized coordinates, a fetch operation other than `tfetch`, `getWeights` and `setTexLOD`, a texture fetch from a fetch constant past the end of the descriptor tables (16 and above with the default `descriptor_table_bytes`), or a loop constant with no literal and no `loop_constant_expression`. The refusal names the feature.

The edge flag and kill vertex exports are ignored. Texture filters and anisotropy are left to the host samplers.
