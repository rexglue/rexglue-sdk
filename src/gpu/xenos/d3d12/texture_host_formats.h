/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the host format table out of d3d12/texture_cache
 */

#pragma once

#include <dxgiformat.h>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include "gpu/xenos/pipeline/texture/cache.h"

namespace rex::gpu::d3d12 {

struct D3D12TextureHostFormat {
  /**
   * Typeless when the signedness or number representation differs. A separate signed version is in
   * dxgi_format_signed.
   */
  DXGI_FORMAT dxgi_format_resource;
  DXGI_FORMAT dxgi_format_unsigned;
  TextureCache::LoadShaderIndex load_shader;
  DXGI_FORMAT dxgi_format_signed;
  /**
   * Load shader for the signed version when it needs a different host bit representation, which is
   * never block compressed. Otherwise load_shader is used.
   */
  TextureCache::LoadShaderIndex load_shader_signed;

  // No integer DXGI formats here, as they are not filterable and only readable with Load.

  /** True when the DXGI format consists of blocks, so copy regions must align to them. */
  bool is_block_compressed;

  u32 swizzle;

  constexpr bool operator==(const D3D12TextureHostFormat&) const = default;
};

namespace texture_host_formats {

using enum TextureCache::LoadShaderIndex;

/** Host formats by xenos::TextureFormat. */
inline constexpr D3D12TextureHostFormat kHostFormats[64] = {
    // k_1_REVERSE
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex1bppReversedToR8,
     DXGI_FORMAT_R8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_1
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex1bppToR8, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_8
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex8bpb, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_1_5_5_5
    {DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, kLoadShaderIndexR5G5B5A1ToB5G5R5A1,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexR5G5B5A1ToRGBA16SNorm, false,
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_5_6_5
    {DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, kLoadShaderIndexR5G6B5ToB5G6R5,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexR5G6B5ToRGBA16SNorm, false,
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_6_5_5, host green bits in blue and blue bits in green.
    {DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM,
     kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle, DXGI_FORMAT_R16G16B16A16_SNORM,
     kLoadShaderIndexR5G5B6ToRGBA16SNormWithRBGASwizzle, false, REXGPU_SWIZZLE(R, B, G, G)},
    // k_8_8_8_8
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10
    {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexRGB10A2ToRGBA16SNorm, false,
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_8_A
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex8bpb, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_8_B
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex8bpb, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_8_8
    {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, kLoadShaderIndex16bpb,
     DXGI_FORMAT_R8G8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_Cr_Y1_Cb_Y0_REP
    {DXGI_FORMAT_G8R8_G8B8_UNORM, DXGI_FORMAT_G8R8_G8B8_UNORM, kLoadShaderIndexGBGR8ToGRGB8,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexGBGR8ToRGB8, true, xenos::REXGPU_SWIZZLE_RGBB},
    // k_Y1_Cr_Y0_Cb_REP
    {DXGI_FORMAT_R8G8_B8G8_UNORM, DXGI_FORMAT_R8G8_B8G8_UNORM, kLoadShaderIndexBGRG8ToRGBG8,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexBGRG8ToRGB8, true, xenos::REXGPU_SWIZZLE_RGBB},
    // k_16_16_EDRAM, not usable as a texture with its -32...32 range.
    {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, kLoadShaderIndexUnknown, DXGI_FORMAT_UNKNOWN,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_8_8_8_A
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_4_4_4_4
    {DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, kLoadShaderIndexRGBA4ToBGRA4,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexRGBA4ToRGBA16SNorm, false,
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_10_11_11
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM,
     kLoadShaderIndexR11G11B10ToRGBA16, DXGI_FORMAT_R16G16B16A16_SNORM,
     kLoadShaderIndexR11G11B10ToRGBA16SNorm, false, xenos::REXGPU_SWIZZLE_RGBB},
    // k_11_11_10
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM,
     kLoadShaderIndexR10G11B11ToRGBA16, DXGI_FORMAT_R16G16B16A16_SNORM,
     kLoadShaderIndexR10G11B11ToRGBA16SNorm, false, xenos::REXGPU_SWIZZLE_RGBB},
    // k_DXT1
    {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, kLoadShaderIndex64bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT1ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3
    {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM, kLoadShaderIndex128bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT3ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5
    {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, kLoadShaderIndex128bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT5ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_16_16_16_16_EDRAM, not usable as a texture with its -32...32 range.
    {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, kLoadShaderIndexUnknown, DXGI_FORMAT_UNKNOWN,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_24_8, R32_FLOAT for depth since sampling stencil would need another SRV.
    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexDepthUnorm,
     DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexDepthSNorm, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_24_8_FLOAT
    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexDepthFloat,
     DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, kLoadShaderIndex16bpb, DXGI_FORMAT_R16_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16
    {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R16G16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_16_16_16
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM, kLoadShaderIndex64bpb,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_16_EXPAND
    {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, kLoadShaderIndexR16Expand, DXGI_FORMAT_R16_FLOAT,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_EXPAND
    {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, kLoadShaderIndexRG16Expand,
     DXGI_FORMAT_R16G16_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_16_16_16_EXPAND
    {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, kLoadShaderIndexRGBA16Expand,
     DXGI_FORMAT_R16G16B16A16_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_16_FLOAT
    {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, kLoadShaderIndexR16Float, DXGI_FORMAT_R16_FLOAT,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_FLOAT
    {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, kLoadShaderIndexRG16Float,
     DXGI_FORMAT_R16G16_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_16_16_16_FLOAT
    {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, kLoadShaderIndexRGBA16Float,
     DXGI_FORMAT_R16G16B16A16_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_32
    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexR32UNormToFloat,
     DXGI_FORMAT_R32_FLOAT, kLoadShaderIndexR32SNormToFloat, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_32
    {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, kLoadShaderIndexRG32UNormToFloat,
     DXGI_FORMAT_R32G32_FLOAT, kLoadShaderIndexRG32SNormToFloat, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_32_32_32_32
    {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
     kLoadShaderIndexRGBA32UNormToFloat, DXGI_FORMAT_R32G32B32A32_FLOAT,
     kLoadShaderIndexRGBA32SNormToFloat, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_32_FLOAT
    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, kLoadShaderIndex32bpb, DXGI_FORMAT_R32_FLOAT,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_32_FLOAT
    {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, kLoadShaderIndex64bpb,
     DXGI_FORMAT_R32G32_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_32_32_32_32_FLOAT
    {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, kLoadShaderIndex128bpb,
     DXGI_FORMAT_R32G32B32A32_FLOAT, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_32_AS_8
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex32As8, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_8
    {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, kLoadShaderIndex32As88,
     DXGI_FORMAT_R8G8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_MPEG
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, kLoadShaderIndexR16Mpeg,
     DXGI_FORMAT_R16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_MPEG
    {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM, kLoadShaderIndexRG16Mpeg,
     DXGI_FORMAT_R16G16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_INTERLACED
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex8bpb, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_INTERLACED
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndex32As8, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_8_INTERLACED
    {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, kLoadShaderIndex32As88,
     DXGI_FORMAT_R8G8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_INTERLACED
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, kLoadShaderIndex16bpb, DXGI_FORMAT_R16_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_MPEG_INTERLACED
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, kLoadShaderIndexR16Mpeg,
     DXGI_FORMAT_R16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_MPEG_INTERLACED
    {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM, kLoadShaderIndexRG16Mpeg,
     DXGI_FORMAT_R16G16_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_DXN
    {DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, kLoadShaderIndex128bpb, DXGI_FORMAT_R16G16_SNORM,
     kLoadShaderIndexDXNToRG16SNorm, true, xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_8_8_8_AS_16_16_16_16
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT1_AS_16_16_16_16
    {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, kLoadShaderIndex64bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT1ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3_AS_16_16_16_16
    {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM, kLoadShaderIndex128bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT3ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5_AS_16_16_16_16
    {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, kLoadShaderIndex128bpb,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexDXT5ToRGBA8, true, xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_AS_16_16_16_16
    {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, kLoadShaderIndex32bpb,
     DXGI_FORMAT_R16G16B16A16_SNORM, kLoadShaderIndexRGB10A2ToRGBA16SNorm, false,
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_10_11_11_AS_16_16_16_16
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM,
     kLoadShaderIndexR11G11B10ToRGBA16, DXGI_FORMAT_R16G16B16A16_SNORM,
     kLoadShaderIndexR11G11B10ToRGBA16SNorm, false, xenos::REXGPU_SWIZZLE_RGBB},
    // k_11_11_10_AS_16_16_16_16
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM,
     kLoadShaderIndexR10G11B11ToRGBA16, DXGI_FORMAT_R16G16B16A16_SNORM,
     kLoadShaderIndexR10G11B11ToRGBA16SNorm, false, xenos::REXGPU_SWIZZLE_RGBB},
    // k_32_32_32_FLOAT
    {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
     kLoadShaderIndexRGB32FloatToRGBA32Float, DXGI_FORMAT_R32G32B32A32_FLOAT,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBB},
    // k_DXT3A, R8_UNORM matches the BC2 size without its 4x4 alignment requirement.
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, kLoadShaderIndexDXT3AToR8, DXGI_FORMAT_R8_SNORM,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RRRR},
    // k_DXT5A
    {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM, kLoadShaderIndex64bpb, DXGI_FORMAT_R16_SNORM,
     kLoadShaderIndexDXT5AToR16SNorm, true, xenos::REXGPU_SWIZZLE_RRRR},
    // k_CTX1
    {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, kLoadShaderIndexCTX1ToRG8,
     DXGI_FORMAT_R8G8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGGG},
    // k_DXT3A_AS_1_1_1_1, red is in bit 0.
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexDXT3AAs1111ToRGBA8,
     DXGI_FORMAT_R8G8B8A8_SNORM, kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_8_8_8_8_GAMMA_EDRAM
    {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, kLoadShaderIndexUnknown, DXGI_FORMAT_UNKNOWN,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_FLOAT_EDRAM
    {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, kLoadShaderIndexUnknown, DXGI_FORMAT_UNKNOWN,
     kLoadShaderIndexUnknown, false, xenos::REXGPU_SWIZZLE_RGBA},
};

/** Host formats of block compressed formats whose blocks the load shader decompresses. */
constexpr const D3D12TextureHostFormat* GetDecompressedHostFormat(xenos::TextureFormat format,
                                                                  bool exact) {
  static constexpr D3D12TextureHostFormat kGBGR = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexGBGR8ToRGB8,
      DXGI_FORMAT_R8G8B8A8_SNORM,    kLoadShaderIndexUnknown,    false,
      xenos::REXGPU_SWIZZLE_RGBB};
  static constexpr D3D12TextureHostFormat kBGRG = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexBGRG8ToRGB8,
      DXGI_FORMAT_R8G8B8A8_SNORM,    kLoadShaderIndexUnknown,    false,
      xenos::REXGPU_SWIZZLE_RGBB};
  static constexpr D3D12TextureHostFormat kDXT1 = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexDXT1ToRGBA8,
      DXGI_FORMAT_R8G8B8A8_SNORM,    kLoadShaderIndexUnknown,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  static constexpr D3D12TextureHostFormat kDXT23 = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexDXT3ToRGBA8,
      DXGI_FORMAT_R8G8B8A8_SNORM,    kLoadShaderIndexUnknown,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  static constexpr D3D12TextureHostFormat kDXT45 = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, kLoadShaderIndexDXT5ToRGBA8,
      DXGI_FORMAT_R8G8B8A8_SNORM,    kLoadShaderIndexUnknown,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  static constexpr D3D12TextureHostFormat kDXT3AExact = {
      DXGI_FORMAT_R16_UNORM,     DXGI_FORMAT_R16_UNORM,     kLoadShaderIndexDXT3AToR16,
      DXGI_FORMAT_R8_SNORM,      kLoadShaderIndexDXT3AToR8, false,
      xenos::REXGPU_SWIZZLE_RRRR};
  static constexpr D3D12TextureHostFormat kDXT5A = {DXGI_FORMAT_R8_TYPELESS,   DXGI_FORMAT_R8_UNORM,
                                                    kLoadShaderIndexDXT5AToR8, DXGI_FORMAT_R8_SNORM,
                                                    kLoadShaderIndexUnknown,   false,
                                                    xenos::REXGPU_SWIZZLE_RRRR};
  static constexpr D3D12TextureHostFormat kDXT5AExact = {
      DXGI_FORMAT_R16_UNORM,     DXGI_FORMAT_R16_UNORM,           kLoadShaderIndexDXT5AToR16,
      DXGI_FORMAT_R16_SNORM,     kLoadShaderIndexDXT5AToR16SNorm, false,
      xenos::REXGPU_SWIZZLE_RRRR};
  static constexpr D3D12TextureHostFormat kDXN = {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM,
                                                  kLoadShaderIndexDXNToRG8,  DXGI_FORMAT_R8G8_SNORM,
                                                  kLoadShaderIndexUnknown,   false,
                                                  xenos::REXGPU_SWIZZLE_RGGG};
  static constexpr D3D12TextureHostFormat kDXNExact = {
      DXGI_FORMAT_R16G16_UNORM,  DXGI_FORMAT_R16G16_UNORM,       kLoadShaderIndexDXNToRG16,
      DXGI_FORMAT_R16G16_SNORM,  kLoadShaderIndexDXNToRG16SNorm, false,
      xenos::REXGPU_SWIZZLE_RGGG};
  static constexpr D3D12TextureHostFormat kCTX1Exact = {
      DXGI_FORMAT_R16G16_UNORM,  DXGI_FORMAT_R16G16_UNORM,        kLoadShaderIndexCTX1ToRG16,
      DXGI_FORMAT_R16G16_SNORM,  kLoadShaderIndexCTX1ToRG16SNorm, false,
      xenos::REXGPU_SWIZZLE_RGGG};
  static constexpr D3D12TextureHostFormat kDXT1As16 = {
      DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, kLoadShaderIndexDXT1AsRGBA16,
      DXGI_FORMAT_R8G8B8A8_SNORM,     kLoadShaderIndexDXT1ToRGBA8,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  static constexpr D3D12TextureHostFormat kDXT23As16 = {
      DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, kLoadShaderIndexDXT3AsRGBA16,
      DXGI_FORMAT_R8G8B8A8_SNORM,     kLoadShaderIndexDXT3ToRGBA8,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  static constexpr D3D12TextureHostFormat kDXT45As16 = {
      DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, kLoadShaderIndexDXT5AsRGBA16,
      DXGI_FORMAT_R8G8B8A8_SNORM,     kLoadShaderIndexDXT5ToRGBA8,    false,
      xenos::REXGPU_SWIZZLE_RGBA};
  switch (format) {
    case xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP:
      return &kGBGR;
    case xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP:
      return &kBGRG;
    case xenos::TextureFormat::k_DXT1:
      return &kDXT1;
    case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return &kDXT1As16;
    case xenos::TextureFormat::k_DXT2_3:
      return &kDXT23;
    case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return &kDXT23As16;
    case xenos::TextureFormat::k_DXT4_5:
      return &kDXT45;
    case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return &kDXT45As16;
    case xenos::TextureFormat::k_DXT3A:
      return exact ? &kDXT3AExact : nullptr;
    case xenos::TextureFormat::k_DXT5A:
      return exact ? &kDXT5AExact : &kDXT5A;
    case xenos::TextureFormat::k_DXN:
      return exact ? &kDXNExact : &kDXN;
    case xenos::TextureFormat::k_CTX1:
      return exact ? &kCTX1Exact : nullptr;
    default:
      return nullptr;
  }
}

}  // namespace texture_host_formats

}  // namespace rex::gpu::d3d12
