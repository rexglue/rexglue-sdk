// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

// Constants and addresses of the texture load shaders.

#include "hlsl_glsl.hlsli"

// TextureCache::LoadConstants.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform TextureLoadConstants {
#else
cbuffer TextureLoadConstants : register(b0) {
#endif
  uint xe_texture_load_is_tiled_3d_endian_scale;
  uint xe_texture_load_guest_offset;
  uint xe_texture_load_guest_pitch_aligned;
  uint xe_texture_load_guest_z_stride_block_rows_aligned;
  uint3 xe_texture_load_size_blocks;
  uint xe_texture_load_host_offset;
  uint xe_texture_load_host_pitch;
  uint xe_texture_load_height_texels;
  uint xe_texture_load_conversion;
};

#ifdef XE_TEXTURE_LOAD_VECTORS
#ifdef XE_TEXTURE_LOAD_HALF_VECTORS
#define XE_TEXTURE_LOAD_VECTOR uint2
#else
#define XE_TEXTURE_LOAD_VECTOR uint4
#endif
XE_DEST_VECTORS(XE_TEXTURE_LOAD_VECTOR, xe_texture_load_dest, 0);
XE_SOURCE_VECTORS(XE_TEXTURE_LOAD_VECTOR, xe_texture_load_source, 1);
#else
XE_DEST_BUFFER(xe_texture_load_dest, 0, 0);
XE_SOURCE_BUFFER(xe_texture_load_source, 1, 0);
#endif

// TextureCache::kLoadGuestXThreadsPerGroupLog2 and kLoadGuestYBlocksPerGroupLog2.
#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 4, local_size_y = 32, local_size_z = 1) in;
#define XE_TEXTURE_LOAD_MAIN void main()
#define XE_TEXTURE_LOAD_THREAD gl_GlobalInvocationID
#else
#define XE_TEXTURE_LOAD_MAIN \
  [numthreads(4, 32, 1)] void main(uint3 xe_thread_id : SV_DispatchThreadID)
#define XE_TEXTURE_LOAD_THREAD xe_thread_id
#endif

bool XeTextureLoadIsTiled() {
#ifdef XE_TEXTURE_LOAD_ALWAYS_TILED
  return true;
#else
  return (xe_texture_load_is_tiled_3d_endian_scale & 1u) != 0u;
#endif
}
bool XeTextureLoadIs3D() { return (xe_texture_load_is_tiled_3d_endian_scale & 2u) != 0u; }
uint XeTextureLoadEndian() { return (xe_texture_load_is_tiled_3d_endian_scale >> 2u) & 3u; }
uint2 XeTextureLoadScale() {
  return uint2(xe_texture_load_is_tiled_3d_endian_scale >> 4u,
               xe_texture_load_is_tiled_3d_endian_scale >> 7u) & 7u;
}

// Whether the first block of a thread is in the texture. The others may be read with it.
bool XeTextureLoadIsInBounds(uint3 block) {
  return block.x < xe_texture_load_size_blocks.x && block.y < xe_texture_load_size_blocks.y;
}

// The byte of a guest block from the start of the level. The pitch is in blocks for tiled textures
// and in bytes for linear ones.
uint XeTextureLoadUnscaledOffset(uint3 block, uint bytes_per_block_log2) {
  uint offset;
  XE_BRANCH if (XeTextureLoadIsTiled()) {
    XE_BRANCH if (XeTextureLoadIs3D()) {
      offset = XeTiledOffset3D(block, xe_texture_load_guest_pitch_aligned >> 5u,
                               xe_texture_load_guest_z_stride_block_rows_aligned >> 5u,
                               bytes_per_block_log2);
    } else {
      offset = XeTiledOffset2D(block.xy, xe_texture_load_guest_pitch_aligned >> 5u,
                               bytes_per_block_log2);
    }
  } else {
    offset = (block.z * xe_texture_load_guest_z_stride_block_rows_aligned + block.y) *
                 xe_texture_load_guest_pitch_aligned +
             (block.x << bytes_per_block_log2);
  }
  return offset;
}

