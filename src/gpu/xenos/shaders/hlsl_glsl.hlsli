/**
 * @file        gpu/xenos/shaders/hlsl_glsl.hlsli
 * @brief       Lets one include build as HLSL and as GLSL.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The includes are written in HLSL. Types and functions the languages name differently are
// #defined for GLSL. XE_BUFFER_* declare a buffer and XE_LOAD* and XE_STORE* take dword indices.

#ifdef XESL_LANGUAGE_GLSL

#define uint2 uvec2
#define uint3 uvec3
#define uint4 uvec4
#define int2 ivec2
#define int4 ivec4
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

float2 XeHalf2ToFloat(uint halves) { return unpackHalf2x16(halves); }
uint XeFloat2ToHalf(float2 floats) { return packHalf2x16(floats); }

#else

#define XE_BRANCH [branch]
#define XE_LOOP [loop]
#define XE_UNROLL [unroll]

#define XE_SOURCE_BUFFER(name, set_index, binding_index) ByteAddressBuffer name : register(t0)
#define XE_DEST_BUFFER(name, set_index, binding_index) RWByteAddressBuffer name : register(u0)
#define XE_LOAD(name, index) name.Load((index) << 2u)
#define XE_LOAD2(name, index) name.Load2((index) << 2u)
#define XE_LOAD4(name, index) name.Load4((index) << 2u)
#define XE_STORE(name, index, value) name.Store((index) << 2u, value)
#define XE_STORE2(name, index, value) name.Store2((index) << 2u, value)
#define XE_STORE4(name, index, value) name.Store4((index) << 2u, value)

float2 XeHalf2ToFloat(uint halves) { return f16tof32(uint2(halves, halves >> 16u)); }
// Rounds to nearest even like packHalf2x16, while f32tof16 truncates on some hosts.
uint XeFloat2ToHalf(float2 floats) {
  uint2 bits = asuint(floats);
  uint2 magnitude = bits & 0x7FFFFFFFu;
  uint2 halves = (magnitude + ((magnitude >> 13u) & 1u) + 0xFFFu - 0x38000000u) >> 13u;
  halves = magnitude > 0x7F800000u ? uint2(0x7E00u, 0x7E00u) : min(halves, 0x7C00u);
  // Below 2^-14, the last bit is 2^-24 as in a float from 0.5.
  precise float2 denormal = asfloat(magnitude) + 0.5f;
  halves = magnitude < 0x38800000u ? asuint(denormal) - 0x3F000000u : halves;
  halves |= (bits >> 16u) & 0x8000u;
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
