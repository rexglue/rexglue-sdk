# Shader Binding Layout

A shader reads constants, vertices and textures that your renderer provides. The shader binding layout defines the place of each of these inputs in the shaders that [`shadergen`](cli.md#shadergen-build) translates. It selects the accuracy of the shaders and can replace parts of their code with functions of your project.

This page is the reference for a project that has its own renderer. See [Shaders](../shaders/index.md) for the steps to translate shaders and load them.

Without a layout file, `shadergen` uses the reference layout. A program with the [XD3D renderer](../devices/xd3d.md) uses the layout of this renderer instead. See the key [`base`](#keys). The reference layout puts the inputs in these places:

| Input | Direct3D 12 | Vulkan | Metal | Details |
|---|---|---|---|---|
| Float constants of the vertex shader | Constant buffer at `b0, space4` | Address in `VertexShaderConstants`, bytes 0 to 7 of the push constants | Address in bytes 0 to 7 of buffer 0 | [Float Constants](#constants-of-each-stage) |
| Float constants of the pixel shader | Constant buffer at `b1, space4` | Address in `PixelShaderConstants`, bytes 8 to 15 of the push constants | Address in bytes 8 to 15 of buffer 0 | [Float Constants](#constants-of-each-stage) |
| Shared constants of both shaders | Constant buffer at `b2, space4` | Address in `SharedConstants`, bytes 16 to 23 of the push constants | Address in bytes 16 to 23 of buffer 0 | [Shared Constants](#shared-constants) |
| Vertex attributes | Semantic and index, such as `TEXCOORD0` | Input location | Attribute index | [Vertex Inputs](#vertex-inputs) |
| Vertex buffers that a shader reads itself | Descriptor heap at `t0, space9` | Address in the shared constants | Address in the shared constants | [Vertex Buffer Reads](#vertex-buffer-reads) |
| Textures and samplers | Descriptor heaps in spaces 0 to 8 | Descriptor sets 0 to 3 | Argument buffers at buffers 1 to 9 | [Host Textures](host-textures.md) |

The Metal column applies to the `metal` target. [Metal](#metal) describes everything that a Metal renderer provides.

## Creating a Layout File

Write the reference layout to a file and edit it:

```
rexglue shadergen layout --output shader_layout.toml
```

The file is in TOML format. It contains every key with its default and a short comment. Tables that are empty by default are examples in comments, and the reference `[[vertex_input]]` table is in comments too.

Every key is optional, and a missing key keeps its default. Delete the keys that you do not change. An unknown key is an error, and the message names it.

Pass the file to `shadergen` with `--layout`, or set the `layout` key in the [`[shaders]`](manifest.md#shaders) section of the project manifest.

## General Keys {#keys}

These keys are at the top level of the file:

| Key | Default | Meaning |
|---|---|---|
| `base` | `reference` | The layout that supplies the defaults of all other keys, which is `reference` or `xd3d`. The project build uses `xd3d` when the [module list](cmake.md#module-list) contains the [XD3D renderer](../devices/xd3d.md), and `reference` is then an error. The defaults on this page are those of `reference`. |
| `header` | `rexglue_shader.hlsli` | The HLSL header that the translated shaders include. The default is the reference header of the SDK. See [Shader Header](#names-the-header-provides) to use your own. |
| `trim_output` | `true` | Removes registers, components, constants and temporaries that nothing reads. The results are the same. Set it to `false` to see every instruction of the original shader in the HLSL. |
| `bool_macro` | `BOOL_BIT` | The macro that tests a bool constant by its index. Indexes 0 to 127 are the bools of the vertex shader, and 128 to 255 the bools of the pixel shader. |
| `loop_constant_expression` | empty | The `int4` expression for a loop constant that has no literal value in the shader. `{index}` stands for the register index. When the key is empty, `shadergen` refuses a shader that reads such a constant. |
| `alpha_test` | `true` | Adds the [alpha test](#alpha-test) to the end of each pixel shader that writes the first color output. |
| `alpha_test_variants` | `false` | Compiles each pixel shader that has the alpha test a second time without it. See [Shaders Without the Alpha Test](#shaders-without-the-alpha-test). |
| `half_pixel_offset` | `true` | Adds `g_HalfPixelOffset`, multiplied by w, to the x and y position at the end of each vertex shader. |
| `pixel_position_expression` | `float4((iPos.xy - 0.5) * float2(iFace ? 1.0 : -1.0, 1.0), 0.0, 0.0)` | The `float4` expression for the register that receives the pixel position. `iPos` is the position input and `iFace` the front face input. |
| `shared_push_member` | `SharedConstants` | The push constant member that holds the address of the shared constants on Vulkan. On Metal, it is the member of the [address buffer](#metal-addresses). |
| `shared_block_name` | `SharedConstants` | The name of the constant buffer with the shared constants on Direct3D 12. |
| `shared_cbuffer_register` | `b2, space4` | The register and space of that constant buffer on Direct3D 12. |
| `descriptor_table_bytes` | `64` | The size in bytes of one table of texture or sampler indexes in the [shared constants](#shared-constants). It is a multiple of 16 and at least 16. Each texture slot takes 4 bytes, so the default holds 16 slots. |
| `texture_class_limit` | `4` | The highest number of [texture classes](#texture-classes) that one texture slot of one shader uses. |
| `vertex_formats` | `[]` | The vertex formats that `rexDecodeVertexInput` converts. An empty list converts every format. See [Vertex Formats of the XD3D Layout](#vertex-formats-of-the-xd3d-layout). |

The keys `vertex_profile` and `pixel_profile` are in [Compiler Arguments](#compile). The `[metal]` table is in [Metal](#metal).

### Shader Names

`shadergen info` identifies each shader by a hash. You can give a shader a name in the `[shader_names]` table and use the name in place of the hash in every other table. A list can contain both:

```toml
[shader_names]
ground = "0x00112233AABBCCDD"

[[exact_texture]]
shaders = ["ground", "0x8899AABBCCDDEEFF"]
slots = [0, 3]
```

Quote a name that contains characters other than letters, digits, `_` and `-`. The following are errors:

- A name that can be read as a hexadecimal number, such as `face`
- Two names for the same shader
- A rule that uses a name missing from the table

Error messages about a rule print the name after the hash.

## Accuracy

By default, the translated shaders use the arithmetic and the samplers of the host GPU. The results can differ from the console in small ways. The `[accuracy]` table selects the results of the console instead:

```toml
[accuracy]
vertex_math = "fast"
pixel_math = "fast"
textures = "fast"
```

Each key is `"fast"`, the default, or `"exact"`:

| Key | What it selects |
|---|---|
| `vertex_math` | The [arithmetic](#arithmetic) of vertex shaders. |
| `pixel_math` | The [arithmetic](#arithmetic) of pixel shaders. |
| `textures` | How shaders read textures. With `"fast"`, they use the samplers of the host. With `"exact"`, they calculate the texel, the filters and the mip level as the console does. |

Exact shaders have many more instructions than fast ones. After you change a value, build the shaders again.

### Accuracy of Single Textures

An Xbox 360 shader reads its textures through 32 texture fetch constants, numbered 0 to 31. A texture slot is one of these constants. While `textures` is `"fast"`, you can select a more accurate method for single slots:

| Table | How shaders read the listed slots |
|---|---|
| `[[exact_texture]]` | As with `textures = "exact"`. |
| `[[fetch_constant_texture]]` | With a sampler of the host. The shader applies the sign modes, the exponent bias, the LOD bias and the clamp modes of the fetch constant itself. |

```toml
[[exact_texture]]
shaders = ["0x00112233AABBCCDD"]
slots = [0, 3]

[[fetch_constant_texture]]
slots = [5]
```

Both tables have these keys:

| Key | Default | Meaning |
|---|---|---|
| `shaders` | every shader | The hashes or [names](#shader-names) of the shaders that the rule applies to. |
| `slots` | every slot | The texture slots that the rule applies to, from 0 to 31. |
| `allow_unused` | `false` | Accepts a run in which no shader reads a texture of the rule. See [Rule Checks](#rule-checks). |

A slot that is in both tables is exact. When a shader uses the `getWeights` instruction on a fast slot, that slot becomes a fetch constant slot in the shader.

Each method needs a different kind of view and sampler. [Host Textures](host-textures.md) compares the three methods and explains how to create the textures.

The table [`[[value_texture]]`](#value-textures) is not one of these methods. It scales the result of a fetch from a fast or a fetch constant slot.

### Value Textures {#value-textures}

A fetch from a fast slot returns the sample of the host. Some textures need one more step to give the value of the console. Examples are a texture with the biased sign mode, a texture with the integer number format and a texture with an exponent bias. A `[[value_texture]]` entry marks texture slots as value slots. A fetch from a value slot multiplies the sample by a scale, adds an offset and returns no less than a limit. The renderer writes the three values for each slot and each component to the shared constant [`g_TextureValues`](#shared-constants).

An entry without keys marks every slot of every shader:

```toml
[[value_texture]]
```

An entry can also list shaders and slots:

```toml
[[value_texture]]
shaders = ["0x00112233AABBCCDD"]
slots = [0, 3]
```

The keys `shaders`, `slots` and `allow_unused` are the same as in [`[[exact_texture]]`](#accuracy-of-single-textures). Without an entry, the shaders, the shared constants and the generated files do not change.

The rule applies to the instructions that sample a texture:

- A fetch from a fast slot.
- A fetch from a fetch constant slot, which first applies the fetch constant.

The rule does not apply to an exact slot or to the instructions `getWeights` and `getCompTexLOD`. A marked fetch has this form:

```hlsl
r1.xyzw = rexGetTextureValue(tfetch2D(s3_Texture2DDescriptorIndex, s3_SamplerDescriptorIndex, r0.xy), REX_TEXTURE_VALUE(3u, 0u), REX_TEXTURE_VALUE(3u, 1u), REX_TEXTURE_VALUE(3u, 2u));
```

`rexGetTextureValue` calculates `sample * scale + offset` for each component and returns the limit where the result is below the limit. The shader does not test a flag, and a marked fetch has no branch. `g_TextureValues` has three `float4` rows for each slot:

| Row | Contents | Value for a texture that needs no change |
|---|---|---|
| 3n | The scale of the four components of slot n | 1 |
| 3n + 1 | The offset | -0 |
| 3n + 2 | The limit | Negative infinity |

With these values, a marked fetch returns the bits of the sample. The [XD3D renderer](../devices/xd3d.md#value-textures) fills the rows. A renderer of your own fills them as [Host Textures](host-textures.md#value-slots) describes.

`shadergen` refuses a shader that fetches from a value slot without rows in `g_TextureValues`.

## Float Constants {#constants-of-each-stage}

Each shader stage has 256 float constants. Your renderer copies all 256 registers of a stage to one buffer. Two tables define where the shaders find the buffers:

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

| Key | Meaning |
|---|---|
| `push_member` | The push constant member that holds the address of the buffer on Vulkan. On Metal, it is the member of the [address buffer](#metal-addresses). |
| `block_name` | The name of the constant buffer on Direct3D 12. |
| `cbuffer_register` | The register and space of the constant buffer on Direct3D 12. |

A shader can calculate the index of a constant while it runs. Such a relative read follows these rules:

- It takes every register from the buffer. When the shader indexes an array that contains literals of the shader, your renderer writes these literals to their registers in the buffer.
- An index past the end reads constant 0 of the vertex shader.
- On Direct3D 12, a pixel shader with a relative read declares the vertex constants too. Bind the vertex buffer to the pixel stage for these shaders.
- `shadergen` refuses such a pixel shader when the vertex and pixel tables have the same register or the same block name.

## Shared Constants

The shared constants are one block that both shader stages read. The block starts with four tables of `descriptor_table_bytes` bytes. Each table holds one 4 byte index for each texture slot:

| Table | Offset with the default size | Contents |
|---|---|---|
| 1 | 0 | Indexes of the 1D and 2D texture views |
| 2 | 64 | Indexes of the 3D and stacked texture views |
| 3 | 128 | Indexes of the cube texture views |
| 4 | 192 | Indexes of the samplers |

The other values follow the tables. The reference layout has these values:

| Name | Type | Offset | Rows | Contents |
|---|---|---|---|---|
| `g_BooleansArray` | `uint4` | 256 | 2 | The 256 bool constants, 32 in each `uint` from the lowest bit up |
| `g_HalfPixelOffset` | `float2` | 288 | | The offset that `half_pixel_offset` adds to the position |
| `g_AlphaTestReference` | `float` | 296 | | The reference value of the [alpha test](#alpha-test) |
| `g_AlphaTestFunction` | `uint` | 300 | | The compare function of the alpha test |
| `g_VertexIndexOffset` | `int` | 308 | | The index offset of the draw. See [Vertex Index](#vertex-index). |
| `g_VertexIndexMin` | `uint` | 312 | | The lowest vertex index of the draw |
| `g_VertexIndexMax` | `uint` | 316 | | The highest vertex index of the draw |
| `g_TextureFetchConstants` | `uint4` | 320 | 24 | The six words of each texture fetch constant. Words 6n to 6n + 5 belong to slot n. |
| `g_PointSize` | `uint` | 704 | | The default [point size](#point-size) |
| `g_PointSizeMin` | `uint` | 708 | | The lowest point size |
| `g_PointSizeMax` | `uint` | 712 | | The highest point size |
| `g_ExactTextureIndexes` | `uint4` | 720 | 12 | The view indexes of [exact slots](host-textures.md#exact-slots), which these slots read in place of tables 1 to 3 |
| `g_VertexElements` | `uint4` | 912 | 16 | The vertex buffers of [vertex buffer reads](#vertex-buffer-reads) |

Offsets are in bytes from the start of the block. A value with a row count is an array, and each row has 16 bytes.

Copy the fetch constants from the registers of the draw. A renderer can leave them out for shaders that [do not read them](#fetch-constant-reads).

A layout with a [`[[value_texture]]`](#value-textures) entry has one more value, `g_TextureValues`. It is an array of `float4` with three rows for each texture slot. With `base = "xd3d"`, `shadergen` adds it after every other value at the next multiple of 16 bytes, which is offset 2528 when you add no values. It holds the slots from 0 to the highest slot in the `slots` keys. If an entry has no `slots` key, it holds every slot of an index table, which is 32 slots and 1536 bytes. With `base = "xd3d"`, the name `g_TextureValues` is reserved. An entry with this name in your `[[shared_constant]]` table is an error, with or without a `[[value_texture]]` entry. With `base = "reference"`, declare the value yourself as `float4` with a row count that is a multiple of 3. A `[[value_texture]]` entry without it is an error.

### Changing the Shared Constants

Add your own values or move the existing ones with `[[shared_constant]]` entries:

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
| `name` | required | The name of the value in HLSL and in the C++ struct. |
| `type` | required | `float`, `uint` or `int`, or a vector of two to four of them, such as `float2` or `uint4`. For an array, the type of one row. |
| `offset` | required | The offset in bytes from the start of the block. |
| `count` | a single value | The number of rows of an array, each 16 bytes. |

With `base = "xd3d"`, your entries are added to the values of that layout, which the [XD3D renderer](../devices/xd3d.md) fills. Use a new name and an offset of 2520 or higher. Your renderer class fills the added values in `DrawManager::FillSharedConstants`. [Common Changes](../devices/xd3d.md#common-changes) shows how to change them while the game runs.

With `base = "reference"`, your entries replace the whole reference table. Include every value that your shaders need:

| Value | Shaders that need it |
|---|---|
| `g_BooleansArray` | Shaders that test a bool constant |
| `g_AlphaTestReference`, `g_AlphaTestFunction` | Pixel shaders with the [alpha test](#alpha-test) |
| `g_HalfPixelOffset` | Vertex shaders with `half_pixel_offset` |
| `g_VertexIndexOffset`, `g_VertexIndexMin`, `g_VertexIndexMax` | Vertex shaders that use register r0 or fetch a vertex, and every vertex shader with `trim_output = false` |
| `g_PointSize` | Every vertex shader |
| `g_PointSizeMin`, `g_PointSizeMax` | Vertex shaders that write a point size |
| `g_TextureFetchConstants` | Shaders that [read a fetch constant](#fetch-constant-reads) |
| `g_ExactTextureIndexes` | Shaders with an exact slot |
| `g_VertexElements` | Vertex shaders that [read a vertex buffer](#vertex-buffer-reads) |

`shadergen` refuses a shader that needs a missing value. For a missing bool or alpha test value, the shader fails to compile instead.

The following mistakes in the table are errors, and the message names the entry:

- A name that is not an HLSL identifier, that two entries share, or that `base = "xd3d"` contains
- A type that differs from the reference table for a name in that table
- An offset that is not a multiple of 4, or not a multiple of 16 for an array
- A single value that crosses a 16 byte row
- An entry that overlaps another entry or the four index tables

### Generated Files

`shadergen` writes two files from the table, one for your C++ code and one for the shaders.

`shared_constants.h` is the C++ header. `shadergen build` writes it to its output folder. Include it by its path from the project folder, such as `generated/shaders/shared_constants.h`. It declares the following in the namespace `rex::shader`:

| Name | Contents |
|---|---|
| `SharedConstants` | A struct with each value at its offset |
| `k<Usage><Index>Location` | The location of each [vertex input](#vertex-inputs), such as `kPosition0Location` |
| `k<Usage><Index>DXGIFormat`, `k<Usage><Index>VulkanFormat`, `k<Usage><Index>MetalFormat` | The format of each vertex attribute as a `DXGI_FORMAT`, a `VkFormat` and an `MTLVertexFormat` value |
| `kTextureFetchConstantSlots` | The number of texture slots in `g_TextureFetchConstants` |
| `kTextureViews` | The [view format](host-textures.md#view-formats) of each texture format for exact slots |

The last two exist when the table has `g_TextureFetchConstants`.

`shared_constants.hlsli` gives the shaders access to the values. The reference header includes it. If you read an array in HLSL of your own, the syntax depends on the target. Row `i` is `name[i]` on Direct3D 12 and `name(i)` on Vulkan and Metal. Define a macro in a project header when an expression in the layout reads an array for every target. With `g_TextureFetchConstants` in the table, the file defines `REX_TEXTURE_FETCH_WORD(slot, word)`, which reads one word of a fetch constant on every target. With `g_TextureValues` in the table and a `[[value_texture]]` entry, it defines `REX_TEXTURE_VALUE(slot, row)`, which reads one of the three rows of a [value slot](#value-textures).

## Vertex Inputs

A compiled vertex shader identifies each vertex element by a usage and an index, such as `TexCoord` 0. The `[[vertex_input]]` table connects these elements to the vertex attributes of your renderer. It states the format that the game declares for each element.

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
| `usage` | required | The usage of the element, in upper or lower case. See the list below. |
| `index` | `0` | The usage index, up to 255. |
| `format` | `32_32_32_32_FLOAT` | The Xenos vertex format without the `k_` prefix, such as `16_16`, `8_8_8_8` or `32_32_FLOAT`. The error for an unknown name lists all formats. |
| `signed` | `false` | The element is signed. |
| `integer` | `false` | The element is an integer. Otherwise, a format that is not floating point holds a normalized fraction. |
| `swizzle` | `xyzw` | Four characters from `x`, `y`, `z`, `w`, `0` and `1` that select the value of each component. It applies to a fetch that takes its format from this table. |
| `endian` | `8in32` | The byte order of the element, `8in32` or `8in16`. |
| `location` | `0` | The Vulkan location and the Metal attribute index of the attribute, and the row of the element in `g_VertexElements`. Each entry needs its own location. |
| `wrapper` | empty | An expression that changes the converted element before the shader reads it. `{value}` stands for the converted element as a `float4`, `{input}` for the element before the conversion and `{index}` for the usage index. The result is a `float4`. |

The usages are `Position`, `PositionT`, `BlendWeight`, `BlendIndices`, `Normal`, `Tangent`, `Binormal`, `TexCoord`, `Color`, `PointSize`, `TessFactor`, `Fog`, `Depth` and `Sample`.

With `base = "reference"`, your entries replace the whole reference table. See [Vertex Inputs of the XD3D Layout](#vertex-inputs-of-the-xd3d-layout) for the other base. `shadergen` refuses a shader that fetches an element missing from the table. The reference table gives every element the format `32_32_32_32_FLOAT` and these locations:

| Element | Location |
|---|---|
| `Position` 0 and 1 | 0 and 1 |
| `BlendWeight` 0 | 2 |
| `BlendIndices` 0 | 3 |
| `Normal` 0 | 4 |
| `Tangent` 0 | 5 |
| `Binormal` 0 | 6 |
| `TexCoord` 0 to 3 | 7 to 10 |
| `Color` 0 and 1 | 11 and 12 |

The following mistakes in an entry are errors:

- The usage and index of another entry in the same table or override
- The location of another entry in the table
- A floating point format with `signed` or `integer`
- The endian `8in16` for a format whose components do not have 16 bits
- A swizzle that selects a component missing from the format. The check follows the exchange of components for [`8in16`](#byte-order).

### Vertex Inputs of the XD3D Layout

The layout with `base = "xd3d"` has these elements:

| Element | Location |
|---|---|
| `Position` 0 | 0 |
| `BlendWeight` 0 | 1 |
| `BlendIndices` 0 | 2 |
| `Normal` 0 | 3 |
| `Tangent` 0 | 4 |
| `TexCoord` 0 to 7 | 5 to 12 |
| `Color` 0 and 1 | 13 and 14 |
| `Binormal` 0 | 15 |

If your game uses another element, put it at the location of an element that the game does not use. The entry replaces that element, and all other elements stay:

```toml
base = "xd3d"

[[vertex_input]]
usage = "Position"
index = 1
location = 12
```

These entries have only the keys `usage`, `index` and `location`. The renderer takes the format of each element from the vertex declaration of the game.

### Vertex Formats of the XD3D Layout

By default, each vertex shader of the XD3D layout contains the conversion of every vertex format. If you know the formats that your game declares, list them in `vertex_formats`. The shaders are then smaller, and the graphics driver compiles them in less time:

```toml
base = "xd3d"
vertex_formats = ["8_8_8_8", "16_16_16_16", "32_32_FLOAT", "32_32_32_FLOAT"]
```

The names are the same as for the `format` key of a `[[vertex_input]]` entry.

The renderer logs an error with the name of the format when the game declares a format that is missing from the list. The shaders then read `(0, 0, 0, 1)` for that element. Add the format to the list and build the shaders again.

### Vertex Attributes {#host-attributes}

Bind each element with the host format that has the same bit layout. Use the format constants in `shared_constants.h`, or select the format from this table:

| Element | HLSL input type | Type of the host format | Conversion in the shader |
|---|---|---|---|
| 32 bit floating point | `float` | `FLOAT` | None |
| 16 bit floating point | `uint` | `UINT` | To float with the range of the console |
| Unsigned normalized | `uint` | `UINT` | To a fraction |
| Signed normalized | `int` | `SINT` | To a fraction |
| Unsigned integer | `uint` | `UINT` | To float |
| Signed integer | `int` | `SINT` | To float |
| `10_11_11`, `11_11_10` and signed `2_10_10_10` | `uint` | `R32_UINT` | Unpacked first, then converted as above |

The HLSL input has one component for each component of the format. The shader converts and reorders the components.

On Metal, use the `k<Usage><Index>MetalFormat` constants, or select the `MTLVertexFormat` from this table:

| Format of the element | Unsigned | Signed |
|---|---|---|
| `8_8_8_8` | `MTLVertexFormatUChar4` | `MTLVertexFormatChar4` |
| `16_16` | `MTLVertexFormatUShort2` | `MTLVertexFormatShort2` |
| `16_16_16_16` | `MTLVertexFormatUShort4` | `MTLVertexFormatShort4` |
| `32`, `32_32`, `32_32_32_32` | `MTLVertexFormatUInt`, `UInt2`, `UInt4` | `MTLVertexFormatInt`, `Int2`, `Int4` |
| `16_16_FLOAT`, `16_16_16_16_FLOAT` | `MTLVertexFormatUShort2`, `UShort4` | |
| `32_FLOAT` to `32_32_32_32_FLOAT` | `MTLVertexFormatFloat` to `Float4` | |
| `10_11_11`, `11_11_10`, `2_10_10_10` | `MTLVertexFormatUInt` | `MTLVertexFormatUInt` |

Metal has no vertex format that reads the components of `2_10_10_10` as integers. Bind the whole element as one 32 bit word, also when it is unsigned. The shader separates the components.

### Byte Order

Convert the byte order of each vertex buffer from console memory before you bind it. The endian field of the vertex fetch constant selects the conversion:

| Endian field | What to bind |
|---|---|
| 8in32 | Reverse the bytes of each 32 bit word. |
| 8in16 | Reverse the bytes of each 32 bit word, and set `endian = "8in16"` in the entries of the buffer. The shader then exchanges `x` with `y` and `z` with `w` in the swizzle. |
| 16in32 | Exchange the two 16 bit halves of each 32 bit word. |
| None | Copy the words without a change. |

`rex::xenos::CopySwapBlock` in `rex/xenos/texture.h` copies a buffer and swaps it by an endian value. Pass the endian of the fetch constant. For 8in16, pass `k8in32`, because the shader exchanges the components.

The console reads a buffer in the endian of its first fetch since the last vertex cache invalidate. Convert the buffer by that endian.

### Reads Past the End of a Buffer

The vertex fetch constant holds the size of the buffer. On the console, a fetch past this size reads the last 32 bit word of the buffer, or 0 when bit 26 of the second word of the fetch constant is set. Your renderer binds each buffer with these values after its end.

When bit 30 of the second word is set, the console reads memory without a check. Neither a vertex attribute nor a vertex buffer read can do this. Your renderer has to refuse the draw, which means that it skips the draw and reports it, for example in the log.

### Conversion Rules

The shader converts elements by the rules of the console:

- A fraction is the value divided by the largest value of its bits, rounded toward zero. A value at or past the largest value gives 1 with its sign.
- A 16 bit float with the exponent 31 is a finite number.
- A 32 bit integer loses its low bits when it is read as a fraction or a float.
- A fetch with an exponent adjust adds it to the exponent of a floating point element. It multiplies any other element by 2 to that power.
- For `10_11_11` and `11_11_10`, a fetch that names its format gives w the value of x. A fetch that takes its format from the table gets w from the swizzle. Use `xyzx` for the result of the console.

A fetch instruction can name its own format. `shadergen` refuses the shader when this format, the sign or the integer flag differs from the entry in the table, or when the swizzle of the entry reorders the components.

### Vertex Index

A vertex shader starts with the vertex index in component x of register r0. The shader calculates it in these steps:

1. Add `g_VertexIndexOffset` to `SV_VertexID`.
2. Keep the low 24 bits.
3. Limit the result to the range from `g_VertexIndexMin` to `g_VertexIndexMax`.

Set the three values from the index offset and the index limits of the draw. Draw with a base vertex of 0 and a first vertex of 0. If the three values are 0, every vertex has the index 0.

A fetch at the index in r0.x reads the vertex attribute. Bind each vertex buffer at the element of the index offset. The attribute is then the element that the console reads. The index limits do not apply to attributes.

### Vertex Buffer Reads

Some shaders calculate the index of a vertex fetch, for example to draw one element of a buffer as the four vertices of a quad. A vertex attribute cannot provide this element. The shader reads the vertex buffer itself instead. This applies to the following fetches:

- A fetch whose index is not component x of register r0
- A fetch that follows a write to r0.x in the shader, on any branch
- A fetch in a loop that writes r0.x

The other fetches of the shader use attributes. A mini fetch, which reads more of the vertex that the previous fetch selected, uses the same method as that fetch. Both methods take the format from the `[[vertex_input]]` entry. An element that only vertex buffer reads use has no attribute.

The field `vertex_buffer_inputs` of the [shader cache](cli.md#shader-cache) entry lists the elements that a shader reads in this way. Bit n is set for the element at location n. For each of these elements, fill the row of `g_VertexElements` with the number of its location:

| Component | Direct3D 12 | Vulkan |
|---|---|---|
| `x` | The index of a raw buffer view | The low 32 bits of the address of vertex 0 |
| `y` | The offset of vertex 0 from the start of the view in bytes, a multiple of 4 | The high 32 bits of the address of vertex 0 |
| `z` | The second word of the vertex fetch constant | The second word of the vertex fetch constant |
| `w` | The stride in 32 bit words in bits 0 to 15, and the offset of the element in its vertex in 32 bit words in bits 16 to 31 | The same value as on Direct3D 12 |

Vertex 0 is the element at the address in the fetch constant. Do not add the index offset of the draw, because r0.x contains it. The buffer has the same [byte order](#byte-order) as for an attribute.

On Direct3D 12, place the views in the heap `g_VertexBufferDescriptorHeap` at `t0, space9`. A raw view starts at a multiple of 16 bytes, and `y` holds the rest of the offset. On Vulkan, create the buffer with the usage `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.

On Metal, fill the row as on Vulkan. The address of vertex 0 is the `gpuAddress` of the `MTLBuffer` plus the offset of the vertex. Call `useResource:usage:stages:` for the buffer in each render pass that draws with it. See [Buffers That Shaders Read by Address](#metal-addresses).

The shader rounds the index down, or to the nearest integer when the fetch instruction requests it. A negative index reads vertex 0. A read past the size in `z` gives the last word of the buffer, or 0 when bit 26 of `z` is set or the size is 0.

### Inputs of a Single Shader {#per-shader-override}

When one shader declares an element differently from the rest of the game, add an override. It replaces the listed elements for that shader. All other elements come from the `[[vertex_input]]` table.

```toml
[[vertex_input_override]]
shader = "0x00112233AABBCCDD"

[[vertex_input_override.input]]
usage = "Position"
format = "16_16_16_16"
signed = true
location = 4
```

`shader` is the hash or the [name](#shader-names) of the shader. The `input` entries have the keys of `[[vertex_input]]`. `shared_constants.h` has no constants for them. Take their location and format from the override.

## Interpolators

Interpolators carry values from the vertex shader to the pixel shader. All translated shaders use the same list, and every vertex shader fits every pixel shader. The reference layout has `TexCoord` 0 to 15, followed by `Color` 0 and 1 with centroid interpolation.

```toml
[[interpolator]]
usage = "TexCoord"
index = 0

[[interpolator]]
usage = "Color"
index = 1
centroid = true
```

| Key | Default | Meaning |
|---|---|---|
| `usage` | required | The usage of the interpolator, as for a [vertex input](#vertex-inputs). |
| `index` | `0` | The usage index. |
| `centroid` | `false` | Uses centroid interpolation in the pixel shader. |

Your entries replace the whole reference table. `shadergen` refuses a shader that uses an interpolator missing from the list.

## Point Size

Every vertex shader outputs a point size in pixels after the interpolators. The output is the builtin `PointSize` on Vulkan and has the semantic `PSIZE` on Direct3D 12. Copy these values from the registers of the draw, each in units of 1/8 pixel:

| Value | Source |
|---|---|
| `g_PointSize` | The width field of `PA_SU_POINT_SIZE`. It is the size for shaders that write no point size, and the limits do not apply to it. |
| `g_PointSizeMin` | The minimum field of `PA_SU_POINT_MINMAX`. It limits the size that a shader writes. |
| `g_PointSizeMax` | The maximum field of `PA_SU_POINT_MINMAX`. It limits the size that a shader writes. |

Direct3D 12 draws every point as one pixel. If a draw needs larger points, your renderer expands them.

On Metal, the library of each vertex shader holds two functions. Both run the same shader and take the same arguments. Only the second one has the point size among its outputs, as `[[point_size]]`.

| Function | Key of [`[metal]`](#metal) | Point size | Use it for |
|---|---|---|---|
| `shaderMain` | `entry` | Not written | Triangles and lines |
| `shaderMainPoints` | `point_entry` | Written | Point lists |

Metal refuses a pipeline whose `inputPrimitiveTopology` is the triangle or line class if its vertex function writes a point size. The first function fits a pipeline of every topology class, and one that names no class. A point drawn with the first function has no defined size.

If your renderer draws no points with Metal, set `point_entry = ""`. The libraries then hold the first function only, which makes each vertex shader library about half as large.

## Alpha Test

The Xbox 360 GPU has an alpha test, which discards pixels by their alpha value. Direct3D 12, Vulkan and Metal have no such test. With `alpha_test`, each pixel shader that writes the first color output does the test at its end. It compares the alpha of that output with `g_AlphaTestReference` and discards the pixel when the test fails.

`g_AlphaTestFunction` has the values of the console:

| Value | The pixel passes when |
|---|---|
| 0 | Never |
| 1 | The alpha is less than the reference |
| 2 | The alpha equals the reference |
| 3 | The alpha is less than or equal to the reference |
| 4 | The alpha is greater than the reference |
| 5 | The alpha differs from the reference or is NaN |
| 6 | The alpha is greater than or equal to the reference |
| 7 | Always |

Write 7 when the alpha test is off. The value 0 discards every pixel, and a shared block filled with zeros gives no output.

The comparison follows the console in these cases:

- Denormal values are not rounded to zero.
- +0 equals -0.
- A NaN passes only functions 5 and 7.
- When both values are negative and differ, the alpha counts as less than the reference, even if it is greater. For example, function 1 passes an alpha of -0.498 with a reference of -0.5.

### Shaders Without the Alpha Test

A GPU can reject hidden pixels earlier when the pixel shader contains no discard instruction. The alpha test adds this instruction even for draws that do not use the test. To avoid it, build a second version of these shaders:

```toml
alpha_test_variants = true
```

[`shadergen build`](cli.md#shadergen-build) then compiles each pixel shader that has the alpha test twice. The [shader cache](cli.md#shader-cache) holds both versions, and your renderer selects the one without the test for draws that have it off. That version does not read `g_AlphaTestFunction` or `g_AlphaTestReference`.

Vertex shaders and pixel shaders that do not write the first color output have one version. The second versions make the cache larger and use more memory after a load.

Both versions come from one HLSL file. The macro `REX_NO_ALPHA_TEST` leaves out the call of `rexAlphaTest`. Setting `alpha_test_variants = true` together with `alpha_test = false` is an error.

## Compiler Arguments {#compile}

`shadergen build` compiles the HLSL with the DirectX Shader Compiler (DXC) for the `dxil` and `spirv` targets, and with Apple's Metal compiler for the `metal` target. [Arguments of the Metal Compiler](#compile-metal) has the keys of that target.

Two top level keys select the shader profiles of DXC:

| Key | Default | Meaning |
|---|---|---|
| `vertex_profile` | `vs_6_0` | The DXC profile of vertex shaders. |
| `pixel_profile` | `ps_6_0` | The DXC profile of pixel shaders. |

You can pass more arguments to DXC for each target:

```toml
[compile.dxil]
arguments = ["-HV", "2021", "-all-resources-bound"]
pixel_arguments = ["-Qstrip_reflect"]

[compile.spirv]
arguments = ["-fvk-use-dx-layout"]
vertex_arguments = ["-fvk-invert-y"]
```

| Key | Default | Meaning |
|---|---|---|
| `arguments` | empty | Arguments for every shader of the target. |
| `vertex_arguments` | empty | Arguments for vertex shaders, after `arguments`. |
| `pixel_arguments` | empty | Arguments for pixel shaders, after `arguments`. |

The y axis of clip space points up on Direct3D 12 and down on Vulkan. Pass `-fvk-invert-y` to negate the y position of vertex shaders for Vulkan, or set a viewport with a negative height in your renderer.

`shadergen` adds these arguments itself:

| Argument | Purpose |
|---|---|
| `-E main` | The entry point |
| `-T` | The profile |
| `-I` | One for each include folder |
| `-spirv` | The SPIR-V target |
| `-D REX_NO_ALPHA_TEST` | The version [without the alpha test](#shaders-without-the-alpha-test) |
| `-Fo`, `-MF` | The output files |

### Arguments of the Metal Compiler {#compile-metal}

The `[compile.metal]` table has the three argument lists of the other targets and three keys of its own:

```toml
[compile.metal]
arguments = ["-D", "REX_TEXTURE_HEAP_SIZE=4096"]
vertex_arguments = []
pixel_arguments = []
standard = "metal3.0"
minimum_os = "13.0"
sdk = "macosx"
```

| Key | Default | Meaning |
|---|---|---|
| `arguments` | empty | Arguments for every shader. |
| `vertex_arguments` | empty | Arguments for vertex shaders, after `arguments`. |
| `pixel_arguments` | empty | Arguments for pixel shaders, after `arguments`. |
| `standard` | `metal3.0` | The language standard, which is the value of `-std`. The shaders need `metal3.0` or newer. |
| `minimum_os` | `13.0` | The lowest OS version that loads the libraries. It consists of digits and dots. |
| `sdk` | `macosx` | The SDK of the compiler: `macosx`, `iphoneos` or `iphonesimulator`. |

The default of `minimum_os` is for macOS. For the two iOS SDKs, set `16.0` or higher. The compiler accepts a lower version, but the libraries still need the [devices and systems of Metal 3](#host-requirements).

`shadergen` adds these arguments itself, before the arguments of the lists:

| Argument | Purpose |
|---|---|
| `-isysroot` | The folder of the Apple SDK that `sdk` selects |
| `-std` | The value of `standard` |
| `-mmacosx-version-min`, `-mios-version-min` or `-mios-simulator-version-min` | The value of `minimum_os`, with the argument for the `sdk` |
| `-fmetal-math-mode=safe`, `-ffp-contract=off`, `-fpreserve-invariance` | Keep the float operations as the shader has them |
| `-x metal` | Reads the `.hlsl` file as Metal Shading Language |
| `-I` | One for each include folder |

It adds these arguments after the lists:

| Argument | Purpose |
|---|---|
| `-I` | The folder with the files of the reference header, which the compiler searches after your include folders |
| `-D REX_NO_ALPHA_TEST` | The version [without the alpha test](#shaders-without-the-alpha-test) |
| `-include-pch` | A precompiled file with the texture types, which `shadergen` creates once for each list of arguments to shorten the compile time |
| `-ffile-prefix-map` | Removes the temporary folder from the paths in the library, so that the same shaders give the same libraries |
| `-c`, `-o`, `-MMD`, `-MF` | The output files |

Do not change the three float arguments in your lists. Metal Shading Language has no `precise` keyword. Without these arguments, the compiler can reorder float operations and combine a product and a sum into one operation. This changes the results of [exact arithmetic](#arithmetic) and the positions of vertices.

Do not lower the optimization level with `-Os` or `-Oz` either. In a test on an Apple M2, a pixel shader with exact arithmetic then took 28 times as long to draw or longer.

## Metal

The `metal` target of [`shadergen build`](cli.md#shadergen-build) compiles each translated shader to a Metal library. Apple's Metal compiler reads the same `.hlsl` file as DXC, as Metal Shading Language. The compiler defines `__METAL_VERSION__`, and the reference header and the translated shader contain the Metal form of their code under this macro. Neither DXC nor SPIR-V is part of this target.

A layout with `base = "xd3d"` does not support the `metal` target. The build stops with an error.

The `[metal]` table names the functions of a library and sets the buffer indexes of their inputs:

```toml
[metal]
entry = "shaderMain"
point_entry = "shaderMainPoints"
address_buffer = 0
texture_2d_heap = 1
texture_3d_heap = 2
texture_cube_heap = 3
texture_2d_array_heap = 4
sampler_heap = 5
exact_texture_2d_heap = 6
exact_texture_3d_heap = 7
exact_texture_cube_heap = 8
exact_texture_2d_array_heap = 9
```

| Key | Default | Meaning |
|---|---|---|
| `entry` | `shaderMain` | The name of the vertex or fragment function of each library. The vertex function writes no point size. |
| `point_entry` | `shaderMainPoints` | The name of the second function of a vertex shader library, which writes the [point size](#point-size). If the value is empty, the libraries do not contain this function. |
| `address_buffer` | `0` | The buffer index of the three [addresses of the constants](#metal-addresses). |
| `texture_2d_heap` | `1` | The buffer index of the heap of 2D views. |
| `texture_3d_heap` | `2` | The buffer index of the heap of 3D views. |
| `texture_cube_heap` | `3` | The buffer index of the heap of cube views. |
| `texture_2d_array_heap` | `4` | The buffer index of the heap of 2D array views. |
| `sampler_heap` | `5` | The buffer index of the sampler heap. |
| `exact_texture_2d_heap` | `6` | The buffer index of the heap of 2D views of [exact slots](host-textures.md#exact-slots). |
| `exact_texture_3d_heap` | `7` | The buffer index of the heap of 3D views of exact slots. |
| `exact_texture_cube_heap` | `8` | The buffer index of the heap of cube views of exact slots. |
| `exact_texture_2d_array_heap` | `9` | The buffer index of the heap of 2D array views of exact slots. |

The following mistakes in the table are errors:

- A function name that is not an identifier, or that is `main`
- The same name for `entry` and `point_entry`
- A buffer index above 30
- Two keys with the same buffer index

### Functions of a Library

A [shader cache](cli.md#shader-cache) entry of the `metal` target is a Metal library, which has the content of a `.metallib` file. Create an `MTLLibrary` from the bytes and get the function by its name:

| Shader | Function | Type |
|---|---|---|
| Vertex shader | `shaderMain`, and `shaderMainPoints` for [point lists](#point-size) | `vertex` |
| Pixel shader | `shaderMain` | `fragment` |

Both stages of a draw use the same buffer indexes. Every vertex function fits every fragment function, because all shaders have the same list of [interpolators](#interpolators). Metal connects the two stages by attributes such as `[[user(TEXCOORD0)]]`, which contain the usage and the index of each interpolator. An interpolator with `centroid` is `centroid_perspective` in the fragment function.

### Buffers That Shaders Read by Address {#metal-addresses}

The shaders read the [float constants](#constants-of-each-stage), the [shared constants](#shared-constants) and the vertex buffers of [vertex buffer reads](#vertex-buffer-reads) through GPU addresses, as on Vulkan. The buffer at `address_buffer` contains three 64 bit addresses, 24 bytes in total:

| Bytes | Address | Key that names the member |
|---|---|---|
| 0 to 7 | The float constants of the vertex shader | `push_member` of `[vertex_constants]` |
| 8 to 15 | The float constants of the pixel shader | `push_member` of `[pixel_constants]` |
| 16 to 23 | The shared constants | `shared_push_member` |

For each draw:

1. Calculate each address from the `gpuAddress` of the `MTLBuffer` and the offset of the data in it.
2. Bind the 24 bytes at `address_buffer` in both stages, for example with `setVertexBytes:length:atIndex:` and `setFragmentBytes:length:atIndex:`. Both stages receive all three addresses.
3. Call `useResource:usage:stages:` in the render pass for every buffer that an address points to. Metal cannot detect that a shader reads a buffer through an address.

The reference header declares the three members with the default names. If you change `push_member` or `shared_push_member`, use a [header of your own](#shader-header-on-metal) that declares the new names.

### Heaps {#metal-heaps}

Each descriptor heap of [Host Textures](host-textures.md) is one argument buffer on Metal. The argument buffer contains one array of textures, or of samplers for the sampler heap. Element n of the array is the view or the sampler with the index n.

- Write the `gpuResourceID` of each texture view or sampler state to its element. An element has 8 bytes.
- Bind the buffer of each heap at its index in both stages.
- Call `useResource:usage:stages:` for every texture view that the draw can read.
- Create each sampler state with `supportArgumentBuffers`.

A function declares only the heaps that its shader needs:

| Shader | Heaps |
|---|---|
| Without a texture instruction | None |
| With a texture instruction | The four texture heaps of fast and fetch constant slots, and the sampler heap |
| With an exact slot | All nine heaps |

Bind every heap that the function declares.

The header declares each texture array with `REX_TEXTURE_HEAP_SIZE` elements, 65536 by default, and the sampler array with `REX_SAMPLER_HEAP_SIZE` elements, 2048 by default. The API validation layer of Metal refuses a draw with a heap buffer that is shorter than the array. With the defaults, this is 524288 bytes for a texture heap and 16384 bytes for the sampler heap. To use smaller buffers, define the two macros with `-D` in the [`arguments`](#compile-metal) of `[compile.metal]`.

[Host Textures](host-textures.md#metal) lists the texture type of each heap and the differences of Metal samplers.

### Vertex Buffers and Attributes

A [vertex attribute](#host-attributes) is `[[attribute(n)]]`, and n is the `location` of its `[[vertex_input]]` entry. Set the format of attribute n in the `MTLVertexDescriptor` to the [`MTLVertexFormat`](#host-attributes) of the element.

In the vertex stage, Metal uses one set of buffer indexes for the vertex buffers of the `MTLVertexDescriptor` and for the other buffers of a function. Bind the vertex buffers at indexes that the `[metal]` table does not use. For example, count down from index 30.

The vertex index is `[[vertex_id]]`. Draw with a vertex start of 0 and a base vertex of 0, as the [vertex index](#vertex-index) requires.

### Pipelines

- **Topology.** If a pipeline sets `inputPrimitiveTopology` to the triangle or line class, use the function of `entry`. Use the function of `point_entry` only for point lists. See [Point Size](#point-size).
- **Position.** The y axis of clip space points up on Metal, as on Direct3D 12. The shaders do not negate y.
- **Color outputs.** A fragment function writes `[[color(n)]]` for each color output of its shader. The number of outputs can differ from the number of color attachments.
- **Depth output.** A fragment function of a shader that writes the depth has a `[[depth(any)]]` output. Metal refuses a pipeline with such a function and no depth attachment format.
- **Rasterization.** Metal refuses a pipeline with rasterization off if its vertex function returns a value. The vertex functions of the libraries return their outputs, so they need a pipeline with rasterization on.

## Changing the Look of Shaders {#look-rules}

You can change parts of the translated shaders without editing them. Write an HLSL function in a [header of your project](#names-the-header-provides), and add a rule to the layout that calls it. A `[[compare_fetch]]` rule replaces depth compares, and a `[[literal_rule]]` replaces constants.

### Shadow Filtering Example

This example gives the shadows of a game a new filter. The project header defines the function `shadowCompare` and the value `g_ShadowScale`. [Shader Header](#names-the-header-provides) shows such a header. The first rule calls the function for each depth compare. The second rule scales the distance between the samples, which the shaders hold in a literal. To change the scale while the game runs, define `g_ShadowScale` in the [shared constants](#changing-the-shared-constants) instead of the header.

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

To find the values for the rules:

1. Run `shadergen info` on the game files. It prints the hash and the literals of each shader. Each register has four floats in the order x, y, z, w. In this example, the first float of register 7 is `0.0009765625 (0x3A800000)`.
2. Run `shadergen disasm` on the same files. The disassembly shows the texture fetch from the shadow map and the register that it writes, here `r1`.

After a run, the summary shows what each rule changed:

```
summary:
  shaders read: 120
  repeated shaders: 0
  shaders written: 120
  shaders refused: 0
  rule [[compare_fetch]] number 1 (register r1): 2 shaders, 8 rewrites
  rule [[literal_rule]] number 1 (c7.x): 2 shaders, 2 rewrites
```

### Compare Fetch

A shader that tests a shadow map reads a depth from a texture and compares it with a reference depth. The result of each compare is 0 or 1. A `[[compare_fetch]]` rule replaces the compare with a call of your function, which can return a filtered value:

```toml
[[compare_fetch]]
shaders = ["0x00112233AABBCCDD"]
register = 1
function = "shadowCompare({texture}, {uv}, {ref})"
```

| Key | Default | Meaning |
|---|---|---|
| `shaders` | required | The hashes or [names](#shader-names) of the shaders. A hash is hexadecimal, with or without `0x`. |
| `register` | required | The number of the register that the texture fetch writes, such as 1 for `r1`. |
| `function` | required | The HLSL expression of one compare, with a `float` result. |
| `allow_unused` | `false` | Accepts a run in which the rule changes nothing. |

The expression can contain these placeholders:

| Placeholder | Value |
|---|---|
| `{texture}` | The index of the texture view in `g_Texture2DDescriptorHeap`, or in `g_ExactTexture2DDescriptorHeap` for an [exact slot](host-textures.md#exact-slots) |
| `{uv}` | The coordinate of the fetch as a `float2` |
| `{ref}` | The reference depth, which is one component of the other operand |
| `{center}` | The mean coordinate of the fetches of the same texture before the compare, as a `float2` |

The original shader groups its instructions in exec blocks, which the disassembly shows. A block or a single instruction can have a predicate, which is a condition that the shader computes. A block can have a bool condition instead, which tests a bool constant.

The mean in `{center}` includes the fetches of every rule for the shader. It includes a fetch in a block with a bool condition only when the compare is in a block with the same condition. A label, jump, loop start or loop end starts a new mean.

The rule finds pairs of a fetch and a compare. A fetch belongs to the rule when all of these are true:

- It is a 2D fetch with a normalized coordinate and no texel offset.
- It writes component x of its result to the register of the rule.
- Neither the fetch nor its exec block has a predicate.

A compare belongs to the rule when all of these are true:

- It is a vector compare for greater than, or for greater than or equal.
- Its first operand is the register of the rule, without a negation or an absolute value. Every component that the result needs comes from a fetch of the rule.
- It writes a register that is neither of its operands.
- No other instruction writes these components of the register between the fetch and the compare, and no label, jump, loop start or loop end is between them.
- If the fetch is in a block with a bool condition, the compare is in a block with the same condition.

All other fetches and compares stay as they are. One rule can use up to eight fetches in one shader, and more are an error. Two rules for the same register of the same shader are an error.

The translated HLSL saves the coordinate of each fetch and passes it to your function:

```hlsl
compareUV0[4] = r0.xy;
r1.x = tfetch2D(ShadowMap_Texture2DDescriptorIndex, ShadowMap_SamplerDescriptorIndex, r0.xy).x;
...
v = float4(shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[4], r3.x), 0.0, 0.0, 0.0);
```

### Literal Rules

A `[[literal_rule]]` replaces float literals of a shader with an expression:

```toml
[[literal_rule]]
shaders = ["0x00112233AABBCCDD"]
literals = ["c7.x", "c8.zw"]
expression = "({value} * g_ShadowScale)"
```

| Key | Default | Meaning |
|---|---|---|
| `shaders` | required | The hashes or [names](#shader-names) of the shaders. |
| `literals` | required | The literals to replace. Each is a register from `c0` to `c255` with one or more components, such as `"c7.x"` or `"c7.xyz"`. |
| `expression` | required | The HLSL expression that replaces each component. `{value}` stands for the original value. |
| `allow_unused` | `false` | Accepts a run in which the rule changes nothing. |

The rule applies everywhere the shader reads the literal. A negation or absolute value of the operand applies to the result of your expression. The summary counts each component once for each shader.

A component that appears twice in one rule is an error. Two rules for the same component of the same shader are an error too.

In the translated HLSL, the register becomes a `float4` of expressions:

```hlsl
float4 c7 = float4((asfloat(0x3A800000u) * g_ShadowScale), asfloat(0x3F004000u), asfloat(0x3F000000u), asfloat(0x40000000u));
```

## Texture Classes

Texture classes make [exact slots](#accuracy) faster. A fetch from an exact slot normally reads the format, the filters and the clamp modes from the fetch constant while the shader runs. A `[[texture_class]]` entry adds a shorter function for textures with one set of these properties. The shader selects the function at run time and uses the general function for all other textures. The results are identical bit for bit.

```toml
texture_class_limit = 4

[[texture_class]]
words = [0x0, 0x6, 0x0, 0x00A80D10, 0x0, 0x200]
slots = [0, 3]
```

| Key | Default | Meaning |
|---|---|---|
| `words` | required | The six words of a texture fetch constant that contain only the class bits. |
| `shaders` | every shader | The hashes or [names](#shader-names) of the shaders. |
| `slots` | every slot | The texture slots that the class applies to, from 0 to 31. |
| `allow_unused` | `false` | Accepts a run in which no shader fetches a 2D texture from a slot of the class. |

To get the words, read the fetch constant of a texture while the game runs. Combine each word with its class bits by a bitwise AND:

| Word | Class bits |
|---|---|
| 0 | `0x0007FFFC` |
| 1 | `0x0000043F` |
| 2 | `0x00000000` |
| 3 | `0x8FF81FFF` |
| 4 | `0x00000C03` |
| 5 | `0x000007F8` |

The other bits hold values such as the addresses, the pitch, the size, the exponent bias, the LOD bias, the mip level limits, the gradient bias and the border color. A word with one of these bits is an error. Two entries with the same words that share a shader and a slot are an error too.

A class has a function for a 2D fetch when all of these are true:

- The format is `8_8_8_8`.
- The texture has no layers.
- The magnification and minification filters are linear.
- The anisotropic filter is off.

A filter comes from the instruction when the instruction sets it, and from the class otherwise. A fetch without a function uses the general function, and the summary counts it. A fetch that a [compare rule](#compare-fetch) replaces uses no class.

The shader tests the classes in the order of the file. Each class makes the shader larger and increases its compile time. For each slot of a shader, `texture_class_limit` limits the number of classes, and the summary counts the fetches past the limit.

## Rule Checks

`shadergen` checks the layout against the shaders to find a wrong hash, register or slot. It prints one `error:` line for each problem and then fails. `shadergen build` and code generation write no shader cache in this case.

A run covers one shader or many. A run over a folder, or over a file that contains several shaders, has more checks. These problems are errors:

| Problem | Checked in | `allow_unused` accepts it |
|---|---|---|
| The file has an unknown key, an unknown placeholder or a brace without its closing brace | Every run | No |
| A rule lists a shader and changes nothing in it | Every run | Yes |
| A literal rule changes nothing for one of its components in a listed shader | Every run | Yes |
| A texture rule or class lists a shader that has no matching texture read in its slots | Every run | Yes |
| A compare rule finds more than eight fetches in one shader | Every run | No |
| A `[[vertex_input_override]]` lists an element that its shader never fetches | Every run | No |
| A rule lists a hash that no shader of the run has | Runs over several shaders | Yes |
| A rule changes nothing in the whole run | Runs over several shaders | Yes |
| A `[[vertex_input_override]]` has a hash that no shader of the run has | Runs over several shaders | No |
| No shader fetches an entry of the `[[vertex_input]]` table in the file | Runs over several shaders | No |

Set `allow_unused = true` on a rule that is meant to match nothing in some runs. The summary prints one line for each rule with the number of shaders and rewrites, and marks a rule that matched nothing as `unused`. For a texture class, a fetch without a function or past the limit counts as a use. A `[[value_texture]]` rule counts only the fetches that it scales, so a shader that reads its slots only as exact slots or with `getWeights` scales no fetch. For a shader that the rule lists, this is an error.

When `shadergen` refuses a listed shader, it prints the warning of the refusal and does not check what the rules change in that shader. The checks of `[[vertex_input_override]]` and of the whole run apply. For example, a rule that lists only refused shaders changes nothing in the whole run, which is an error in a run over several shaders.

## Shader Header {#names-the-header-provides}

Each translated shader includes the header in the `header` key. The reference header provides everything that the shaders need. Use your own header to add functions for [rules](#look-rules) or to replace functions of the SDK. The simplest project header includes the reference header and adds to it. This example defines the function and the value of the [shadow filtering example](#shadow-filtering-example). The function compares the depth without a filter:

```hlsl
#include "rexglue_shader.hlsli"

static const float g_ShadowScale = 2.0;

float shadowCompare(uint textureIndex, float2 uv, float reference)
{
    uint width;
    uint height;
    g_Texture2DDescriptorHeap[textureIndex].GetDimensions(width, height);
    int3 texel = int3(uv * float2(width, height), 0);
    float depth = g_Texture2DDescriptorHeap[textureIndex].Load(texel).x;
    return depth > reference ? 1.0 : 0.0;
}
```

Set the `header` key to the file name:

```toml
header = "my_shaders.hlsli"
```

`shadergen build` finds the header through the include folders of the [command line](cli.md#shadergen-build) or the [manifest](manifest.md#shaders).

The reference header consists of these files:

| File | Contents |
|---|---|
| `rexglue_shader_arithmetic.hlsli` | The constants, the alpha test and the arithmetic functions |
| `rexglue_shader_texture.hlsli` | The descriptor heaps and texture functions of fast and fetch constant slots |
| `rexglue_shader_exact_texture.hlsli` | The descriptor heaps and texture functions of exact slots |
| `rexglue_shader.hlsli` | Includes of the three files above |
| `rexglue_shader_xd3d.hlsli` | The default header with `base = "xd3d"`. It includes `rexglue_shader.hlsli` and declares the comparison sampler `g_ComparisonSampler`. A [full screen shader](#full-screen-shaders) of an XD3D renderer uses only its own section of this file. A [replacement shader](#replacement-shaders) includes this file too. |

With the default `header`, a shader includes only the files that it needs. To read the files, run `shadergen build` with `--emit-hlsl`, which writes them next to the translated shaders.

Your own HLSL can call the texture functions. The texture index must be the same for every vertex or pixel of a draw.

### Full Screen Shaders

A pixel shader for `DrawManager::DrawFullscreenPass` of the [XD3D renderer](../devices/xd3d.md) includes `rexglue_shader_xd3d.hlsli` for its bindings. Define `REX_FULLSCREEN_CONSTANTS` as the name of your constants struct before the include:

```hlsl
struct FooConstants
{
    float4 tint;
};
#define REX_FULLSCREEN_CONSTANTS FooConstants
#include "rexglue_shader_xd3d.hlsli"

float4 main(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target0
{
    Texture2D<float4> source = g_Texture2DDescriptorHeap[g_FullscreenTextureIndexes.x];
    return source.SampleLevel(g_SamplerDescriptorHeap[0], uv, 0.0) * g_FullscreenConstants.tint;
}
```

The header provides these names:

| Name | Contents |
|---|---|
| `g_FullscreenTextureIndexes` | The indexes of the four textures of the pass, a `uint4` |
| `g_FullscreenConstants` | The constants of the pass, of the type of your struct |
| `g_Texture2DDescriptorHeap`, `g_Texture3DDescriptorHeap`, `g_TextureCubeDescriptorHeap`, `g_Texture2DArrayDescriptorHeap` | The textures of each dimension |
| `g_SamplerDescriptorHeap` | The samplers. Index 0 filters linearly and index 1 selects the nearest texel. Both clamp the coordinates to the edge. |
| `g_ComparisonSampler` | The comparison sampler. It passes when the reference is less than the texel, filters linearly and clamps the coordinates to the edge. Use it only when `RenderDevice::HasComparisonSampler` returns true. |
| `rexFullscreenVertex` | The entry point of a vertex shader that covers the target |

Compile the pixel shader with DXC as DXIL for Direct3D 12 and as SPIR-V for Vulkan. The SPIR-V build needs the argument `-fvk-use-dx-layout`. The built-in vertex shader of a pass is DXBC on Direct3D 12, and Direct3D 12 cannot use it with a DXIL pixel shader. Compile `rexFullscreenVertex` as a second shader and set both in the `FullscreenPass`.

The example was not compiled.

### Replacement Shaders

A replacement shader is a vertex or pixel shader that you write for draws of the game. `ShaderManager::ReplaceShader` and `ShaderManager::CreateHostShader` of the [XD3D renderer](../devices/xd3d.md) take its bytecode. Define `REX_REPLACEMENT_SHADER` before you include `rexglue_shader_xd3d.hlsli`:

```hlsl
#define REX_REPLACEMENT_SHADER
#include "rexglue_shader_xd3d.hlsli"

void main(float4 position : SV_Position, float4 uv : TEXCOORD0, out float4 oC0 : SV_Target0)
{
    Texture2D<float4> source = g_Texture2DDescriptorHeap[g_Texture2DIndexes(0)];
    SamplerState state = g_SamplerDescriptorHeap[g_SamplerIndexes(0)];
    oC0 = source.Sample(state, uv.xy) * g_PixelConstants(5);
    rexAlphaTest(oC0.w);
}
```

The shader can use the names of the header and the [shared constants](#shared-constants) of your layout. The define adds these names, which have the same syntax on Direct3D 12 and Vulkan:

| Name | Contents |
|---|---|
| `g_VertexConstants(register)`, `g_PixelConstants(register)` | The [float constant](#constants-of-each-stage) of a register from 0 to 255, a `float4` |
| `g_Texture2DIndexes(slot)` | The index in `g_Texture2DDescriptorHeap` of the texture in a slot from 0 to 25 |
| `g_Texture3DIndexes(slot)` | The index in `g_Texture3DDescriptorHeap` for a 3D texture, or in `g_Texture2DArrayDescriptorHeap` for a stacked texture |
| `g_TextureCubeIndexes(slot)` | The index in `g_TextureCubeDescriptorHeap` |
| `g_SamplerIndexes(slot)` | The index in `g_SamplerDescriptorHeap` of the sampler of a slot |

A pixel shader follows these rules:

- Declare `SV_Position` first, followed by `TEXCOORD0` to `TEXCOORD15`, `COLOR0`, `COLOR1` and `FOG0`. Direct3D 12 matches them to the outputs of the vertex shader by their order. You can leave out the inputs after the last one that your shader reads.
- Run the [alpha test](#alpha-test) as in the example if the game uses it for these draws. The renderer has no alpha test of its own. `rexAlphaTest` writes to an output with the name `oC0`.
- For `ReplaceShader`, read each texture slot with the same [method](#accuracy-of-single-textures) as the shader of the game. In a fetch constant slot, call a `tfetch*FetchConstant` function in place of `Sample`.

A vertex shader follows these rules:

- Declare each input as a `uint4` with its [location](#vertex-inputs-of-the-xd3d-layout) for Vulkan and its semantic for Direct3D 12, such as `[[vk::location(5)]] uint4 uv : TEXCOORD0`. The semantic is the name of the element in capital letters.
- Convert each input to a `float4` with `rexDecodeVertexInput(rexVertexInputType(location), input)`.
- Write all outputs that a pixel shader of the game reads, in the order of the list above.
- Write the point size as the last output, a struct with the member `[[vk::builtin("PointSize")]] float size : PSIZE`. Draws of points, of rectangles and with clip planes need it.
- Apply the viewport scale and the half pixel offset last:

    ```hlsl
    oPos.xy = oPos.xy * g_PositionScale + g_PositionOffset * oPos.w;
    oPos.xy += g_HalfPixelOffset * oPos.w;
    ```

Compile the shader with DXC as DXIL for Direct3D 12 and as SPIR-V for Vulkan. Both builds need the argument `-HV 2021`, and a vertex shader for Vulkan needs `-fvk-invert-y`.

The examples were not compiled.

### Shader Header on Metal

Apple's compiler reads your header as Metal Shading Language, together with the translated shader. Code that you write for all three targets must be valid in both languages. Put code for one language inside `#ifdef __METAL_VERSION__`.

On Metal, the reference header places its functions, the functions of your header and the translated shader inside one struct, `rexProgram`. The translated shader closes the struct and adds the [stage functions](#functions-of-a-library) after it. This has these effects on your code:

- Your functions are member functions. They can call the functions of the SDK and read the heaps and the constants.
- A constant needs `REX_TABLE` in place of `static const`.
- An `out` parameter is `REX_OUT(type)`. See the macros below.
- An element of a texture heap of fast and fetch constant slots has the methods `Sample`, `SampleBias`, `SampleLevel`, `SampleGrad` and `CalculateLevelOfDetailUnclamped`. For every other operation, use its member `view`, which is the Metal texture.
- An element of a texture heap of exact slots has the methods `GetDimensions` and `Load`, and the member `view`.
- For a cube texture, `SampleGrad` converts the gradients with `rexCubeGradient`. If you call `sample` on the `view` of a cube texture with a `gradientcube` yourself, pass the result of `rexCubeGradient(location, gradientH, gradientV)`. An Apple M2 reads other components of a plain cube gradient than the direction of the face requires, and they differ between language standards.

This header is the Metal form of the example above:

```hlsl
#include "rexglue_shader.hlsli"

REX_TABLE float g_ShadowScale = 2.0;

float shadowCompare(uint textureIndex, float2 uv, float reference)
{
#ifdef __METAL_VERSION__
    texture2d<float> view = g_Texture2DDescriptorHeap[textureIndex].view;
    uint2 texel = uint2(uv * float2(view.get_width(), view.get_height()));
    float depth = view.read(texel, 0).x;
#else
    uint width;
    uint height;
    g_Texture2DDescriptorHeap[textureIndex].GetDimensions(width, height);
    int3 texel = int3(uv * float2(width, height), 0);
    float depth = g_Texture2DDescriptorHeap[textureIndex].Load(texel).x;
#endif
    return depth > reference ? 1.0 : 0.0;
}
```

The arithmetic file defines these macros for code that both compilers read:

| Macro | HLSL | Metal Shading Language |
|---|---|---|
| `REX_OUT(type)` | `out type` | `thread type&` |
| `REX_INOUT(type)` | `inout type` | `thread type&` |
| `REX_TABLE` | `static const` | `static constexpr constant` |
| `REX_NOINLINE` | `[noinline]` | `[[clang::noinline]]` |
| `REX_LOOP`, `REX_BRANCH`, `REX_FLATTEN`, `REX_UNROLL` | `[loop]`, `[branch]`, `[flatten]`, `[unroll]` | Nothing |

On Metal, it also defines the HLSL names that the translated shaders use and that Metal Shading Language lacks, such as `asuint`, `asfloat`, `mad`, `frac`, `lerp`, `ddx`, `ddy`, `firstbithigh` and `select` with the condition first. The macro `__spirv__` is defined, so code under `#ifdef __spirv__` applies to Metal too. Before the include of the header, a translated shader defines `REX_VERTEX_SHADER` or `REX_PIXEL_SHADER` for its stage.

### Replacing the Reference Header

A header that does not include the reference files must define the names that the translated shaders use. You can include the arithmetic file and define only the texture functions yourself.

Every shader can use these names of the arithmetic file:

| Name | Purpose |
|---|---|
| `REX_FLT_MAX` | The largest finite float. |
| `REX_OUT`, `REX_INOUT`, `REX_BRANCH`, `REX_NOINLINE`, `REX_LOOP`, `REX_TABLE` | Six of the [macros](#shader-header-on-metal) for code that both compilers read. The translated shaders and the texture files use them on every target. Each one that a header does not define gets its HLSL form, so a header for Direct3D 12 and Vulkan can omit them. A header for Metal must define them. |
| `g_PushConstants` | On Vulkan and Metal, a struct with one 64 bit address for each push constant member. Declare it before you include `shared_constants.hlsli`. |
| `shared_constants.hlsli` | The file with the [shared constants](#shared-constants). Include it in your header. |
| `g_Booleans(word)` | One 32 bit word of the bool constants. |
| `BOOL_BIT` | The macro that the `bool_macro` key names. |
| `rexAlphaTest(alpha)` | The [alpha test](#alpha-test). |
| `rexAddress` | Limits a rounded value to the range from -256 to 256 for the address register. |
| `rexPointSizeEighths` | Takes the bits of a [point size](#point-size) and its two limits, and returns the size in 1/8 pixel. |
| `cube` | The cube instruction. It returns the two face coordinates, twice the major axis and the face index. |

The shaders call `cube` with one argument, or with the four arguments `cube(value, negated, compare, twice)` for exact arithmetic. The arguments are:

| Argument | Value |
|---|---|
| `value` | The components of the operand, which supply the face coordinates |
| `negated` | The same components with the opposite sign |
| `compare` | The components with denormals replaced by zero, which select the face |
| `twice` | Twice the first three components, which supply twice the major axis |

The arithmetic functions take and return either floats or the bits of floats as `uint`:

| Functions | Purpose |
|---|---|
| `rexMax`, `rexMin` | Return the larger or the smaller operand. |
| `rexRcp`, `rexRsq`, `rexLog`, `rexExp` | Return the result of the host GPU, limited to finite floats. An infinity becomes the largest finite float of its sign, and a NaN the lowest finite float. |
| `rexRcpc`, `rexRsqc` | Limit an infinite result to the largest finite float of its sign. |
| `rexLogc` | Returns the lowest finite float for a result of negative infinity. |
| `rexRcpf`, `rexRsqf` | Return 0 for an infinite result. |
| `rexAddBits`, `rexMulBits`, `rexMadBits`, `rexFrcBits`, `rexDot2Bits`, `rexDot3Bits`, `rexDot4Bits` | Calculate as the console does, on the bits of floats. |
| `rexFloat16DecodeBits` | Converts the bits of a 16 bit float to the bits of a 32 bit float as the console does. |
| `rexFlushBits`, `rexFlush` | Replace a denormal with a zero of the same sign before a compare. |
| `rexSaturateBits`, `rexSaturate` | Limit a result to the range from 0 to 1. |
| `rexRcpBits`, `rexRsqBits`, `rexSqrtBits`, `rexLogBits`, `rexExpBits` | Take the bits of the operand and of the host result, and return the bits of the console result. |
| `rexLimitInfinityBits`, `rexLimitNegativeInfinityBits`, `rexZeroInfinityBits` | Replace an infinity for the `c` and `f` forms of `rcp`, `rsq` and `log`. |

A header that replaces the arithmetic file for the `metal` target must also provide the following. Include the arithmetic file if you can, because it provides all of it.

- The header opens `struct rexProgram` with `{` and does not close it. All names of the tables on this page are members of the struct.
- `PushConstants` is a struct outside `rexProgram` with one `ulong` for each address of the [address buffer](#metal-addresses). `g_PushConstants` is a member of `rexProgram` with this type.
- Each descriptor heap of [Host Textures](host-textures.md) is a member of `rexProgram` with a member `buffer`. The stage function assigns the address of its heap argument to `buffer`. The types of the heap arguments are declared outside `rexProgram`. They are `rexTexture2DHeapBuffer`, `rexTexture3DHeapBuffer`, `rexTextureCubeHeapBuffer`, `rexTexture2DArrayHeapBuffer` and `rexSamplerHeapBuffer`, and for exact slots `rexExactTexture2DHeapBuffer`, `rexExactTexture3DHeapBuffer` and `rexExactTexture2DArrayHeapBuffer`. The cube heap of exact slots has the 2D array type.
- The HLSL names in [Shader Header on Metal](#shader-header-on-metal) are defined.

Shaders with texture instructions use these names too. `*` stands for `1D`, `2D`, `3D` or `Cube`:

| Names | Purpose |
|---|---|
| `rexTextureFetch`, `REX_TEXTURE_FETCH(slot)` | The type of a texture fetch constant, and the macro that loads one. |
| `tfetch*`, `tfetch*Bias`, `tfetch*Level`, `tfetch*Grad` | Fetches from fast slots. They take the texture index, the sampler index and the normalized coordinate, then the LOD bias, the level or the gradients. The 3D functions take the fetch constant before the coordinate. |
| `tfetch*FetchConstant` | Fetches from fetch constant slots. They take the texture index, the sampler index, the fetch constant, the coordinate and the fields of the instruction. |
| `tfetch*Exact` | Fetches from exact slots, with the arguments of `tfetch*FetchConstant`. |
| `getWeights*` | Filter weights, with the same arguments without the two indexes. |
| `getCompTexLOD*`, `getCompTexLOD*Exact` | The computed LOD for slots that are not exact, and for exact slots. |
| `getGradients` | The gradients of a coordinate. |
| `rexGetHostCoordinate*` | The normalized coordinate of a fast fetch that has a texel offset or an unnormalized coordinate. |
| `rexGetHostWeightsCoordinate*` | The coordinate that `getWeights*` takes for a fetch constant slot. |
| `rexGradients` | The type that holds the gradients for a [texture LOD](#texture-lod). |
| `rexGetQuadGradients`, `rexGetHostGradients`, `rexGetHostCubeGradients`, `rexGetHostCubeRegisterGradients`, `rexGetHostTexelGradients1D`, `rexGetHostTexelGradients2D`, `rexGetHostTexelGradients3D`, `rexScaleHostGradients`, `rexMakeGradients`, `rexMakeTexelGradients` | Functions that return a `rexGradients`. |
| `REX_TEXTURE_CLASSES`, `rexFetchAnyClass` | The macro that turns on [texture classes](#texture-classes), and the general fetch function that they need. Without the macro, every 2D fetch from an exact slot calls `tfetch2DExact`. |

The 3D functions read stacked and 3D textures. If the dimension of the instruction differs from the dimension in the fetch constant, a fetch from an exact or fetch constant slot returns 0. A fetch from a fast slot reads the view for the dimension of the instruction.

## Fetch Constant Reads

Your renderer can leave out `g_TextureFetchConstants` for shaders that do not read it. Shaders read the fetch constant of a slot in these cases:

- Every fetch, `getWeights` and `getCompTexLOD` instruction of an exact or a fetch constant slot
- Every `getCompTexLOD` instruction of a fast slot
- A fetch from a fast slot that has one of these properties:
    - It is a 3D fetch. The fetch constant selects between a 3D and a stacked texture.
    - It has a texel offset.
    - It has an unnormalized coordinate.
    - It is a cube fetch with `UseRegisterGradients`.

## Arithmetic

The keys `vertex_math` and `pixel_math` in the [`[accuracy]`](#accuracy) table select how a shader calculates.

With `"exact"`, the results are those of the console:

- Sums, products, dot products, `frc`, `dst` and the set predicate operations match the console bit for bit.
- A product with a factor of zero is zero, even if the other factor is an infinity or a NaN.
- Compares, `max`, `min` and `max4` read a denormal operand as zero. With a NaN operand, `max4` selects the same component as the console.
- The absolute value and the negation of an operand change only its sign bit.
- A saturated NaN remains a NaN.
- `rcp`, `rsq`, `sqrt`, `log` and `exp` match the console for zeros, infinities, NaNs and powers of two. Other results come from the host GPU and can differ in the last bits.

With `"fast"`, the shader uses the float operations of the host GPU. The results differ from the console in these cases:

- The host GPU determines the rounding and the treatment of denormals.
- When one operand of `max` or `min` is a NaN, the result is the other operand on Direct3D 12 and the second operand on Vulkan.
- `rcp`, `rsq`, `log` and `exp` return the result of the host GPU. An infinite result becomes the largest finite float of its sign, and a NaN the lowest finite float. A shader that normalizes a zero vector gets a zero vector, as on the console.
- The product of zero and an infinity or a NaN is a NaN. On the console it is zero.

An infinity or a NaN can come from a constant, a vertex, a texture or a sum or product that is too large for a float. In a fast shader it can spread through the other calculations and show as black or missing pixels. Select `"exact"` for the stage of such a shader.

Two vertex shaders that calculate the position in the same steps give the same position, with either value. The depth test of a second pass over a surface needs this. The position can differ between shaders that read a texture for it.

These rules apply with both values:

- When a scalar operation has a predicate and the predicate fails, the operation writes the previous scalar result. A saturated scalar operation writes the saturated value to the previous scalar.
- `mulsc`, `addsc` and `subsc` read the register for both operands when the constant and the register use the same component.

## Control Flow

The translated HLSL uses `if`, `else` and `for` when the jumps and loops of the original shader nest. Other shaders, such as one with a jump backwards, become a `while` loop over a `switch`. The results are the same.

**Kill instructions.** A kill instruction in a pixel shader discards the pixel. It has no effect when earlier code has written the whole color and the shader has no other output and no later color write. A kill instruction in a vertex shader has no effect.

**Conditions in vertex shaders.** The console evaluates a conditional block, jump or loop exit once for a group of 64 vertices. It runs a block when the condition is true for any vertex of the group, and takes a jump or a loop exit when the condition is true for every vertex. The translated shader decides for each vertex. The results differ when the vertices of a group have different conditions and the instructions in the block have no predicate.

**Loops.** The low byte of the loop constant is the number of iterations, the second byte the start address and the third byte the step. The loop address is the start plus the step times the iteration.

## Texture LOD

The LOD (level of detail) of a texture fetch selects the mip level. It is the sum of the parts that the instruction uses:

| Part | Used by |
|---|---|
| The LOD of the coordinate gradients between neighboring pixels | A pixel shader fetch with `UseComputedLOD` and without `UseRegisterGradients` |
| The LOD of the gradient registers | A fetch with `UseComputedLOD` and `UseRegisterGradients` |
| The LOD register | A fetch with `UseRegisterLOD` |
| The LOD bias of the instruction | Every fetch |
| The LOD bias of the fetch constant | Every fetch. For a fast slot, the [sampler](host-textures.md#samplers-of-fast-and-fetch-constant-slots) applies it. |

The mip level limits of the fetch constant and the level count of the view then limit the LOD. For an [exact slot](#accuracy), the shader computes the LOD in the steps of the console. For the other slots, the host GPU computes the LOD of the gradients, except in a 2D fetch with a point or linear filter of its own, where the shader computes it.

The filters and the anisotropy of an exact slot come from the instruction when it sets them, and from the fetch constant otherwise. For the other slots, they come from the sampler, except for the [filters of an instruction that these slots accept](host-textures.md#samplers-of-fast-and-fetch-constant-slots).

The gradients and registers follow these rules:

- `setTexLOD` writes the LOD register, and `setGradientH` and `setGradientV` write the gradient registers. Each register keeps its value until the end of the vertex or pixel. The LOD register starts at 0 and the gradient registers at 131008.
- A vertex shader has no neighboring pixels. The gradients of a fetch with `UseComputedLOD` are 0 unless the instruction uses the gradient registers.
- A pixel shader computes the gradients before it tests the predicate of the fetch. A cube fetch from a fast slot reads the texture before the test, even for a pixel whose predicate fails.
- In a block under a predicate, or in a loop or jump that differs between neighboring pixels, a neighbor can hold another coordinate. The LOD is undefined there.

## Device Requirements {#host-requirements}

On Vulkan, the shaders read constants through 64 bit addresses and index arrays of descriptors. The device needs these features:

- Buffer device address
- Descriptor indexing with runtime descriptor arrays
- 64 bit integers in shaders (`shaderInt64`)

On Direct3D 12, the shaders index the descriptor heaps as unbounded tables.

On Metal, the shaders read constants through 64 bit addresses and index argument buffers that hold resource IDs. The device must support the GPU family `MTLGPUFamilyMetal3`, and the system must be macOS 13 or iOS 16, or newer.

[Host Textures](host-textures.md) lists the descriptor heaps with their sets, spaces and buffer indexes. [Vertex Buffer Reads](#vertex-buffer-reads) has the heap of the vertex buffers.

## Unsupported Features {#what-the-back-end-does-not-translate}

### Refused Shaders

`shadergen` refuses a shader that it cannot translate. It prints a warning that names the feature and continues with the next shader. These features are not supported:

- Memory export, call and return
- Dynamic register indexing
- `getBCF`, `getGradients` in a vertex shader, and `getCompTexLOD` without `UseComputedLOD`
- A write to the edge flag or kill vertex export
- A mini fetch that reads outside the words that its full fetch reads
- An arithmetic operand from a fetch constant
- Two constants that overlap when neither contains the other
- A vertex fetch without a vertex element in the shader file, or a vertex element or interpolator with an unknown usage

A change to the layout can make these shaders work:

| Reason for the refusal | Solution |
|---|---|
| A fast or fetch constant slot has an instruction that sets a filter or the anisotropy. The mip filter base map, the same point or linear filter for magnification and minification of a 2D texture and the `getWeights` instruction are accepted. | List the slot in [`[[exact_texture]]`](#accuracy). |
| A fast or fetch constant slot has a `getCompTexLOD` in a vertex shader or with `UseRegisterGradients`. | List the slot in `[[exact_texture]]`. |
| A texture slot is past the end of the index tables, which is slot 16 and above by default. | Increase `descriptor_table_bytes`. |
| `g_TextureFetchConstants`, `g_ExactTextureIndexes` or `g_VertexElements` is missing or has too few rows. | Add the entry or increase its `count` in the [shared constants](#shared-constants). |
| A [vertex buffer read](#vertex-buffer-reads) uses an element at a location above 31. | Give the element a lower location. |
| A loop constant has no literal. | Set [`loop_constant_expression`](#keys). |
| A vertex element is missing from the table or has another format. | Correct the [`[[vertex_input]]`](#vertex-inputs) table or add an [override](#per-shader-override). |
| An interpolator is missing from the list. | Add an [`[[interpolator]]`](#interpolators) entry. |
| A pixel shader has a relative constant read, and the constant blocks of both stages have the same register or name. | Use different values in the [float constant tables](#constants-of-each-stage). |

### Draw States Without Support

The console applies some draw states outside the shader. The translated shaders do not support the following states. Refuse a draw that uses one of them:

- A position format other than the viewport transform, such as `1 / w` or a position that was divided by w before the export
- User clip planes
- The point and line parameters of the pixel parameter register
- The z and w components of the pixel parameter register. On the console they hold two vertex weights of a triangle, and in the translated shader they are 0.
- The vertex serial number in r2, which the `gen_index_vtx` field of `SQ_PROGRAM_CNTL` turns on
- Flat shading and alpha to mask