// The dword of a block in the source. Blocks are next to each other along X for 8 bytes of 8 bits
// per block and for 16 bytes of more. Scaled, each such run becomes scale.x * scale.y host runs
// that go down first.
uint XeTextureLoadSourceDword(uint3 block, uint bytes_per_block_log2) {
#if XE_TEXTURE_LOAD_SCALED
  uint run_blocks_log2 = min(3u, 4u - bytes_per_block_log2);
  uint2 scale = XeTextureLoadScale();
  uint2 host_run = uint2(block.x >> run_blocks_log2, block.y);
  uint2 guest_run = host_run / scale;
  uint2 in_guest_run = host_run - guest_run * scale;
  uint offset =
      XeTextureLoadUnscaledOffset(uint3(guest_run.x << run_blocks_log2, guest_run.y, block.z),
                                  bytes_per_block_log2) *
          (scale.x * scale.y) +
      ((in_guest_run.x * scale.y + in_guest_run.y) << (run_blocks_log2 + bytes_per_block_log2)) +
      ((block.x & ((1u << run_blocks_log2) - 1u)) << bytes_per_block_log2);
#else
  uint offset = XeTextureLoadUnscaledOffset(block, bytes_per_block_log2);
#endif
  return (xe_texture_load_guest_offset + offset) >> 2u;
}

// The dword of a host block in the destination.
uint XeTextureLoadDestDword(uint3 host_block, uint bytes_per_host_block, uint host_block_rows) {
  return (xe_texture_load_host_offset +
          (host_block.z * host_block_rows + host_block.y) * xe_texture_load_host_pitch +
          host_block.x * bytes_per_host_block) >>
         2u;
}

// Whether a component is in bits 20 to 23 of the conversion, from TextureKey::linear_components.
bool XeTextureLoadIsGamma(uint component) {
  return ((xe_texture_load_conversion >> (20u + component)) & 1u) != 0u;
}

// Converts 10 bits from piecewise linear gamma, to 16ths of 8 bits. The highest values wrap.
uint XeGammaToLinear10(uint gamma) {
  if (gamma < 384u) {
    return gamma < 256u ? gamma : gamma * 2u - 255u;
  }
  return (gamma < 768u ? gamma * 4u - 1020u : gamma * 8u - 4080u) & 0xFFFu;
}
uint XeGammaToLinear8(uint gamma) { return (XeGammaToLinear10(gamma << 2u) + 8u) >> 4u; }

// Converts the bytes of a dword that are in the mask.
uint XeGammaBytesToLinear(uint value, uint bytes) {
  if ((bytes & 1u) != 0u) {
    value = (value & 0xFFFFFF00u) | XeGammaToLinear8(value & 0xFFu);
  }
  if ((bytes & 2u) != 0u) {
    value = (value & 0xFFFF00FFu) | (XeGammaToLinear8((value >> 8u) & 0xFFu) << 8u);
  }
  if ((bytes & 4u) != 0u) {
    value = (value & 0xFF00FFFFu) | (XeGammaToLinear8((value >> 16u) & 0xFFu) << 16u);
  }
  if ((bytes & 8u) != 0u) {
    value = (value & 0x00FFFFFFu) | (XeGammaToLinear8(value >> 24u) << 24u);
  }
  return value;
}

// UNORM that the fraction of the console, of 65536, is rounded from.
uint XeFractionToUNorm16(uint fraction) { return fraction - uint(fraction > 32768u); }
// 16 bits from the result of XeGammaToLinear10.
uint XeLinearToUNorm16(uint value) {
  return XeFractionToUNorm16(
      min((value * 257u + (value >= 2048u ? 16u : 8u)) >> 4u, 65536u));
}
// 16 bits from 16 bits whose bytes are converted.
uint XeGamma16ToLinearUNorm16(uint value) {
  uint high = XeGammaToLinear8(value >> 8u);
  uint low = XeGammaToLinear8(value & 0xFFu);
  return XeFractionToUNorm16(min(high * 257u + low + ((high | low) >> 7u), 65536u));
}

// 16 bits per component, float16 with bit 18 of the conversion and UNORM or SNORM otherwise.
uint2 XeTextureLoadPack16(float4 value, bool is_signed) {
  if ((xe_texture_load_conversion & (1u << 18u)) != 0u) {
    return uint2(XeFloat2ToHalf(value.xy), XeFloat2ToHalf(value.zw));
  }
  int4 rounded = int4(round(value * (is_signed ? 32767.0 : 65535.0)));
  return uint2(rounded.xz & 0xFFFF) | (uint2(rounded.yw) << 16u);
}
