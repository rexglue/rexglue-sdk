// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

// Lets one include build as HLSL and as GLSL.

// The includes are written in HLSL. Types and functions the languages name differently are
// #defined for GLSL. XE_*_BUFFER declare a buffer and XE_LOAD* and XE_STORE* take dword indices.
// XE_*_VECTORS declare a buffer of vectors and XE_AT takes the index of one. XE_TEXTURE_* declare a
// texture and XE_FETCH_* take the position of a texel. XE_SELECT, XE_EQUAL and XE_GREATER_EQUAL
// take vectors.

#ifdef XESL_LANGUAGE_GLSL

#define uint2 uvec2
#define uint3 uvec3
#define uint4 uvec4
#define int2 ivec2
#define int4 ivec4
#define bool4 bvec4
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define asfloat uintBitsToFloat
#define asuint floatBitsToUint
#define lerp mix
#define firstbithigh findMSB
#define saturate(value) clamp(value, 0.0, 1.0)
#define XE_BRANCH
#define XE_LOOP
#define XE_UNROLL

#define XE_SELECT(condition, if_true, if_false) mix(if_false, if_true, condition)
#define XE_EQUAL(a, b) equal(a, b)
#define XE_GREATER_EQUAL(a, b) greaterThanEqual(a, b)

#define XE_SOURCE_BUFFER(name, set_index, binding_index) \
  layout(std430, set = set_index, binding = binding_index) readonly buffer name##_block { \
    uint data[]; \
  } name
#define XE_DEST_BUFFER(name, set_index, binding_index) \
  layout(std430, set = set_index, binding = binding_index) writeonly buffer name##_block { \
    uint data[]; \
  } name
#define XE_LOAD(name, index) name.data[index]
#define XE_LOAD2(name, index) uint2(name.data[index], name.data[(index) + 1u])
#define XE_LOAD4(name, index) \
  uint4(name.data[index], name.data[(index) + 1u], name.data[(index) + 2u], name.data[(index) + 3u])
#define XE_STORE(name, index, value) name.data[index] = (value)
#define XE_STORE2(name, index, value) \
  { \
    uint2 store_value = (value); \
    uint store_index = (index); \
    name.data[store_index] = store_value.x; \
    name.data[store_index + 1u] = store_value.y; \
  }
#define XE_STORE4(name, index, value) \
  { \
    uint4 store_value = (value); \
    uint store_index = (index); \
    name.data[store_index] = store_value.x; \
    name.data[store_index + 1u] = store_value.y; \
    name.data[store_index + 2u] = store_value.z; \
    name.data[store_index + 3u] = store_value.w; \
  }

#define XE_SOURCE_VECTORS(type, name, set_index) \
  layout(std430, set = set_index, binding = 0) readonly buffer name##_block { type data[]; } name
#define XE_DEST_VECTORS(type, name, set_index) \
  layout(std430, set = set_index, binding = 0) writeonly buffer name##_block { type data[]; } name
#define XE_AT(name, index) name.data[index]

#define XE_TEXTURE(type, name, set_index) \
  layout(set = set_index, binding = 0) uniform type name
#define XE_TEXTURE_2D(name, set_index, register_index) XE_TEXTURE(texture2D, name, set_index)
#define XE_TEXTURE_2DMS(name, set_index, register_index) XE_TEXTURE(texture2DMS, name, set_index)
#define XE_TEXTURE_BUFFER(name, set_index, register_index) \
  XE_TEXTURE(textureBuffer, name, set_index)
#define XE_TEXTURE_BUFFER_UINT(name, set_index, register_index) \
  XE_TEXTURE(utextureBuffer, name, set_index)
#define XE_FETCH_2D(name, position) texelFetch(name, int2(position), 0)
#define XE_FETCH_2DMS(name, position, sample_index) \
  texelFetch(name, int2(position), int(sample_index))
#define XE_FETCH_BUFFER(name, position) texelFetch(name, int(position))

float2 XeHalf2ToFloat(uint halves) { return unpackHalf2x16(halves); }
uint XeFloat2ToHalf(float2 floats) { return packHalf2x16(floats); }

#else

// fxc reports a variable as uninitialized after an early return.
#pragma warning(disable : 4000)

#define XE_BRANCH [branch]
#define XE_LOOP [loop]
#define XE_UNROLL [unroll]

#define XE_SELECT(condition, if_true, if_false) ((condition) ? (if_true) : (if_false))
#define XE_EQUAL(a, b) ((a) == (b))
#define XE_GREATER_EQUAL(a, b) ((a) >= (b))

#define XE_SOURCE_BUFFER(name, set_index, binding_index) ByteAddressBuffer name : register(t0)
#define XE_DEST_BUFFER(name, set_index, binding_index) RWByteAddressBuffer name : register(u0)
#define XE_LOAD(name, index) name.Load((index) << 2u)
#define XE_LOAD2(name, index) name.Load2((index) << 2u)
#define XE_LOAD4(name, index) name.Load4((index) << 2u)
#define XE_STORE(name, index, value) name.Store((index) << 2u, value)
#define XE_STORE2(name, index, value) name.Store2((index) << 2u, value)
#define XE_STORE4(name, index, value) name.Store4((index) << 2u, value)

#define XE_SOURCE_VECTORS(type, name, set_index) Buffer<type> name : register(t0)
#define XE_DEST_VECTORS(type, name, set_index) RWBuffer<type> name : register(u0)
#define XE_AT(name, index) name[index]

