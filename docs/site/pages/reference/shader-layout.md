# Shader Binding Layout

The HLSL back end of [`shadergen hlsl`](cli.md#shadergen-hlsl) knows what a shader does, and the layout file names where each input of the emitted code lives in the host. A project that matches the reference layout needs no file. A project with its own constant buffers, vertex declarations or interpolators passes a TOML file with `--layout`.

Start from the file that [`shadergen layout`](cli.md#shadergen-layout) writes instead of typing keys from memory:

```
rexglue shadergen layout --output shader_layout.toml
```

It holds every key the layout accepts at its reference value, each with a one line comment on what it does and which placeholders its expression takes. The tables that are empty by default and the reference `[[vertex_input]]` table are in comments. The command and the parser read the same table of keys, so a key cannot be in one and missing from the other.

Every key is optional. A key that is missing keeps its reference value, and a key the layout does not have is an error that names it.

## Keys

| Key | Default | Meaning |
|---|---|---|
| `header` | `rexglue_shader.hlsli` | The header of the emitted shaders. The default is the reference header, which the command serves as [several files](#names-the-header-provides). A project header includes the reference header or defines the names the emitted files use. |
| `trim_output` | `true` | Leaves out registers and components nothing reads, constants nothing uses and the temporaries of an instruction that writes one value. The shader computes the same values. `false` emits every instruction as the hardware executes it, for comparing outputs. |
| `bool_macro` | `BOOL_BIT` | The macro that tests a bool constant by its index in the unified file of 256 bools. Vertex bools are 0 to 127 and pixel bools 128 to 255. |
| `loop_constant_expression` | empty | The `int4` expression for a loop constant the shader does not define as a literal. `{index}` is replaced by the register index. When empty, a shader that reads such a loop constant is refused. [Shared Constants](#shared-constants) states how an expression reads an array of the shared block. |
| `alpha_test` | `true` | Adds the [alpha test](#alpha-test) at the end of a pixel shader that writes the first color output. |
| `alpha_test_variants` | `false` | Builds each pixel shader with the alpha test a second time without it. The shader cache then holds both objects. The key needs `alpha_test`. See [Shaders Without the Alpha Test](#shaders-without-the-alpha-test). |
| `half_pixel_offset` | `true` | Adds the half pixel offset at the end of a vertex shader. The offset reads `g_HalfPixelOffset` from the [shared constants](#shared-constants). |
| `pixel_position_expression` | see `shadergen layout` | The `float4` expression for the register the shader header names for the pixel position. `iPos` and `iFace` are the position and front face inputs. |
| `shared_push_member`, `shared_block_name`, `shared_cbuffer_register` | `SharedConstants`, `SharedConstants`, `b2, space4` | Where the constants shared by both stages live, which is the push constant member on Vulkan and the block name and register on Direct3D 12. |
| `descriptor_table_bytes` | `64` | The size in bytes of one table of texture or sampler indexes in the shared block, a multiple of 16 of at least 16. Each fetch constant has one index of 4 bytes in each table. |
| `texture_class_limit` | `4` | The highest number of [texture classes](#texture-classes) that one fetch constant of one shader gets functions for. |

### Shader Names

The `[shader_names]` table gives shaders names, which is optional. Every key that takes the hash of a shader takes its name too, and one list can hold both:

```toml
[shader_names]
ground = "0x00112233AABBCCDD"

[[exact_texture]]
shaders = ["ground", "0x8899AABBCCDDEEFF"]
slots = [0, 3]
```

Quote a name that has other characters than letters, digits, `_` and `-`. These are errors:

- a name that reads as a hexadecimal number, such as `face`
- two names for one shader
- a name in a rule that the table does not have

An error about a rule prints the name after the hash of the shader.

### Accuracy

The `[accuracy]` table selects between fast shaders and shaders with the results of the console. Each key takes `"fast"`, the default, or `"exact"`. Any other value is an error.

```toml
[accuracy]
vertex_math = "fast"
pixel_math = "fast"
textures = "fast"
```

| Key | Meaning |
|---|---|
| `vertex_math` | The [arithmetic](#arithmetic) of vertex shaders. |
| `pixel_math` | The [arithmetic](#arithmetic) of pixel shaders. |
| `textures` | How the shaders read textures. With `"fast"`, they use samplers of the host, except for the slots of the tables below. With `"exact"`, they compute the texel, the filters and the mip level as the console does. See [Host Textures](host-textures.md). |

Exact shaders have many more instructions than fast ones. Changing a value translates and compiles the shaders again.

Two tables select another way to read single slots while `textures` is `"fast"`:

| Table | How the shaders read the listed slots |
|---|---|
| `[[exact_texture]]` | As with `textures = "exact"`. |
| `[[fetch_constant_texture]]` | With a sampler of the host. The shader applies the sign modes, the exponent bias, the LOD bias and the clamp modes of the fetch constant. See [Fast and Fetch Constant Slots](host-textures.md#fast-and-fetch-constant-slots). |

```toml
[[exact_texture]]
shaders = ["0x00112233AABBCCDD"]
slots = [0, 3]

[[fetch_constant_texture]]
slots = [5]
```

A slot in both tables is exact. When a shader uses `getWeights` on a fast slot, the slot is a fetch constant slot in that shader, without a table.

Both tables have the same keys:

| Key | Default | Meaning |
|---|---|---|
| `shaders` | every shader | The shaders the rule applies to, as for [`[[compare_fetch]]`](#compare-fetch). |
| `slots` | every fetch constant | The fetch constants the rule applies to, from 0 to 31. |
| `allow_unused` | `false` | Accepts a run in which no shader reads a texture of the rule. |

### Constants of Each Stage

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

Each stage has a file of 256 float constants, and the host buffer of each stage holds all 256 registers. A read with a relative index indexes the whole file as the console does, and an index past the end reads vertex constant 0. A read with a relative index takes every register from the host buffer. When a shader indexes an array that holds literals of the shader, the host writes these literals to their registers in the buffer. On Direct3D 12 a pixel shader with a relative read declares the vertex block too and reads that register from it, so the host binds the vertex block to the pixel stage for these shaders. The command refuses such a pixel shader when the vertex and pixel blocks have the same register or the same name.

## Shared Constants

The shared block holds the values that both stages read. It starts with four tables of `descriptor_table_bytes` each. The first three hold the indexes of the 2D, the 3D and stacked, and the cube [texture views](host-textures.md). The fourth holds the indexes of the [samplers](host-textures.md#samplers-of-fast-and-fetch-constant-slots). An exact slot reads its view index from `g_ExactTextureIndexes` instead. The `[[shared_constant]]` entries place the other values after the tables:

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
| `g_VertexIndexOffset` | `int` | 308 | single value |
| `g_VertexIndexMin` | `uint` | 312 | single value |
| `g_VertexIndexMax` | `uint` | 316 | single value |
| `g_TextureFetchConstants` | `uint4` | 320 | 24 |
| `g_PointSize` | `uint` | 704 | single value |
| `g_PointSizeMin` | `uint` | 708 | single value |
| `g_PointSizeMax` | `uint` | 712 | single value |
| `g_ExactTextureIndexes` | `uint4` | 720 | 12 |
| `g_VertexElements` | `uint4` | 912 | 16 |

A table in the file replaces the whole reference table. The reference header reads `g_BooleansArray`, `g_AlphaTestReference` and `g_AlphaTestFunction`. A vertex shader with `half_pixel_offset` reads `g_HalfPixelOffset`, and a vertex shader that uses r0, fetches a vertex or runs with `trim_output = false` reads the three [vertex index](#vertex-index) values. Every vertex shader reads `g_PointSize`, and one that writes a point size reads `g_PointSizeMin` and `g_PointSizeMax`. See [Point Size](#point-size). A shader with a texture instruction that [reads a fetch constant](#fetch-constant-reads) reads `g_TextureFetchConstants`, which holds the six words of each texture fetch constant in register order, words 6n to 6n + 5 for fetch constant n. The host copies them from the fetch constant registers of the draw. A shader with an [exact slot](#accuracy) reads `g_ExactTextureIndexes`, and one that [reads a vertex buffer](#vertex-buffer-reads) reads `g_VertexElements`. The command refuses a shader that reads a value the table lacks.

The command refuses a table with an entry that

- has a name that is not an HLSL identifier, or a name another entry has
- starts at an offset that is not a multiple of 4
- is a single value that crosses a 16 byte row
- is an array at an offset that is not a multiple of 16
- starts inside the descriptor tables, below four times `descriptor_table_bytes`
- overlaps another entry
- has the name of a value the emitted code reads, listed in the reference table above, with another type

The message gives the name of the entry.

The command writes two files from the table, one for the shaders and one for the host code:

- `shared_constants.hlsli`, which the arithmetic file of the reference header includes. `shadergen hlsl` writes it beside the reference header, and `shadergen build` serves it to DXC. On Vulkan it reads each value from the address in `g_PushConstants`. On Direct3D 12 it defines `REX_SHARED_CONSTANT_MEMBERS`, the members that each shader places in its shared constant buffer. A shader reads row `i` of an array as `name[i]` on Direct3D 12 and as `name(i)` on Vulkan. A layout expression that reads an array for both targets needs a macro from a project header. When the table holds `g_TextureFetchConstants`, it defines `REX_TEXTURE_FETCH_WORD(slot, word)` on both targets, which reads one word of a texture fetch constant.
- `shared_constants.h`, which `shadergen build` writes to its output folder. It declares the struct `rex::shader::SharedConstants` with each value at its offset, checked with `static_assert`, and a constant `k<Usage><Index>Location` with the location of each entry of the [`[[vertex_input]]`](#vertex-inputs) table, such as `kPosition0Location`, and the constants of its [host format](#host-attributes). When the table holds `g_TextureFetchConstants`, it declares `kTextureViews`, the [host view of each texture format](host-textures.md#view-formats). A project includes it by its path from the project folder, such as `generated/shaders/shared_constants.h`.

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

The compare reads the alpha and the reference as the console does. Denormals keep their values, +0 equals -0, and a NaN passes only functions 5 and 7. When both values are negative and differ, the console reads the alpha as less than the reference whichever is lower, so function 1 passes an alpha of -0.498 against a reference of -0.5. A host with the alpha test off writes 7. A host that leaves the shared block at zero gets every pixel of these shaders discarded.

### Shaders Without the Alpha Test

A pixel shader with the alpha test can discard a pixel, and the compiled shader keeps that instruction when the host writes 7. A GPU can reject hidden pixels earlier for a shader that never discards. With `alpha_test_variants`, a host selects a shader without the alpha test for the draws that have the test off:

```toml
alpha_test_variants = true
```

[`shadergen build`](cli.md#shadergen-build) then compiles each pixel shader with the alpha test twice, and the [shader cache](cli.md#shader-cache) holds both objects. The second object is the one that a layout with `alpha_test = false` gives, and it reads neither `g_AlphaTestFunction` nor `g_AlphaTestReference`. Vertex shaders and pixel shaders that do not write the first color output keep one object. The second objects make the cache larger, and a host that loads a target holds both objects in memory.

The two objects of a shader come from one HLSL file. The file leaves out the call of `rexAlphaTest` when the macro `REX_NO_ALPHA_TEST` is defined. A layout with `alpha_test_variants = true` and `alpha_test = false` is an error.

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

The y axis of clip space points up on Direct3D 12 and down on Vulkan. `-fvk-invert-y` negates the y position of a vertex shader for Vulkan. A host that leaves it out sets a viewport with a negative height.

The command fixes only these arguments. They are `-E main`, the profile with `-T`, one `-I` for each include directory, `-spirv` for the SPIR-V target, `-D REX_NO_ALPHA_TEST` for an object [without the alpha test](#shaders-without-the-alpha-test), and the output arguments `-Fo` and `-MF` that [`shadergen build`](cli.md#shadergen-build) documents. Everything else comes from the lists, in the order of the file.

## Vertex Inputs

A compiled vertex shader names its vertex elements by usage and usage index. The layout states for each pair the format the title declares and the location of the host attribute. The table is for the whole title, and a [per shader override](#per-shader-override) changes it for one shader.

```toml
[[vertex_input]]
usage = "Position"
index = 0
format = "32_32_32_FLOAT"
swizzle = "xyz1"
location = 0

[[vertex_input]]
usage = "TexCoord"
index = 0
format = "16_16"
signed = true
swizzle = "xy01"
location = 7
```

| Key | Default | Meaning |
|---|---|---|
| `usage` | required | `Position`, `BlendWeight`, `BlendIndices`, `Normal`, `PointSize`, `Color`, `TexCoord`, `Tangent`, `Binormal`, `TessFactor` and the other names the shader container uses, ignoring case. |
| `index` | `0` | The usage index. |
| `format` | `32_32_32_32_FLOAT` | The Xenos vertex format of the element, without the `k_` prefix, such as `16_16`, `8_8_8_8` or `32_32_FLOAT`. An unknown name is an error that lists the names. |
| `signed` | `false` | The element is signed. |
| `integer` | `false` | The element is an integer. A format that is not floating point is otherwise a normalized fraction. |
| `swizzle` | `xyzw` | Four selectors from `x`, `y`, `z`, `w`, `0` and `1` that pick what the shader reads for each component, for a fetch that holds format 0 and takes its format from this entry. |
| `endian` | `8in32` | The byte order of the element, `8in32` or `8in16`. |
| `location` | `0` | The input location of the host attribute, and the row of the input in `g_VertexElements` for a [vertex buffer read](#vertex-buffer-reads). Each entry of the table has a location of its own. |
| `wrapper` | empty | An expression that turns the converted element, a `float4`, into the value the shader reads. `{value}` is the converted element and `{index}` the usage index. |

A table in the file replaces the whole reference table. The reference table gives every entry the format `32_32_32_32_FLOAT` and a location of its own, and `shadergen layout` writes it as comment lines. A shader that fetches an element the table lacks is refused.

### Host Attributes

The host swaps each vertex buffer by 32 bit word and binds each element with the host format of the same bit layout, in memory order after that swap. The host does not reorder components, and the shader does every reorder and every conversion to float. The number class of the element picks the host format:

| Element | HLSL input type | Host format type | Conversion in the shader |
|---|---|---|---|
| 32 bit floating point | `float` | `FLOAT` | none |
| 16 bit floating point | `uint` | `UINT` | to float with the console's range |
| Unsigned normalized | `uint` | `UINT` | to a fraction by the console rule |
| Signed normalized | `int` | `SINT` | to a fraction by the console rule |
| Unsigned integer | `uint` | `UINT` | to float |
| Signed integer | `int` | `SINT` | to float |
| `10_11_11`, `11_11_10`, signed `2_10_10_10` | `uint` | `R32_UINT` | unpacked, then by the class of its components |

That swap gives the bytes the console reads for a fetch constant with the endian 8in32, and for 8in16 with the exchange of selectors below. For the endian none or 16in32, byte i of each dword comes from memory byte i xor k, with k 0 for none and 2 for 16in32, and the host converts such a buffer to the 8in32 order before it binds it, for example with `rex::xenos::CopySwapBlock`. The console reads a buffer in the endian of its first fetch since the last vertex cache invalidate, so the host converts it by that endian.

A fetch past the size in its fetch constant reads the last dword of the buffer, or 0 when bit 26 of the second fetch constant dword is set. The host binds each buffer with the values the console reads past its end. A fetch constant with bit 30 set reads memory with no check, which no host attribute can follow, and the host refuses the draw.

`shared_constants.h` gives the host format of each entry of the `[[vertex_input]]` table as `k<Usage><Index>DXGIFormat` and `k<Usage><Index>VulkanFormat`, the `DXGI_FORMAT` and `VkFormat` values, beside its location. An input of a [per shader override](#per-shader-override) gets no constant, and the host takes its format from the override.

The HLSL input has one component for each component of the format. A fraction divides the value by the largest value of its bits and cuts toward zero, and a value at or past the largest value gives 1 with its sign. A 16 bit float reads exponent 31 as a finite number, as the console does. For `10_11_11` and `11_11_10` the console gives w the value of x, and so does a fetch that names its format. A fetch with format 0 gets w from the swizzle of its entry, so `xyzx` gives the console value. A 32 bit integer read as a fraction or a float loses its low bits as on the console. A fetch with an exponent adjust adds it to the exponent of a 32 bit or 16 bit float and multiplies any other value by 2 to that power.

The swizzle of a fetch with format 0 picks the components last. With `8in16` the selectors `x` and `y` trade places, and so do `z` and `w`, before the swizzle applies. The console Direct3D applies the same rule to an `8in16` element when it binds a vertex declaration. The layout states one format for each input of a shader. A fetch that a vertex declaration binds to another format, sign or integer flag than its input is refused. A fetch that names its format takes no selector from its entry, and the command refuses it when the swizzle of its entry reorders the components.

The command refuses an entry with

- the usage and index of another entry of the same table, or of the same override
- the location of another entry of the title table
- a floating point format marked `signed` or `integer`
- the endian `8in16` on a format whose components are not 16 bit
- a swizzle that selects a component the format lacks, after the byte order

### Vertex Index

A vertex shader starts with the console vertex index in r0.x. The shader adds `g_VertexIndexOffset` to `SV_VertexID`, keeps the low 24 bits and limits the result to the range from `g_VertexIndexMin` to `g_VertexIndexMax`, as the console does. The three values are [shared constants](#shared-constants). The host sets the three values from the index offset and the index limits of the draw, and draws with a base vertex of 0 and a first vertex of 0. A host that leaves the shared block at zero gives every vertex the index 0.

A vertex fetch at r0.x reads the host attribute of the vertex the host draws. The host starts each vertex buffer at the element of the index offset, and the fetch reads the element the console reads at r0.x. The limits are not applied to the attributes. A fetch at another index reads the vertex buffer in the shader.

### Vertex Buffer Reads

A shader can compute the index of a vertex fetch, for example to draw one element of a buffer as the four vertices of a quad. A host attribute holds only the element of the vertex the host draws. These fetches read the vertex buffer in the shader instead:

- a fetch whose index is a register other than r0.x or a component other than x
- a fetch that follows a write to r0.x in the program, on any branch
- a fetch in a loop that writes r0.x

A mini fetch reads in the same way as its full fetch. The other fetches of the shader read host attributes. Both take the format and the conversion of the element from its `[[vertex_input]]` entry. An input that only vertex buffer reads use has no host attribute.

`vertex_buffer_inputs` in the [shader cache](cli.md#shader-cache) entry of a shader lists the inputs it reads this way, with bit n set for the input at location n. For each of them the host sets the row of `g_VertexElements` with the number of that location:

| Component | Direct3D 12 | Vulkan |
|---|---|---|
| `x` | The index of a raw buffer view | The low 32 bits of the address of vertex 0 |
| `y` | The offset of vertex 0 from the start of the view in bytes, a multiple of 4 | The high 32 bits of the address of vertex 0 |
| `z` | The second dword of the vertex fetch constant | The same |
| `w` | The stride in dwords in bits 0 to 15, and the offset of the element in its vertex in dwords in bits 16 to 31 | The same |

Vertex 0 is the element at the address in the fetch constant. The host does not add the index offset of the draw to it, as r0.x includes the offset. The buffer holds the same bytes as for a [host attribute](#host-attributes), swapped by 32 bit word.

On Direct3D 12 the views are in the heap `g_VertexBufferDescriptorHeap` at `t0, space9`. Direct3D 12 places the start of a raw view at a multiple of 16 bytes, and `y` holds the rest of the offset. On Vulkan the buffer has the usage `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.

The index is rounded down, and a negative index reads vertex 0. The shader compares each dword it reads with the size in `z`. A read past the size gives the last dword of the buffer, or 0 when bit 26 of `z` is set or the size is 0. The host refuses a draw with bit 30 of `z` set, as for a host attribute.

### Per Shader Override

A shader that declares an element differently from the rest of the title takes an override keyed by its hash or its [name](#shader-names). The override wins for that shader only, and the title table answers for every element the override does not list.

```toml
[[vertex_input_override]]
shader = "0x00112233AABBCCDD"

[[vertex_input_override.input]]
usage = "Position"
format = "16_16_16_16"
signed = true
location = 4
```

`shader` is the hash that `shadergen info` prints, in hexadecimal, or a [shader name](#shader-names).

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

### Point Size

Every vertex shader has a point size as an output after the interpolators. It is the builtin `PointSize` on Vulkan and the output `PSIZE` on Direct3D 12, in pixels. The host copies three values from the registers of the draw, each in 1/8 pixel:

| Value | Register field |
|---|---|
| `g_PointSize` | The width of `PA_SU_POINT_SIZE`. A shader that writes no point size gives this size with no limits. |
| `g_PointSizeMin` | The minimum of `PA_SU_POINT_MINMAX`. |
| `g_PointSizeMax` | The maximum of `PA_SU_POINT_MINMAX`. |

A size the shader writes is limited to the range from `g_PointSizeMin` to `g_PointSizeMax`. Direct3D 12 draws every point as one pixel, and the host expands the points of a draw that needs a larger size.

## Look Rules

A project changes how its shaders look by naming a function in its own HLSL header and telling the layout where to call it. The rules are keys of the layout file. The tool loads no code of the project.

### Compare Fetch

A shader that tests a depth map compares the fetched depth with a reference depth, and the result is 0 or 1 for each sample. A project that wants a filtered result calls its own function with the coordinate of the fetch instead. A `[[compare_fetch]]` rule does that for the 2D fetches that write one register in the shaders the rule lists:

```toml
[[compare_fetch]]
shaders = ["0x00112233AABBCCDD"]
register = 1
function = "shadowCompare({texture}, {uv}, {ref})"
```

| Key | Default | Meaning |
|---|---|---|
| `shaders` | required | The shaders the rule applies to. Each is a hash in hexadecimal as `shadergen info` prints it, with or without `0x`, or a [shader name](#shader-names). |
| `register` | required | The index of the temporary register the texture fetch writes, as `shadergen disasm` prints it, such as 1 for `r1`. |
| `function` | required | The expression of one compare, with a float result. `{texture}` is the index of the fetched view in `g_Texture2DDescriptorHeap`, or in `g_ExactTexture2DDescriptorHeap` for an [exact slot](host-textures.md#exact-slots), `{uv}` the coordinate of the fetch as a `float2`, `{ref}` the component of the other operand, and `{center}` the mean coordinate of the taps, as a `float2`. |
| `allow_unused` | `false` | Accepts a run in which the rule rewrites nothing. |

Two rules for the same register that list the same shader are an error.

The back end follows the fetches and the compares of one listed shader in program order:

- A 2D fetch stores its coordinate when it writes the register of the rule, is not predicated, has a zero offset and a normalized coordinate, and stores the x component of the result in that register. The component of the register now holds a tap.
- A fetch stores the condition it ran under, which is none for an unconditional exec block, or the bool constant and its polarity for a conditional one. A fetch in a block under the predicate stores no tap, because the predicate changes while the shader runs.
- Any other write to a component of that register forgets the tap. A label, a jump, a loop start and a loop end forget every tap, because the tap is not stored on every path that reaches the compare.
- A compare uses a tap when the tap has no condition, or when the block of the compare has the same bool constant and polarity as the block of the fetch. Otherwise the compare is emitted as it is, and the tap stays for a later block.
- A vector greater-than or greater-or-equal compare whose first operand is a register that holds a tap in every component the result needs is emitted for each of those components as a call of the function. The result register must differ from both operand registers, and the first operand has no negation or absolute value.
- Any other compare is emitted as it is, and so is a fetch that a tap does not cover.
- `{center}` is the mean over all taps of the same texture that come before the compare, from every rule that lists the shader. A tap counts when it has no condition or the condition of the compare. A label, a jump, a loop start and a loop end start a new mean.

One rule stores at most eight fetches in one shader, and the saved coordinates live in an array of eight `float2` values in the shader. A shader with a ninth fetch for one rule fails the run. See [Rule Checks](#rule-checks).

A compare of one tap in the fifth sample reads:

```hlsl
compareUV0[4] = r0.xy;
r1.x = tfetch2D(ShadowMap_Texture2DDescriptorIndex, ShadowMap_SamplerDescriptorIndex, r0.xy).x;
...
v = float4(shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[4], r3.x), 0.0, 0.0, 0.0);
```

The coordinate is saved before the fetch, because the shader can write the fetched value over the register that held the coordinate.

### Literal Rules

A shader keeps constants in its own literal table, and a look change sometimes needs one of them to depend on a value of the project. A `[[literal_rule]]` replaces literals with an expression in the shaders the rule lists:

```toml
[[literal_rule]]
shaders = ["0x00112233AABBCCDD"]
literals = ["c7.x", "c8.zw"]
expression = "({value} * g_ShadowScale)"
```

| Key | Default | Meaning |
|---|---|---|
| `shaders` | required | The shaders the rule applies to, as for `[[compare_fetch]]`. |
| `literals` | required | The literals the rule replaces. Each is a float constant register from `c0` to `c255` with one or more of its components, such as `"c7.x"` or `"c7.xyz"`. |
| `expression` | required | The HLSL expression that takes the place of each component. `{value}` is the literal as an exact float, written `asfloat(0x...u)`. |
| `allow_unused` | `false` | Accepts a run in which the rule rewrites nothing. |

A component that one rule lists twice is an error, and so are two rules with the same component for the same shader.

The rewrite applies to the literal wherever the shader reads it, with the negation or absolute value of the operand kept outside the expression. A shader that reads the same component many times counts one rewrite. A literal table entry with a rewritten component is declared as a `float4` of expressions:

```hlsl
float4 c7 = float4((asfloat(0x3A800000u) * g_ShadowScale), asfloat(0x3F004000u), asfloat(0x3F000000u), asfloat(0x40000000u));
```

### Shadow Filtering Example

A project changes the shadow look of its pixel shaders in two steps. It filters each depth compare in its own function, and it scales the sample spread that the shader keeps in a literal. The rules together read like this.

```toml
[[compare_fetch]]
shaders = ["0x00112233AABBCCDD", "0x8899AABBCCDDEEFF"]
register = 1
function = "shadowCompare({texture}, {uv}, {ref})"

[[literal_rule]]
shaders = ["0x00112233AABBCCDD", "0x8899AABBCCDDEEFF"]
literals = ["c7.x"]
expression = "({value} * g_ShadowScale)"
```

To write the rules, run `shadergen info` and `shadergen disasm` on the shaders. The listing of each shadow shader gives its hash and the literal `0.0009765625 (0x3A800000)` as the first float of register 7, and the disassembly shows the fetch from the shadow map that writes `r1`. The header of the project defines `shadowCompare` and `g_ShadowScale`.

A run then prints one line for each rule:

```
summary:
  shaders read: 120
  repeated shaders: 0
  shaders written: 120
  shaders refused: 0
  rule [[compare_fetch]] number 1 (register r1): 2 shaders, 8 rewrites
  rule [[literal_rule]] number 1 (c7.x): 2 shaders, 2 rewrites
```

### Rule Checks

The command checks every rule to catch a wrong hash or register:

- A key the layout does not have, a placeholder an expression does not take and a brace that never closes are errors. The message names the key, the position of the rule in the file and the set that is allowed.
- In a run over a folder or a file with several shaders, a rule that lists a hash that no file of the run holds is an error, unless the rule sets `allow_unused`. The message gives the position of the rule and the hash.
- A rule that lists a shader of the run and rewrites nothing in it is an error, unless the rule sets `allow_unused`. A listed shader that is refused gives only the warning of the refusal.
- A literal rule that rewrites nothing for one of its components in a listed shader is an error that names the component, unless the rule sets `allow_unused`.
- In a run over a folder or a file with several shaders, a rule that matched nothing in the whole run is marked `unused` in the summary, and the command exits with an error. A rule that is meant to match nothing in some runs sets `allow_unused = true`.
- A compare rule that meets more than eight fetches in one shader is an error, with or without `allow_unused`.
- A `[[texture_class]]` that no fetch of the run can use is unused. It is an error when it lists a shader that fetches no 2D texture from its slots. A fetch that has no function for the class or is past the limit counts as a use.
- A `[[vertex_input_override]]` that lists an input its shader never fetches is an error. In a run over a folder or a file with several shaders, so is one whose hash no file holds.
- In a run over a folder or a file with several shaders, an entry of a `[[vertex_input]]` table in the layout file that no shader of the run fetches is an error.
- The summary prints one line for each rule with the number of shaders it applied to and the number of rewrites it made, as in the example above.

The command prints one `error:` line for each problem and then fails, and a run with a refused shader prints the rule errors too. `shadergen hlsl` writes each HLSL file as it translates the shader. `shadergen build` and codegen write the cache files only when every check passes and every translated shader compiles.

The hashes and registers a rule needs come from `shadergen info` and `shadergen disasm`. `info` prints the hash of every shader and each float literal with its value and its 32 bit pattern in hexadecimal, four floats to a register in the order x, y, z, w from the first register of the entry.

## Texture Classes

Texture classes apply to [exact slots](#accuracy) alone. A fetch from such a slot reads its format, filters and clamp modes from the fetch constant while the shader runs. A `[[texture_class]]` table adds a function for one set of these properties to the shaders. A texture with the properties is fetched with that function, which takes fewer instructions. Every other texture uses the general function. The results are the same bit for bit.

```toml
texture_class_limit = 4

[[texture_class]]
words = [0x0, 0x6, 0x0, 0x00A80D10, 0x0, 0x200]
slots = [0, 3]
```

| Key | Default | Meaning |
|---|---|---|
| `words` | required | The six words of a fetch constant with the class bits alone. Every other bit is 0. |
| `shaders` | every shader | The shaders the class applies to, as for `[[compare_fetch]]`. |
| `slots` | every fetch constant | The fetch constants the class applies to, from 0 to 31. |
| `allow_unused` | `false` | Accepts a run in which no shader fetches a 2D texture from a slot of the class. |

To get the words of a class, read the fetch constant of a texture in the running title and combine each word with its class bits:

| Word | Class bits |
|---|---|
| 0 | `0x0007FFFC` |
| 1 | `0x0000043F` |
| 2 | `0x00000000` |
| 3 | `0x8FF81FFF` |
| 4 | `0x00000C03` |
| 5 | `0x000007F8` |

Every other bit, such as the ones of the addresses, the pitch, the size, the exponent bias, the LOD bias, the mip limits, the gradient bias and the border color, is not part of a class. A word with such a bit is an error, and so are two tables with the same words that share a shader and a slot.

A class has a function for a 2D fetch when all of these hold:

- the format is `8_8_8_8`
- the texture has no layers
- the magnification and the minification filter are linear
- the anisotropy filter is off

The filters come from the instruction when it sets them, and from the class otherwise. A fetch without a function for the class uses the general function, and the summary of the run counts it. Fetches that a [compare rule](#compare-fetch) replaces use no class.

A shader compares the classes of a fetch constant in the order of the file. Each class makes the shader larger and its compile longer. `texture_class_limit` is the highest number of classes with a function that one fetch constant of one shader compares. The summary counts the fetches past the limit.

## Names the Header Provides

The reference header has these files:

| File | Content |
|---|---|
| `rexglue_shader_arithmetic.hlsli` | The constants, the alpha test and the arithmetic functions |
| `rexglue_shader_texture.hlsli` | The descriptor heaps and the texture functions of fast and fetch constant slots, and the functions that read no texture |
| `rexglue_shader_exact_texture.hlsli` | The descriptor heaps and the texture functions of exact slots |
| `rexglue_shader.hlsli` | Includes the others |

With the default `header`, a shader includes only the files it needs. A project header can include the arithmetic file and define the names of the texture files itself.

The emitted files rely on these names of the arithmetic file:

- `REX_FLT_MAX`.
- For Vulkan, `g_PushConstants` with one 64 bit address member for each push member, declared before the header includes `shared_constants.hlsli`.
- The values of the [shared constants](#shared-constants), through `shared_constants.hlsli`. A project header that replaces the arithmetic file includes `shared_constants.hlsli` itself.
- `g_Booleans(word)` and the macro named by `bool_macro`, `BOOL_BIT` in the reference header.
- `rexAlphaTest(alpha)`, which runs the [alpha test](#alpha-test).
- `rexAddress`, which limits a rounded value to -256 to 256 and turns it into the address register.
- `rexPointSizeEighths`, which takes the bits of a [point size](#point-size) and its two limits and returns the size in 1/8 pixel.
- `cube`, which returns the console result, the two face coordinates, twice the major axis and the face index. The emitted shaders call the form `cube(value, negated, compare, twice)`, which picks the face from `compare`, the components after the flush. It takes the coordinates from `value` and `negated`, the components with the opposite sign, and twice the major axis from `twice`.
- The arithmetic functions the emitted shaders call:
  - `rexRcp`, `rexRsq`, `rexLog` and `rexExp`, which limit an infinite result to the largest finite float of its sign
  - `rexRcpf` and `rexRsqf`, which return zero for an infinite result
  - `rexAddBits`, `rexMulBits`, `rexMadBits`, `rexFrcBits`, `rexDot2Bits`, `rexDot3Bits` and `rexDot4Bits`, which take and return the bits of floats as `uint`
  - `rexFloat16DecodeBits`, which turns the bits of a 16 bit float into the bits of a 32 bit float as the console does
  - `rexFlushBits` and `rexFlush`, which turn a denormal into a zero of the same sign as the console does before a compare
  - `rexSaturateBits` and `rexSaturate`, which limit a result to the range from 0 to 1
  - `rexRcpBits`, `rexRsqBits`, `rexSqrtBits`, `rexLogBits` and `rexExpBits`, which take the bits of the operand and of the host result and return the bits of the console result
  - `rexLimitInfinityBits`, `rexLimitNegativeInfinityBits` and `rexZeroInfinityBits`, which replace an infinity for the `c` and `f` forms of `rcp`, `rsq` and `log`

A shader with texture instructions relies on these names too:

- `REX_TEXTURE_FETCH(slot)`, which loads the six words of a texture fetch constant.
- `tfetch1D`, `tfetch2D`, `tfetch3D` and `tfetchCube` for fast slots, and the same names with `Bias`, `Level` and `Grad` at the end. They take the texture index, the sampler index, the normalized coordinate and, for the longer names, the LOD bias, the level or the gradients. The 3D functions take the fetch constant before the coordinate.
- `tfetch1DFetchConstant`, `tfetch2DFetchConstant`, `tfetch3DFetchConstant` and `tfetchCubeFetchConstant` for fetch constant slots, which take the texture index, the sampler index, the fetch constant, the coordinate and the fields of the instruction.
- `tfetch1DExact`, `tfetch2DExact`, `tfetch3DExact` and `tfetchCubeExact` for exact slots, which take the arguments of the functions for fetch constant slots.
- `getWeights1D`, `getWeights2D`, `getWeights3D` and `getWeightsCube`, which take the same arguments without the two indexes.
- `rexGetHostCoordinate1D`, `rexGetHostCoordinate2D`, `rexGetHostCoordinate3D` and `rexGetHostCoordinateCube`, which return the normalized coordinate of a fast fetch with a texel offset or an unnormalized coordinate.
- `getCompTexLOD1D`, `getCompTexLOD2D`, `getCompTexLOD3D` and `getCompTexLODCube` for fast and fetch constant slots, and the same names with `Exact` at the end for exact slots.
- `rexGetHostWeightsCoordinate1D`, `rexGetHostWeightsCoordinate2D`, `rexGetHostWeightsCoordinate3D` and `rexGetHostWeightsCoordinateCube`, which return the coordinate that `getWeights` takes for a fetch constant slot.
- `getGradients`.
- The type `rexGradients`, which holds the gradients for a [texture LOD](#texture-lod), and the functions `rexGetQuadGradients`, `rexGetHostGradients`, `rexGetHostCubeGradients`, `rexGetHostCubeRegisterGradients`, `rexGetHostTexelGradients1D`, `rexGetHostTexelGradients2D`, `rexGetHostTexelGradients3D`, `rexScaleHostGradients`, `rexMakeGradients` and `rexMakeTexelGradients`, which return one.

A header that defines the macro `REX_TEXTURE_CLASSES` and the function `rexFetchAnyClass`, as the reference header does, turns the [texture classes](#texture-classes) on. With a header without the macro every 2D fetch from an exact slot calls `tfetch2DExact`.

The 3D functions read stacked and 3D textures. When the instruction and the fetch constant have different dimensions, a fetch from an exact or a fetch constant slot returns 0, and a fetch from a fast slot reads the view for the dimension of the instruction. [Host Textures](host-textures.md) documents the views and the samplers they read.

A shader of a project can call the texture functions. The texture index must be the same for every vertex or pixel of a draw.

### Fetch Constant Reads

Every texture instruction of an exact or a fetch constant slot reads the fetch constant of the slot, and so does `getCompTexLOD`. A fetch from a fast slot reads it in these cases:

- a 3D instruction, whose fetch constant selects between the 3D and the stacked view
- a coordinate with a texel offset
- an unnormalized coordinate
- a cube instruction with `UseRegisterGradients`

A layout without `g_TextureFetchConstants` works for shaders without such an instruction.

## Arithmetic

The [`vertex_math` and `pixel_math`](#accuracy) keys select the arithmetic of each stage. With `"exact"`, a shader computes as the console does:

- Sums, products, dot products, `frc`, `dst` and the set predicate operations give the result of the console bit for bit.
- A product with a factor of zero is zero, for an infinity and a NaN too.
- Compares, `max`, `min` and `max4` read a denormal operand as zero. `max4` with a NaN operand selects the component that the console selects.
- Absolute value and negation of an operand change its sign bit alone.
- A saturated NaN stays a NaN.
- `rcp`, `rsq`, `sqrt`, `log` and `exp` give the result of the console for zeros, infinities, NaNs and powers of two. Other results come from the host and can differ in the last bits.

With `"fast"`, a shader computes with the float operations of the host. Its results differ from the console in these cases:

- The rounding and the treatment of denormals are the ones of the host.
- The product of zero and an infinity or a NaN is a NaN in a vertex shader. The compiler assumes that the operands of a pixel shader are finite, and the product can have another value there.
- `rcp`, `rsq`, `log` and `exp` limit an infinite result to the largest finite float of its sign. A shader that normalizes a zero vector gets a zero vector.
- `max` and `min` with one NaN operand return the other operand.

An infinity or a NaN from a constant, a vertex or a texture can spread through the products of a fast shader. Select `"exact"` for the stage of such a shader.

Two vertex shaders that compute the position in the same steps give the same position, which a second pass over a surface needs for its depth test. The position of a vertex shader that reads a texture for it can differ between shaders.

The following rules apply with both values:

- A scalar operation under a predicate that fails writes the previous scalar, and a saturated scalar operation writes the saturated value to it.
- `mulsc`, `addsc` and `subsc` read the register for both operands when the constant and the register use the same component.

## Control Flow

The back end emits `if`, `else` and `for` when the jumps and loops of a shader nest, as with forward jumps over a then block, a then block that ends in a jump over an else block, and loop starts paired with loop ends. A shader with any other shape, such as a jump backwards, runs in a `while` loop over a `switch` on a program counter, with the same results.

A kill instruction discards the pixel. On Direct3D 12 the shader discards at the kill, and the pixel keeps running for the derivatives of its neighbors. On Vulkan the shader marks the pixel and discards it at the end, for the same reason. A kill has no effect on a pixel whose color an earlier control flow instruction wrote in full, when the shader has no other output and no later color write. A kill in a vertex shader does nothing.

The console decides a conditional exec block, jump or loop exit once for a group of 64 vertices. A block runs when the condition holds for any vertex of the group, and a jump or loop exit is taken when it holds for every vertex. The emitted vertex shader decides for each vertex alone. The results differ when the vertices of a group disagree and the instructions of the block have no predicate of their own.

A loop runs the count held in the low byte of its loop constant. The second byte is the start address and the third the step, and a read of the loop address inside the loop gets the start plus the step times the iteration.

## Texture LOD

A fetch from an [exact slot](#accuracy) computes its LOD in the steps of the console. For the other slots the host computes the LOD of the gradients. The LOD is the sum of the parts that the instruction selects:

| Part | Used by |
|---|---|
| The LOD of the coordinate gradients between neighboring pixels | A pixel shader fetch with `UseComputedLOD` and without `UseRegisterGradients` |
| The LOD of the gradient registers | A fetch with `UseComputedLOD` and `UseRegisterGradients` |
| The LOD register | A fetch with `UseRegisterLOD` |
| The LOD bias of the instruction | Every fetch |
| The LOD bias of the fetch constant | Every fetch. The [sampler](host-textures.md#samplers-of-fast-and-fetch-constant-slots) of a fast slot holds it. |

The mip level limits of the fetch constant and the level count of the host view then limit the LOD. For an exact slot, each filter and the anisotropy come from the instruction when it sets them, and from the fetch constant otherwise. For the other slots they come from the [sampler](host-textures.md#samplers-of-fast-and-fetch-constant-slots).

- `setTexLOD` writes the LOD register, and `setGradientH` and `setGradientV` write the gradient registers. Each register keeps its value until the end of the vertex or pixel. The LOD register starts at 0 and the gradient registers at 131008.
- A vertex shader has no neighboring pixels. The gradients of its fetches with `UseComputedLOD` are 0 unless the instruction uses the gradient registers.
- A pixel shader computes the gradients before the predicate test of the fetch. A cube fetch from a fast slot reads the texture before the test, even for a pixel whose predicate fails. In a block under a predicate, or in a loop or jump that differs between neighboring pixels, a neighbor can hold another coordinate and the LOD is undefined.

## Host Requirements

On Vulkan the shaders read the stage constants and the shared block through the 64 bit addresses in `g_PushConstants`, and index the descriptor heaps with indexes from the shared block. The device needs the buffer device address, descriptor indexing and 64 bit shader integer (`shaderInt64`) features, with runtime descriptor arrays. On Direct3D 12 the shaders index the descriptor heaps as unbounded tables. [Host Textures](host-textures.md) lists the heaps of fast and exact slots with their sets and spaces, and [Vertex Buffer Reads](#vertex-buffer-reads) has the heap of the vertex buffers.

## What the Back End Does Not Translate

The command refuses a shader that uses

- memory export, call or return
- dynamic register indexing
- `getBCF`, `getGradients` in a vertex shader, or `getCompTexLOD` without `UseComputedLOD`
- a texture fetch from a fetch constant past the end of the descriptor tables, 16 and above with the default `descriptor_table_bytes`
- a texture instruction that [reads a fetch constant](#fetch-constant-reads) when the table has no `g_TextureFetchConstants` entry, or a fetch constant past its rows
- a filter or an anisotropy that an instruction sets for a [fast or fetch constant slot](host-textures.md#samplers-of-fast-and-fetch-constant-slots)
- `getCompTexLOD` from a fast or a fetch constant slot in a vertex shader or with `UseRegisterGradients`
- a texture fetch from an exact slot when the table has no `g_ExactTextureIndexes` entry, or from a fetch constant past its rows
- a loop constant with no literal and no `loop_constant_expression`
- a write to the edge flag or kill vertex export
- a mini vertex fetch that reads outside the dwords its full fetch reads
- a vertex fetch the [host attributes](#host-attributes) rules refuse, or a vertex fetch with no vertex element in the container
- a [vertex buffer read](#vertex-buffer-reads) when the table has no `g_VertexElements` entry, or of an input whose location is past its rows or above 31
- a vertex element or interpolator with a usage the container does not name
- an ALU operand from a fetch constant
- two constants the shader uses that overlap without one holding the other
- a relative constant read in a pixel shader that the [constant blocks](#keys) do not allow

The command prints a warning that names the feature, and goes on without the shader.

The emitted shaders have no path for draw state the console applies outside the shader. The host refuses a draw that uses one of these:

- a position format other than the viewport transform, such as `1 / w` or a position divided by w before the export
- user clip planes
- the point and line parameters of the pixel parameter register, or its z and w, which hold two vertex weights of a triangle on the console and 0 in the emitted shader
- the vertex serial number in r2, which the `gen_index_vtx` field of `SQ_PROGRAM_CNTL` turns on
- flat shading and alpha to mask
