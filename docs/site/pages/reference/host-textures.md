# Host Textures

This page lists what the host provides for the textures of [`shadergen`](cli.md#shadergen-build) shaders that use the reference header.

A slot is one of the texture fetch constants of a shader. The [layout](shader-layout.md#accuracy) selects how a shader reads each slot:

| Slot | What the shader reads | Results |
|---|---|---|
| Fast, the default | A view with float results through a sampler of the host | Close to the console, with [these differences](#differences-of-fast-slots) |
| Exact | A view of the stored bits as unsigned integers, without a sampler | The texel, the filters and the mip level of the console |

A fetch from an exact slot has many more instructions than one from a fast slot.

For every texture of a draw, the host copies the six words of the fetch constant to [`g_TextureFetchConstants`](shader-layout.md#shared-constants). The other steps depend on the slot. A texture that shaders read from both a fast and an exact slot needs both views.

## Fast Slots

For each texture of a fast slot the host does the following:

1. Creates a texture with a host format that gives the values of the console format, and fills it with the untiled data.
2. Creates a [view](#views-of-fast-slots) and a [sampler](#samplers-of-fast-slots).
3. Writes the index of the view into the [table](shader-layout.md#shared-constants) of its dimension, and the index of the sampler into the fourth table.

### Heaps of Fast Slots

| Dimension of the instruction | Heap | View | Direct3D 12 | Vulkan |
|---|---|---|---|---|
| 1D and 2D | `g_Texture2DDescriptorHeap` | 2D | `t0, space0` | set 0, binding 0 |
| 3D, for a 3D texture | `g_Texture3DDescriptorHeap` | 3D | `t0, space1` | set 1, binding 0 |
| 3D, for a stacked texture | `g_Texture2DArrayDescriptorHeap` | 2D array | `t0, space4` | set 1, binding 1 |
| Cube | `g_TextureCubeDescriptorHeap` | Cube | `t0, space2` | set 2, binding 0 |
| All, the samplers | `g_SamplerDescriptorHeap` | | `s0, space3` | set 3, binding 0 |

### Views of Fast Slots

- The format gives unsigned components from 0 to 1 and signed components from -1 to 1. A component with the biased or the gamma sign mode takes the unsigned format, and the shader converts the filtered value.
- The view returns the components in the order of the swizzle of the fetch constant, with its constants 0 and 1.
- The view starts at level 0 and ends at the highest mip level limit of the fetch constant.
- The shader applies the exponent bias.

### Samplers of Fast Slots

| Sampler state | Value |
|---|---|
| Clamp modes 0, 1, 2, 3 and 6 | Repeat, mirrored repeat, clamp to edge, mirror clamp to edge and border |
| Clamp modes 4, 5 and 7 | Border. The shader limits the coordinate. |
| Filters and anisotropy | The ones of the fetch constant |
| Border color | The one of the fetch constant |
| Lowest level (`MinLOD`, `minLod`) | The lowest mip level limit of the fetch constant |
| Highest level (`MaxLOD`, `maxLod`) | The highest mip level limit of the fetch constant. With the mip filter base map (2) it is the lowest level, plus 0.25 when the sampler has no anisotropic filter. |
| LOD bias | 0. The shader adds the biases of the fetch constant and of the instruction. |

Each slot has one sampler, so the command refuses a shader in which an instruction sets a filter or the anisotropy for a fast slot. The message gives the slot to list in [`[[exact_texture]]`](shader-layout.md#accuracy).

### Differences of Fast Slots

These results differ from the console:

- The weights of a filter have the precision of the host GPU.
- The gamma curve applies after the filter. The console applies it to each texel and rounds the result.
- The LOD of an implicit gradient and the anisotropic filter are the ones of the host.
- A cube map filter blends across the edges of the faces.
- A stacked texture has no filter between its layers.
- A 3D texture has one filter for all three axes.
- A texel offset counts texels of level 0 at every mip level.
- With clamp modes 5 and 7, a negative coordinate at the edge of a texel can select the neighboring texel.

A fast slot does not support the following textures. List their slots in `[[exact_texture]]`, or refuse the draw:

- textures with signed and unsigned components together
- textures with the integer number format
- textures that store a border
- `16_16_16_16_FLOAT`, `16_16_FLOAT` and `16_FLOAT` textures with values above 65504, which the console reads as finite. A host can convert them to 32 bit floats instead.

## Exact Slots

For each texture of an exact slot the host does the following:

1. Creates a texture with the [view format](#view-formats) of the console format.
2. Fills it with the [untiled and byte swapped data](#texture-data) of each [mip level](#mip-levels), and with the [border](#textures-with-a-border) if the texture stores one.
3. Writes the index of the view into [`g_ExactTextureIndexes`](shader-layout.md#shared-constants).

### Heaps of Exact Slots

| Dimension of the instruction | Heap | View | Direct3D 12 | Vulkan |
|---|---|---|---|---|
| 1D and 2D | `g_ExactTexture2DDescriptorHeap` | 2D | `t0, space5` | set 0, binding 1 |
| 3D, for a 3D texture | `g_ExactTexture3DDescriptorHeap` | 3D | `t0, space6` | set 1, binding 2 |
| 3D, for a stacked texture | `g_ExactTexture2DArrayDescriptorHeap` | 2D array | `t0, space8` | set 1, binding 3 |
| Cube | `g_ExactTextureCubeDescriptorHeap` | 2D array of six faces | `t0, space7` | set 2, binding 1 |

`g_ExactTextureIndexes` holds three tables of indexes, for 1D and 2D, for 3D and stacked, and for cube textures. Each table has one index for each fetch constant. A shader with an exact slot references all four heaps, and the host binds all of them for it.

## Dimensions

- A 1D texture is a 2D view of height 1. The host refuses a draw with a 1D texture wider than its 2D limit.
- A stacked texture has one array layer for each layer of the stack. A 2D instruction can read it through a 2D view of layer 0.
- The faces of a cube follow the face index that `cube` returns.

## View Formats

This section and the next three are for exact slots.

The array `kTextureViews` in [`shared_constants.h`](shader-layout.md#shared-constants) holds the view of each console format. Its index is the format number of the fetch constant.

| Member | Meaning |
|---|---|
| `dxgi_format`, `vulkan_format` | The host format of the view. |
| `unit_width`, `unit_height` | The texels that one element of the view holds. |
| `stored_bytes` | The bytes of one element in console memory. |
| `view_bytes` | The bytes of one element in the view. |

An element holds one texel for most formats, a block of 4 by 4 texels for the block formats, and a row of texels for the formats that share a 32 bit word between texels. The size of level 0 is the size of the texture divided by the size of an element, rounded up.

- `32_32_32_FLOAT` has 12 stored bytes and a view of 16. The shader does not read the last four.
- `stored_bytes` is 0 for formats 13, 21, 62 and 63. The host fills their views with zeros.

## Texture Data

The host swaps the bytes of each 32 bit word by the endian field of the fetch constant. The swap works on whole words for every format, including those with 8 and 16 bit texels.

| Endian field | Byte order of a word |
|---|---|
| 0 | 0, 1, 2, 3 |
| 1 | 1, 0, 3, 2 |
| 2 | 3, 2, 1, 0 |
| 3 | 2, 3, 0, 1 |

The view holds the rows of the texture without tiling. These functions of `rex/xenos/texture.h` do the work:

| Function | Purpose |
|---|---|
| `GetGuestTextureLayout` | The place, the row pitch and the size of each mip level. The pitch covers the doubled rows of linear textures in the interlaced formats. |
| `CopySwapBlock` | The byte swap. |
| `Untile` | The copy from tiled memory to rows. |
| `GetPackedMipOffset` | The position of a level in the packed mip tail. |

## Mip Levels

Level i of the view holds level i of the texture, with the width and height shifted right by i and at least one texel. The level count of the view limits the levels a shader reads.

- When the fetch constant has packed mips, the levels from the packed level of `GetGuestTextureLayout` up are in the mip tail. When the packed level is 0, they are at the base address and the mip address has no effect.
- A texture without a mip address has one level, except in the case above.
- A shader reads no level outside the mip level limits of the fetch constant. The host can leave such a level empty.
- A shader does not read level 0 of a texture without a base address when the highest level is above 0.

### Block Formats

The mip chain of a view ends when both sides have one element, and the chain of the console goes on until they have one texel. For a format with several texels in an element, the last levels need a larger view:

- Round the width and the height of level 0 up to a power of two in elements.
- Give the longer side at least 2 to the power of the highest level elements.

A 64 by 64 `DXT1` texture with seven levels takes a view of 64 by 16 elements. In a view of 16 by 16 elements the chain ends at level 4, and a fetch of level 5 or 6 reads level 4.

## Textures with a Border

When `border_size` of the fetch constant is 1, the texture stores a border of one texel on each side in its own memory. The base address is the address of the first border texel. The shader reads these texels in place of the border color, so the view holds them too. The fetch constant keeps the size without the border.

| Texture | Axes with a border |
|---|---|
| 1D | x |
| 2D and stacked | x and y |
| 3D | x, y and z |

- Element 0 of an axis is the border before the texture. Texel i of the texture is element i + 1, and the border after the texture follows the last texel.
- Each mip level has its own border. Level i holds max(size >> i, 1) + 2 texels on an axis with a border.
- The slices of a 3D or stacked texture lie (height + 2) rows apart in console memory, rounded up to a multiple of 32. For a 3D texture the first slice is the border slice.

The sizes of the levels of a view halve from level to level, so a small level has no room for its border in a view of the size of the texture. Give each axis of level 0 the largest value of (max(size >> i, 1) + 2) << i over all levels. A 16 by 16 texture with four levels takes a view of 32 by 32. The shader does not read the elements that stay empty.

## Draw State

- Variable rate shading and sample rate shading change which pixels are neighbors, and the [LOD](shader-layout.md#texture-lod) of an implicit gradient is wrong with them.
- In an exact slot, a pixel at the edge of a primitive computes its gradient with the coordinate that the host extends past the edge.

## Results Not Confirmed on the Console

Fetches from exact slots follow the rules of the console where tests on it have confirmed them. The following cases use the same rules without such a test:

- cube textures with more than one mip level, anisotropy, texel offsets, unnormalized coordinates or a border color other than 0
- blends between layers, for formats other than `8_8_8_8` and `32_FLOAT`
- stacked and 3D textures with more than one mip level or with anisotropy
- 1D textures with more than one mip level, and with bilinear filters for formats other than `8_8_8_8`
- blends of two mip levels for signed, gamma, packed, 32 bit fixed point and block formats
- anisotropy together with a blend of two mip levels, for formats other than unsigned `8_8_8_8`
- textures with a border, for formats other than `8_8_8_8` and for cube textures
- the 1 bit formats and `32_32_32_FLOAT`
- formats 13, 21, 62 and 63, whose results on the console differ between runs
- tiled textures and mip levels of the interlaced formats
- gradients at the edge of a primitive
