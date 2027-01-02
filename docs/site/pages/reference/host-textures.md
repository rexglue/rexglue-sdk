# Host Textures

A renderer that uses shaders from [`shadergen`](cli.md#shadergen-build) creates the textures of the game on the host GPU. This page explains which textures, views and samplers the shaders expect, and how to convert the texture data in console memory. It applies to shaders that use the [reference header](shader-layout.md#names-the-header-provides).

The Xbox 360 GPU reads the properties of each texture from a texture fetch constant. The constant consists of six 32 bit words with the address, size, format, filters and other properties of the texture. The GPU has 32 of these constants, and each one is a texture slot.

## Choosing a Method

The shaders can read a slot by one of three methods. You select the method in the [layout file](shader-layout.md#accuracy):

| Method | What the shader reads | Results | Cost |
|---|---|---|---|
| Fast, the default | A view with float values, through a sampler | Those of the host sampler, with [these differences](#differences-of-fast-and-fetch-constant-slots) from the console | One sample instruction |
| Fetch constant | A view with float values, through a sampler. The shader applies the properties of the fetch constant that a host sampler does not have. | Closer to the console | More instructions |
| Exact | A view of the stored bits as unsigned integers, without a sampler | The texel, the filters and the mip level of the console | Many more instructions |

Start with fast slots. Select another method for single slots when a texture looks wrong or a fast slot does not support it.

For every texture of a draw, copy the six words of the fetch constant to [`g_TextureFetchConstants`](shader-layout.md#shared-constants). You can leave this out for shaders that [read no fetch constant](shader-layout.md#fetch-constant-reads). The other steps depend on the method. A texture that shaders read by more than one method needs a view for each method.

## Texture Dimensions {#dimensions}

These rules apply to all methods:

- A 1D texture is a 2D view with the height 1. If a 1D texture is wider than the 2D limit of the host, your renderer has to refuse the draw, which means that it skips the draw and reports it.
- A stacked texture is a 2D texture with layers. It is a 2D array on the host, with one array layer for each layer. A 2D instruction can read it through a 2D view of layer 0.
- The faces of a cube texture have the order of the face index that the `cube` instruction returns. The faces 0 to 5 are +x, -x, +y, -y, +z and -z.

## Fast and Fetch Constant Slots

For each texture of these slots:

1. Create a texture in a host format that gives the values of the console format. Fill it with the untiled data.
2. Create a [view](#views-of-fast-and-fetch-constant-slots) and a [sampler](#samplers-of-fast-and-fetch-constant-slots) in the descriptor heaps.
3. Write the index of the view to the [table](shader-layout.md#shared-constants) for its dimension in the shared constants. Write the index of the sampler to the fourth table.

The vertex and pixel shader of a draw share the indexes of a slot. If a slot is fast in one shader and a fetch constant slot in the other, list it in [`[[fetch_constant_texture]]`](shader-layout.md#accuracy) for both shaders.

The field `fetch_constant_textures` of the [shader cache](cli.md#shader-cache) entry lists the fetch constant slots of a shader. Bit n is set for slot n.

### Descriptor Heaps {#heaps-of-fast-and-fetch-constant-slots}

| Texture | Heap | View | Direct3D 12 | Vulkan | Metal |
|---|---|---|---|---|---|
| 1D and 2D | `g_Texture2DDescriptorHeap` | 2D | `t0, space0` | Set 0, binding 0 | Buffer 1 |
| 3D | `g_Texture3DDescriptorHeap` | 3D | `t0, space1` | Set 1, binding 0 | Buffer 2 |
| Stacked, read by a 3D instruction | `g_Texture2DArrayDescriptorHeap` | 2D array | `t0, space4` | Set 1, binding 1 | Buffer 4 |
| Cube | `g_TextureCubeDescriptorHeap` | Cube | `t0, space2` | Set 2, binding 0 | Buffer 3 |
| Samplers of all textures | `g_SamplerDescriptorHeap` | | `s0, space3` | Set 3, binding 0 | Buffer 5 |

The Metal column has the default buffer indexes of the [`[metal]`](shader-layout.md#metal) table. See [Metal](#metal) for the heaps of this target.

### Views {#views-of-fast-and-fetch-constant-slots}

Create the view with these properties:

- The format gives unsigned components from 0 to 1 and signed components from -1 to 1.
- The components are in the order of the swizzle of the fetch constant, including its constants 0 and 1.
- The view starts at level 0 and ends at the highest mip level limit of the fetch constant.

Sign modes and the exponent bias depend on the method:

| Field of the fetch constant | Fast slot | Fetch constant slot |
|---|---|---|
| Gamma sign mode | The view returns the linear value, for example through an sRGB format. | The view returns the stored value, and the shader converts the filtered value. |
| Biased sign mode | The view returns the value from -1 to 1. | The view returns the unsigned value, and the shader converts the filtered value. |
| Exponent bias | The view returns the value with the bias. | The view returns the value without the bias, and the shader applies it. |

If the host has no format for such a value, convert the texture data or list the slot in `[[fetch_constant_texture]]`. The XD3D renderer converts `8` textures with the gamma sign mode, as its [limits](../devices/xd3d.md#limits) describe. For a [value slot](#value-slots), the view can return the stored value instead, and the rows of the slot give the biased value, the integer and the exponent bias.

### Value Slots

A slot that a [`[[value_texture]]`](shader-layout.md#value-textures) entry marks is a value slot. Its fetches calculate `sample * scale + offset`, and return the limit where the result is below the limit, with the three rows of the slot in the shared constant `g_TextureValues`. Row 3n holds the scale of slot n for the four components of the result, row 3n + 1 the offset and row 3n + 2 the limit.

Write the rows of every slot that the constant holds before each draw:

- For a texture whose view returns the value of the console, and for a slot without a texture, write the scale 1, the offset -0 and the limit negative infinity. The fetch then returns the bits of the sample. Do not leave the rows at 0, because the fetch then returns 0.
- For any other texture, write the rows that convert the sample of your view. The table shows the rows for a view that returns the stored number n of b bits as `n / (2^b - 1)`. E is 2 to the power of the exponent bias.

| Component of the fetch constant | Scale | Offset | Limit |
|---|---|---|---|
| Unsigned fraction | E | -0 | Negative infinity |
| Unsigned integer | `(2^b - 1) * E` | -0 | Negative infinity |
| Biased fraction | `(2^b - 1) / (2^(b-1) - 1) * E` | `-2^(b-1) / (2^(b-1) - 1) * E` | -E |
| Biased integer | `(2^b - 1) * E` | `-2^(b-1) * E` | Negative infinity |

A component that the swizzle of the fetch constant sets to 0 or 1 gets the rows 1, -0 and negative infinity. On a fetch constant slot, the shader applies the biased sign mode, the gamma sign mode and the exponent bias before the rows. The rows of such a slot hold only what the shader does not apply. This is the scale of an unsigned integer and an exponent bias that the fetch constant does not hold, such as that of a render target.

The rows apply to the filtered sample. The results have these bounds:

- An unsigned integer is exact when the host returns the correctly rounded `n / (2^b - 1)`.
- A biased integer is exact when the host multiplies and adds in two steps. With a fused multiply and add, a 16 bit value differs by up to 0.002.
- A biased fraction of an 8 bit component is within 0.000031 of the console value. The stored numbers 0 and 1 give -1, and 255 gives 1. The stored number 128 gives about 2^-23, where the console gives 0.
- For a block format such as DXT1 or DXT4/5, the host returns the interpolated colors without rounding. The console rounds them to 8 bits first. A biased fraction can differ from the console by up to 0.004.

### Samplers {#samplers-of-fast-and-fetch-constant-slots}

The clamp modes of the fetch constant map to these address modes of the host:

| Clamp mode | Fast slot | Fetch constant slot |
|---|---|---|
| 0 | Repeat | Repeat |
| 1 | Mirrored repeat | Mirrored repeat |
| 2 | Clamp to edge | Clamp to edge |
| 3 | Mirror clamp to edge | Mirror clamp to edge |
| 4 | Clamp to edge | Border |
| 5 | Mirror clamp to edge | Border |
| 6 | Border | Border |
| 7 | Border | Border |

For modes 4, 5 and 7 of a fetch constant slot, the shader limits the coordinate itself.

Set the other sampler states as follows:

| Sampler state | Value |
|---|---|
| Filters, anisotropy and border color | The values of the fetch constant |
| Lowest level (`MinLOD`, `minLod`) | The lowest mip level limit of the fetch constant |
| Highest level (`MaxLOD`, `maxLod`) | The highest mip level limit of the fetch constant |
| LOD bias of a fast slot | The LOD bias of the fetch constant |
| LOD bias of a fetch constant slot | 0. The shader adds the bias of the fetch constant. |

The shader adds the LOD bias of the instruction for both methods.

When the mip filter field of the fetch constant is 2 (base map), the GPU reads only one level. The sampler then needs other limits:

| Limit | Value when the mip filter is base map |
|---|---|
| Lowest level | 0 for a texture with a base address other than 0. Otherwise, the lowest mip level limit. |
| Highest level | 0 with an anisotropic filter and 0.25 with any other filter, but never less than the lowest level |

A slot has one sampler. `shadergen` refuses a shader in which an instruction sets its own filter or anisotropy for one of these slots. The message names the slot to list in [`[[exact_texture]]`](shader-layout.md#accuracy). These settings of an instruction are accepted:

- The mip filter base map.
- The same point or linear filter for magnification and minification of a 2D texture. The shader reads the centers of one or four texels, where every filter gives the value of that texel. In a texture with mip levels and a linear mip filter, the second level is filtered. A fast slot can blend texels when its fetch constant has a LOD bias or a mip level limit. List the slot in [`[[fetch_constant_texture]]`](shader-layout.md#accuracy) to prevent this.

### Unsupported Textures

Fast and fetch constant slots do not support the following textures. List their slots in `[[exact_texture]]`, or refuse the draw:

- Textures with both signed and unsigned components
- Textures with the integer number format, except in a [value slot](#value-slots)
- Textures that store a border
- `16_16_16_16_FLOAT`, `16_16_FLOAT` and `16_FLOAT` textures with values above 65504, which the console reads as finite numbers. You can convert them to 32 bit floats instead.

### Differences from the Console {#differences-of-fast-and-fetch-constant-slots}

The results of both methods differ from the console in these cases:

- The weights of a filter have the precision of the host GPU.
- The host GPU computes the LOD of implicit gradients and the anisotropic filter. For a 2D fetch with a point or linear filter of its own, the shader computes the LOD, and no anisotropic filter applies.
- A cube map filter blends across the edges of the faces.
- A stacked texture has no filter between its layers.
- A 3D texture has one filter for all three axes.
- A texel offset counts texels of level 0 at every mip level.

Fast slots have these further differences:

- The coordinate has the precision of the host. The console cuts it to 64ths of a texel.
- With clamp modes 4 and 5, the edge of the texture does not blend with the border color. With clamp mode 7, a negative coordinate reads the border color.
- Across the layers of a stacked texture, clamp mode 1 repeats the layers without mirroring them. Modes 2 to 7 read the first or last layer for a coordinate outside the texture, never the border color.
- A fetch does not return 0 when the texture has another dimension than the instruction.

Fetch constant slots have these further differences:

- The gamma curve applies after the filter. The console applies it to each texel and rounds the result.
- With clamp modes 5 and 7, a negative coordinate at the edge of a texel can select the neighboring texel.

## Exact Slots

For each texture of an exact slot:

1. Create a texture with the [view format](#view-formats) for its console format.
2. Fill it with the [byte swapped and untiled data](#texture-data) of each [mip level](#mip-levels). If the texture stores a [border](#textures-with-a-border), include it.
3. Write the index of the view to [`g_ExactTextureIndexes`](shader-layout.md#shared-constants).

`g_ExactTextureIndexes` holds three tables with one index for each slot. The first is for 1D and 2D textures, the second for 3D and stacked textures and the third for cube textures.

### Descriptor Heaps {#heaps-of-exact-slots}

| Texture | Heap | View | Direct3D 12 | Vulkan | Metal |
|---|---|---|---|---|---|
| 1D and 2D | `g_ExactTexture2DDescriptorHeap` | 2D | `t0, space5` | Set 0, binding 1 | Buffer 6 |
| 3D | `g_ExactTexture3DDescriptorHeap` | 3D | `t0, space6` | Set 1, binding 2 | Buffer 7 |
| Stacked, read by a 3D instruction | `g_ExactTexture2DArrayDescriptorHeap` | 2D array | `t0, space8` | Set 1, binding 3 | Buffer 9 |
| Cube | `g_ExactTextureCubeDescriptorHeap` | 2D array of six faces | `t0, space7` | Set 2, binding 1 | Buffer 8 |

A shader with an exact slot references all four heaps, even if it reads only one. Bind all of them. On Metal, such a shader also references the five heaps of fast and fetch constant slots.

### View Formats

The array `kTextureViews` in [`shared_constants.h`](shader-layout.md#generated-files) holds the view format of each console format. Use the format number in the fetch constant as the index. Each entry has these members:

| Member | Meaning |
|---|---|
| `dxgi_format`, `vulkan_format` | The host format as a `DXGI_FORMAT` and a `VkFormat` value. The array has no Metal format. On Metal, use the `MTLPixelFormat` with the same components as `vulkan_format`. |
| `unit_width`, `unit_height` | The width and height in texels of one element of the view |
| `stored_bytes` | The size of one element in console memory |
| `view_bytes` | The size of one element in the view |

One element holds the following texels:

| Console format | Texels in one element |
|---|---|
| Block formats, such as `DXT1` | A block of 4 by 4 texels |
| Formats that share a 32 bit word between texels | A row of texels |
| All other formats | One texel |

To get the size of level 0, divide the size of the texture by the size of an element and round up.

Two groups of formats need special treatment:

- `32_32_32_FLOAT` has 12 stored bytes and a view with 16 bytes. The shader does not read the last four.
- The formats 13, 21, 62 and 63 have 0 stored bytes. Fill their views with zeros.

### Texture Data

First, swap the bytes of each 32 bit word by the endian field of the fetch constant. The swap applies to whole words for every format, including formats with 8 and 16 bit texels:

| Endian field | Source of bytes 0 to 3 of a word |
|---|---|
| 0 | 0, 1, 2, 3 |
| 1 | 1, 0, 3, 2 |
| 2 | 3, 2, 1, 0 |
| 3 | 2, 3, 0, 1 |

Then copy the data from the tiled layout of the console to plain rows. The header `rex/xenos/texture.h` has functions for this work:

| Function | Purpose |
|---|---|
| `GetGuestTextureLayout` | Returns the place, the row pitch and the size of each mip level. Linear textures in the interlaced formats use only every second row of memory. For these textures, the pitch is the distance between two rows that are used. |
| `CopySwapBlock` | Copies data and swaps its bytes. |
| `Untile` | Copies a region of a tiled 2D texture to rows. |
| `GetTiledOffset3D` | Returns the offset of a block in a tiled 3D texture. |
| `GetPackedMipOffset` | Returns the position of a level in the packed mip tail. |

### Mip Levels

Level i of the view holds level i of the texture. Its width and height are those of level 0 shifted right by i, and at least one texel. A shader cannot read levels past the level count of the view.

Small levels can share one block of memory, the packed mip tail:

- If the fetch constant has packed mips, the mip tail contains all levels from `packed_level` in the result of `GetGuestTextureLayout` up.
- If `packed_level` is 0, the tail is at the base address and the mip address has no effect.
- A texture without a mip address has only one level, unless `packed_level` is 0.

You can leave some levels empty:

- Shaders read no level outside the mip level limits of the fetch constant.
- Shaders do not read level 0 of a texture without a base address when the highest level is above 0.

#### Block Formats

On the host, the mip chain of a view ends when both sides have one element. On the console, it continues until both sides have one texel. For a format with several texels in an element, the last levels need a larger view:

1. Round the width and height of level 0 in elements up to a power of two.
2. Give the longer side at least 2 to the power of the highest level elements.

For example, a 64 by 64 `DXT1` texture with seven levels needs a view of 64 by 16 elements. In a view of 16 by 16 elements, the chain ends at level 4, and a fetch of level 5 or 6 reads level 4.

### Textures with a Border

If `border_size` in the fetch constant is 1, the texture stores a border of one texel on each side. The shader reads these texels in place of the border color, and the view contains them too. The base address points to the first border texel. The size in the fetch constant does not include the border.

| Texture | Axes with a border |
|---|---|
| 1D | x |
| 2D and stacked | x and y |
| 3D | x, y and z |

The texels are in this order:

- Element 0 of an axis is the border before the texture. Texel i of the texture is element i + 1. The border after the texture follows the last texel.
- Each mip level has its own border. Level i holds max(size >> i, 1) + 2 texels on an axis with a border.
- The slices of a 3D or stacked texture are (height + 2) rows apart in console memory, rounded up to a multiple of 32. The first slice of a 3D texture is a border slice.

The levels of a view halve in size, which leaves too little room for the border of a small level. Give each axis of level 0 the largest value of (max(size >> i, 1) + 2) << i over all levels. For example, a 16 by 16 texture with four levels needs a view of 32 by 32. The shader does not read the elements that remain empty.

## Shading Rate and Gradients {#draw-state}

The LOD of a pixel shader fetch comes from the coordinates of neighboring pixels. See [Texture LOD](shader-layout.md#texture-lod).

- Do not use variable rate shading or sample rate shading. They change which pixels are neighbors, and the LOD of implicit gradients becomes wrong.
- At the edge of a primitive, a pixel of an exact slot computes its gradient with a coordinate that the host extends past the edge.

## Metal

The shaders of the [`metal` target](shader-layout.md#metal) read the same textures, views and samplers as on the other hosts. Each descriptor heap is an [argument buffer](shader-layout.md#metal-heaps) that contains an array of textures or samplers. The arrays have these element types:

| Heap | Element type |
|---|---|
| `g_Texture2DDescriptorHeap` | `texture2d<float>` |
| `g_Texture3DDescriptorHeap` | `texture3d<float>` |
| `g_Texture2DArrayDescriptorHeap` | `texture2d_array<float>` |
| `g_TextureCubeDescriptorHeap` | `texturecube<float>` |
| `g_SamplerDescriptorHeap` | `sampler` |
| `g_ExactTexture2DDescriptorHeap` | `texture2d<uint>` |
| `g_ExactTexture3DDescriptorHeap` | `texture3d<uint>` |
| `g_ExactTexture2DArrayDescriptorHeap`, `g_ExactTextureCubeDescriptorHeap` | `texture2d_array<uint>` |

Create the views and samplers as follows:

- Apply the swizzle of the fetch constant with a texture view, which `newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:` creates.
- Create each sampler state with `supportArgumentBuffers`.
- Call `useResource:usage:stages:` for each view that a draw can read.

Metal differs from the other hosts in these cases:

- A Metal sampler has only three border colors, which are transparent black, opaque black and opaque white. A fast or fetch constant slot cannot use another border color of a fetch constant. List such a slot in [`[[exact_texture]]`](shader-layout.md#accuracy), or accept the nearest of the three colors.
- Metal has one form of the screen space derivatives, `dfdx` and `dfdy`. The shaders use it for the fine and the coarse derivatives.
- Metal does not report the precision of the filter weights. A test on an Apple M2 found 8 bits for the weight between two texels and 6 bits for the weight between two mip levels.

## Results Not Confirmed on the Console

The rules of exact slots come from tests on a console. The following cases use the same rules, but no console test confirms them:

- Cube textures with unnormalized coordinates or a border color other than 0
- Anisotropy in a vertex shader fetch without `UseComputedLOD`
- Blends between layers, for formats other than `8_8_8_8` and `32_FLOAT`
- Stacked and 3D textures with more than one mip level or with anisotropy
- 1D textures with more than one mip level, and with bilinear filters for formats other than `8_8_8_8`
- Blends of two mip levels for signed, gamma, packed, 32 bit fixed point and block formats
- Anisotropy together with a blend of two mip levels, for formats other than unsigned `8_8_8_8`
- Textures with a border, for formats other than `8_8_8_8` and for cube textures
- The 1 bit formats and `32_32_32_FLOAT`
- Formats 13, 21, 62 and 63, whose results on the console differ between runs
- Tiled textures and mip levels of the interlaced formats
- Gradients at the edge of a primitive
