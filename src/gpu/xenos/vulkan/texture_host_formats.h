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
 * @modified    Rien Gupta, 2026 - Moved the host format table out of vulkan/texture_cache
 */

#pragma once

#include <array>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include "gpu/xenos/host/vulkan/api.h"
#include "gpu/xenos/pipeline/texture/cache.h"

namespace rex::gpu::vulkan {

struct VulkanTextureHostFormat {
  TextureCache::LoadShaderIndex load_shader;
  VkFormat format = VK_FORMAT_UNDEFINED; /**< No integer formats, which are not filterable. */
  bool block_compressed = false; /**< True when kept compressed with the guest block size. */

  bool linear_filterable = false;

  constexpr bool operator==(const VulkanTextureHostFormat&) const = default;
};

struct VulkanTextureHostFormatPair {
  VulkanTextureHostFormat format_unsigned;
  VulkanTextureHostFormat format_signed;
  u32 swizzle = 0; /**< Maps Xenos swizzle components to Vulkan format components. */
  bool unsigned_signed_compatible = false;

  constexpr bool operator==(const VulkanTextureHostFormatPair&) const = default;
};

namespace texture_host_formats {

using enum TextureCache::LoadShaderIndex;

static_assert(VK_FORMAT_UNDEFINED == static_cast<VkFormat>(0),
              "Assuming that skipping a VkFormat in an initializer results in "
              "VK_FORMAT_UNDEFINED");
/** Best host formats by xenos::TextureFormat, before checking device support. */
inline constexpr VulkanTextureHostFormatPair kBestHostFormats[64] = {
    // k_1_REVERSE
    {{kLoadShaderIndex1bppReversedToR8, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex1bppReversedToR8, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_1
    {{kLoadShaderIndex1bppToR8, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex1bppToR8, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_8
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_1_5_5_5, red and blue swapped in the load shader.
    {{kLoadShaderIndexR5G5B5A1ToB5G5R5A1, VK_FORMAT_A1R5G5B5_UNORM_PACK16},
     {kLoadShaderIndexR5G5B5A1ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_5_6_5, red and blue swapped in the load shader.
    {{kLoadShaderIndexR5G6B5ToB5G6R5, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexR5G6B5ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_6_5_5, host green bits in blue and blue bits in green.
    {{kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexR5G5B6ToRGBA16SNormWithRBGASwizzle, VK_FORMAT_R16G16B16A16_SNORM},
     REXGPU_SWIZZLE(R, B, G, G)},
    // k_8_8_8_8
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_2_10_10_10, VK_FORMAT_A2B10G10R10_SNORM_PACK32 is optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_SNORM_PACK32},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_8_A
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_8_B
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_8_8
    {{kLoadShaderIndex16bpb, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndex16bpb, VK_FORMAT_R8G8_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_Cr_Y1_Cb_Y0_REP, VK_FORMAT_G8B8G8R8_422_UNORM is optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_G8B8G8R8_422_UNORM, true},
     {kLoadShaderIndexGBGR8ToRGB8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_Y1_Cr_Y0_Cb_REP, VK_FORMAT_B8G8R8G8_422_UNORM is optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_B8G8R8G8_422_UNORM, true},
     {kLoadShaderIndexBGRG8ToRGB8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_16_16_EDRAM, not usable as a texture, has -32...32 range.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_8_8_8_A
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_4_4_4_4, components swapped in the load shader.
    {{kLoadShaderIndexRGBA4ToARGB4, VK_FORMAT_B4G4R4A4_UNORM_PACK16},
     {kLoadShaderIndexRGBA4ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_10_11_11, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR11G11B10ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR11G11B10ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_11_11_10, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR10G11B11ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR10G11B11ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_DXT1, VK_FORMAT_BC1_RGBA_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT1ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3, VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT3ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5, VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT5ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_16_16_16_16_EDRAM, not usable as a texture, has -32...32 range.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
    // k_24_8
    {{kLoadShaderIndexDepthUnorm, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexDepthSNorm, VK_FORMAT_R32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR},
    // k_24_8_FLOAT, signed and unsigned share the R32 float descriptor path.
    {{kLoadShaderIndexDepthFloat, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexDepthFloat, VK_FORMAT_R32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16, VK_FORMAT_R16_UNORM and VK_FORMAT_R16_SNORM are optional.
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_UNORM},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16, VK_FORMAT_R16G16_UNORM and VK_FORMAT_R16G16_SNORM are optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_16_16_16, VK_FORMAT_R16G16B16A16_UNORM and VK_FORMAT_R16G16B16A16_SNORM are optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_16_EXPAND
    {{kLoadShaderIndexR16Expand, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndexR16Expand, VK_FORMAT_R16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_EXPAND
    {{kLoadShaderIndexRG16Expand, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndexRG16Expand, VK_FORMAT_R16G16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_16_16_16_EXPAND
    {{kLoadShaderIndexRGBA16Expand, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndexRGBA16Expand, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_16_FLOAT
    {{kLoadShaderIndexR16Float, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndexR16Float, VK_FORMAT_R16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_FLOAT
    {{kLoadShaderIndexRG16Float, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndexRG16Float, VK_FORMAT_R16G16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_16_16_16_FLOAT
    {{kLoadShaderIndexRGBA16Float, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndexRGBA16Float, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_32
    {{kLoadShaderIndexR32UNormToFloat, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexR32SNormToFloat, VK_FORMAT_R32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_32
    {{kLoadShaderIndexRG32UNormToFloat, VK_FORMAT_R32G32_SFLOAT},
     {kLoadShaderIndexRG32SNormToFloat, VK_FORMAT_R32G32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG},
    // k_32_32_32_32
    {{kLoadShaderIndexRGBA32UNormToFloat, VK_FORMAT_R32G32B32A32_SFLOAT},
     {kLoadShaderIndexRGBA32SNormToFloat, VK_FORMAT_R32G32B32A32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_32_FLOAT
    {{kLoadShaderIndex32bpb, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_32_32_FLOAT
    {{kLoadShaderIndex64bpb, VK_FORMAT_R32G32_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R32G32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_32_32_32_32_FLOAT
    {{kLoadShaderIndex128bpb, VK_FORMAT_R32G32B32A32_SFLOAT},
     {kLoadShaderIndex128bpb, VK_FORMAT_R32G32B32A32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_32_AS_8
    {{kLoadShaderIndex32As8, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex32As8, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_32_AS_8_8
    {{kLoadShaderIndex32As88, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndex32As88, VK_FORMAT_R8G8_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_MPEG
    {{kLoadShaderIndexR16Mpeg, VK_FORMAT_R16_UNORM},
     {kLoadShaderIndexR16Mpeg, VK_FORMAT_R16_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_MPEG
    {{kLoadShaderIndexRG16Mpeg, VK_FORMAT_R16G16_UNORM},
     {kLoadShaderIndexRG16Mpeg, VK_FORMAT_R16G16_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_8_INTERLACED
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_32_AS_8_INTERLACED
    {{kLoadShaderIndex32As8, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex32As8, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_32_AS_8_8_INTERLACED
    {{kLoadShaderIndex32As88, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndex32As88, VK_FORMAT_R8G8_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_INTERLACED
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_UNORM},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_MPEG_INTERLACED
    {{kLoadShaderIndexR16Mpeg, VK_FORMAT_R16_UNORM},
     {kLoadShaderIndexR16Mpeg, VK_FORMAT_R16_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_MPEG_INTERLACED
    {{kLoadShaderIndexRG16Mpeg, VK_FORMAT_R16G16_UNORM},
     {kLoadShaderIndexRG16Mpeg, VK_FORMAT_R16G16_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_DXN, VK_FORMAT_BC5_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC5_UNORM_BLOCK, true},
     {kLoadShaderIndexDXNToRG16SNorm, VK_FORMAT_R16G16_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_8_8_8_AS_16_16_16_16
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_DXT1_AS_16_16_16_16, VK_FORMAT_BC1_RGBA_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT1ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3_AS_16_16_16_16, VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT3ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5_AS_16_16_16_16, VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT5ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_AS_16_16_16_16, VK_FORMAT_A2B10G10R10_SNORM_PACK32 is optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_SNORM_PACK32},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_10_11_11_AS_16_16_16_16, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR11G11B10ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR11G11B10ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_11_11_10_AS_16_16_16_16, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR10G11B11ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR10G11B11ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_32_32_32_FLOAT
    {{kLoadShaderIndexRGB32FloatToRGBA32Float, VK_FORMAT_R32G32B32A32_SFLOAT},
     {kLoadShaderIndexRGB32FloatToRGBA32Float, VK_FORMAT_R32G32B32A32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBB,
     true},
    // k_DXT3A
    {{kLoadShaderIndexDXT3AToR8, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndexDXT3AToR8, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_DXT5A, VK_FORMAT_BC4_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC4_UNORM_BLOCK, true},
     {kLoadShaderIndexDXT5AToR16SNorm, VK_FORMAT_R16_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR},
    // k_CTX1
    {{kLoadShaderIndexCTX1ToRG8, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndexCTX1ToRG8, VK_FORMAT_R8G8_SNORM},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_DXT3A_AS_1_1_1_1, red is in bit 0.
    {{kLoadShaderIndexDXT3AAs1111ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndexDXT3AAs1111ToRGBA8, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_8_8_8_8_GAMMA_EDRAM, not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_FLOAT_EDRAM, not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
};

/**
 * Returns the host formats of a block compressed format that
 * TextureCache::IsSampledBlockCompressed is true for. Signed data is decompressed into a separate
 * texture.
 *
 * @param checked The host formats of the texture format after the device support checks.
 * @param decompressed The host formats that decompress the blocks.
 * @return Formats of VK_FORMAT_UNDEFINED when the unsigned one of the checked formats does not have
 * blocks.
 */
constexpr VulkanTextureHostFormatPair GetBlockCompressedHostFormatPair(
    const VulkanTextureHostFormatPair& checked, const VulkanTextureHostFormatPair& decompressed) {
  if (!checked.format_unsigned.block_compressed) {
    return {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}};
  }
  return {checked.format_unsigned, decompressed.format_signed, checked.swizzle, false};
}

/**
 * Returns the formats of the images of a texture, the one an image is created with and the other
 * one of its views.
 *
 * @param pair The host formats of the texture.
 * @param is_signed_version_separate True when signed data has a texture of its own.
 * @param is_signed_texture True when the texture is the signed one of a separate pair.
 * @return The second format is VK_FORMAT_UNDEFINED unless the views have 2 formats, which needs a
 * mutable image.
 */
constexpr std::array<VkFormat, 2> GetImageFormats(const VulkanTextureHostFormatPair& pair,
                                                  bool is_signed_version_separate,
                                                  bool is_signed_texture) {
  const VkFormat format_unsigned = pair.format_unsigned.format;
  const VkFormat format_signed = pair.format_signed.format;
  if (format_signed == VK_FORMAT_UNDEFINED) {
    return {format_unsigned, VK_FORMAT_UNDEFINED};
  }
  if (format_unsigned == VK_FORMAT_UNDEFINED) {
    return {format_signed, VK_FORMAT_UNDEFINED};
  }
  if (is_signed_version_separate) {
    return {is_signed_texture ? format_signed : format_unsigned, VK_FORMAT_UNDEFINED};
  }
  return {format_unsigned, format_signed != format_unsigned ? format_signed : VK_FORMAT_UNDEFINED};
}

}  // namespace texture_host_formats

}  // namespace rex::gpu::vulkan