#define XE_TEXTURE_2D(name, set_index, register_index) \
  Texture2D<float4> name : register(t##register_index)
#define XE_TEXTURE_2DMS(name, set_index, register_index) \
  Texture2DMS<float4> name : register(t##register_index)
#define XE_TEXTURE_BUFFER(name, set_index, register_index) \
  Buffer<float4> name : register(t##register_index)
#define XE_TEXTURE_BUFFER_UINT(name, set_index, register_index) \
  Buffer<uint4> name : register(t##register_index)
#define XE_FETCH_2D(name, position) name.Load(int3(position, 0))
#define XE_FETCH_2DMS(name, position, sample_index) name.Load(int2(position), int(sample_index))
#define XE_FETCH_BUFFER(name, position) name.Load(int(position))

float2 XeHalf2ToFloat(uint halves) { return f16tof32(uint2(halves, halves >> 16u)); }
uint XeFloat2ToHalf(float2 floats) {
  uint2 halves = f32tof16(floats);
  return halves.x | (halves.y << 16u);
}

#endif

// Swaps the bytes of each dword like xenos::Endian for elements of up to 32 bits.
uint4 XeEndianSwap32(uint4 value, uint endian) {
  if (endian == 1u || endian == 2u) {
    value = ((value & 0x00FF00FFu) << 8u) | ((value & 0xFF00FF00u) >> 8u);
  }
  if (endian == 2u || endian == 3u) {
    value = (value << 16u) | (value >> 16u);
  }
  return value;
}

// The same for elements of 64 bits, where k8in64 swaps the dwords too.
uint4 XeEndianSwap64(uint4 value, uint endian) {
  if (endian == 4u) {
    value = value.yxwz;
    endian = 2u;
  }
  return XeEndianSwap32(value, endian);
}

// The same for elements of 128 bits, where k8in128 reverses the dwords too.
uint4 XeEndianSwap128(uint4 value, uint endian) {
  if (endian == 5u) {
    value = value.wzyx;
    endian = 2u;
  }
  return XeEndianSwap64(value, endian);
}

// Byte offset of a block in a tiled 2D texture, like xenos::GetTiledOffset2D. The pitch is a
// multiple of 32 blocks.
uint XeTiledOffset2D(uint2 position, uint pitch_div_32, uint bytes_per_block_log2) {
  uint macro_tile = ((position.x >> 5u) + (position.y >> 5u) * pitch_div_32)
                    << (bytes_per_block_log2 + 7u);
  uint micro_tile = ((position.x & 7u) + ((position.y & 14u) << 2u)) << bytes_per_block_log2;
  uint offset = macro_tile + ((micro_tile & ~15u) << 1u) + (micro_tile & 15u) +
                ((position.y & 1u) << 4u);
  return ((offset & ~511u) << 3u) + ((position.y & 16u) << 7u) + ((offset & 448u) << 2u) +
         (((((position.y & 8u) >> 2u) + (position.x >> 3u)) & 3u) << 6u) + (offset & 63u);
}

// Byte offset of a block in a tiled 3D texture, like xenos::GetTiledOffset3D. The pitch and the
// height are multiples of 32 blocks.
uint XeTiledOffset3D(uint3 position, uint pitch_div_32, uint height_div_32,
                     uint bytes_per_block_log2) {
  uint macro_outer =
      ((position.y >> 4u) + (position.z >> 2u) * (height_div_32 << 1u)) * pitch_div_32;
  uint macro_tile =
      ((((position.x >> 5u) + macro_outer) << (bytes_per_block_log2 + 6u)) & 0x0FFFFFFFu) << 1u;
  uint micro_tile =
      (((position.x & 7u) + ((position.y & 6u) << 2u)) << (bytes_per_block_log2 + 6u)) >> 6u;
  uint offset_outer = ((position.y >> 3u) + (position.z >> 2u)) & 1u;
  uint offset1 = offset_outer + ((((position.x >> 3u) + (offset_outer << 1u)) & 3u) << 1u);
  uint offset2 = ((macro_tile + (micro_tile & ~15u)) << 1u) + (micro_tile & 15u) +
                 ((position.z & 3u) << (bytes_per_block_log2 + 6u)) + ((position.y & 1u) << 4u);
  uint address = (offset1 & 1u) << 3u;
  address += (offset2 >> 6u) & 7u;
  address = (address << 3u) + (offset1 & ~1u);
  address = (address << 2u) + (offset2 & ~511u);
  return (address << 3u) + (offset2 & 63u);
}

// Bytes from an even run of blocks in a tiled texture to the odd one after it. A run is 8 bytes of
// blocks of 8 bits and 16 bytes of others. Scaled, each run becomes scale.x * scale.y host runs
// that go down first.
uint XeTiledNextRun(uint x, uint bytes_per_block_log2, uint2 scale) {
  uint columns = bytes_per_block_log2 >= 2u ? 32u : 64u;
  XE_BRANCH if (scale.x > 1u) {
    uint run_log2 = min(4u - bytes_per_block_log2, 3u);
    uint run_bytes_log2 = run_log2 + bytes_per_block_log2;
    uint host_run = x >> run_log2;
    uint in_guest_run = host_run - (host_run / scale.x) * scale.x;
    if (in_guest_run + 1u == scale.x) {
      columns = columns * scale.x - (in_guest_run << run_bytes_log2);
    } else {
      columns = 1u << run_bytes_log2;
    }
  }
  return columns * scale.y;
}
