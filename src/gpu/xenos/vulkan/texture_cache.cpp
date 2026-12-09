/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>

#include <rex/assert.h>
#include <rex/bit.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform/perf.h>
#include <rex/xenos/texture.h>
#include "gpu/xenos/vulkan/command_processor.h"
#include "gpu/xenos/vulkan/deferred_command_buffer.h"
#include "gpu/xenos/vulkan/shared_memory_descriptor.h"
#include "gpu/xenos/vulkan/texture_cache.h"
#include <rex/math.h>
#include "gpu/xenos/host/vulkan/vulkan_mem_alloc.h"
#include "gpu/xenos/host/vulkan/ui_sampler.h"
#include "gpu/xenos/host/vulkan/vulkan_objects.h"

namespace rex::gpu::vulkan {

namespace shaders {
#include "../shaders/vulkan_spirv/texture_load_128bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_128bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_16bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_16bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_32bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_32bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_64bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_64bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_8bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_8bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_bgrg8_rgb8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_ctx1_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_unorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_unorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxn_rg8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt1_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3a_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3aas1111_argb4_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt5_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt5a_r8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_gbgr8_rgb8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_snorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_snorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_snorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_snorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_unorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_a4r4g4b4_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_a4r4g4b4_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_rgba8_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b5a1_b5g5r5a1_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b5a1_b5g5r5a1_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_b5g6r5_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_b5g6r5_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_rgba8_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_unorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_unorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_upload_blit_128bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_upload_blit_32bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_upload_blit_64bpb_cs.h"
}  // namespace shaders

namespace {
// Integer formats of the staging image by upload blit shader, one texel per host block.
constexpr VkFormat kUploadBlitStagingFormats[kUploadBlitShaderCount] = {
    VK_FORMAT_R32_UINT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R32G32B32A32_UINT};
}  // namespace

namespace {

// Invalid fetch constant reads sample 0 in all channels.
constexpr VkFormat kInvalidTextureFetchFallbackFormat = VK_FORMAT_R8G8B8A8_UNORM;
const VkClearColorValue kInvalidTextureFetchFallbackColor = {{0.0f, 0.0f, 0.0f, 0.0f}};

}  // namespace

static_assert(VK_FORMAT_UNDEFINED == static_cast<VkFormat>(0),
              "Assuming that skipping a VkFormat in an initializer results in "
              "VK_FORMAT_UNDEFINED");
const VulkanTextureCache::HostFormatPair VulkanTextureCache::kBestHostFormats[64] = {
    // k_1_REVERSE
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_1
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_8
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_1_5_5_5, red and blue swapped in the load shader.
    {{kLoadShaderIndexR5G5B5A1ToB5G5R5A1, VK_FORMAT_A1R5G5B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_5_6_5, red and blue swapped in the load shader.
    {{kLoadShaderIndexR5G6B5ToB5G6R5, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_6_5_5, host green bits in blue and blue bits in green.
    {{kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     REXGPU_SWIZZLE(R, B, G, G)},
    // k_8_8_8_8
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_2_10_10_10, no signed variant.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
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
    // k_Cr_Y1_Cb_Y0_REP, VK_FORMAT_G8B8G8R8_422_UNORM is optional, no signed variant.
    {{kLoadShaderIndex32bpb, VK_FORMAT_G8B8G8R8_422_UNORM, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_Y1_Cr_Y0_Cb_REP, VK_FORMAT_B8G8R8G8_422_UNORM is optional, no signed variant.
    {{kLoadShaderIndex32bpb, VK_FORMAT_B8G8R8G8_422_UNORM, true},
     {kLoadShaderIndexUnknown},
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
     {kLoadShaderIndexUnknown},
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
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3, VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5, VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_16_16_16_16_EDRAM, not usable as a texture, has -32...32 range.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
    // k_24_8, signed and unsigned share the R32 float descriptor path.
    {{kLoadShaderIndexDepthUnorm, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexDepthUnorm, VK_FORMAT_R32_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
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
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_EXPAND
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_16_16_16_EXPAND
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_16_FLOAT
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RRRR,
     true},
    // k_16_16_FLOAT
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGGG,
     true},
    // k_16_16_16_16_FLOAT
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_32_32_32_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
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
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_8
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_MPEG
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_MPEG
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_32_AS_8_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_16_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_MPEG_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RRRR},
    // k_16_16_MPEG_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGGG},
    // k_DXN, VK_FORMAT_BC5_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC5_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGGG},
    // k_8_8_8_8_AS_16_16_16_16
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::REXGPU_SWIZZLE_RGBA,
     true},
    // k_DXT1_AS_16_16_16_16, VK_FORMAT_BC1_RGBA_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT2_3_AS_16_16_16_16, VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_DXT4_5_AS_16_16_16_16, VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_AS_16_16_16_16, no signed variant.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_10_11_11_AS_16_16_16_16, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR11G11B10ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR11G11B10ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_11_11_10_AS_16_16_16_16, float16 without filterable RGBA16 UNORM.
    {{kLoadShaderIndexR10G11B11ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR10G11B11ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::REXGPU_SWIZZLE_RGBB},
    // k_32_32_32_FLOAT
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBB},
    // k_DXT3A
    {{kLoadShaderIndexDXT3A, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RRRR},
    // k_DXT5A, VK_FORMAT_BC4_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC4_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RRRR},
    // k_CTX1
    {{kLoadShaderIndexCTX1, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGGG},
    // k_DXT3A_AS_1_1_1_1
    {{kLoadShaderIndexDXT3AAs1111ToARGB4, VK_FORMAT_B4G4R4A4_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::REXGPU_SWIZZLE_RGBA},
    // k_8_8_8_8_GAMMA_EDRAM, not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
    // k_2_10_10_10_FLOAT_EDRAM, not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::REXGPU_SWIZZLE_RGBA},
};

// 4:2:2 subsampled images need an even width on Vulkan, so unaligned ones decompress to RGBA8.

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatGBGRUnaligned = {
    {kLoadShaderIndexGBGR8ToRGB8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGBB,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatBGRGUnaligned = {
    {kLoadShaderIndexBGRG8ToRGB8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGBB,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT1Unaligned = {
    {kLoadShaderIndexDXT1ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT23Unaligned = {
    {kLoadShaderIndexDXT3ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT45Unaligned = {
    {kLoadShaderIndexDXT5ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXNUnaligned = {
    {kLoadShaderIndexDXNToRG8, VK_FORMAT_R8G8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RGGG,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT5AUnaligned = {
    {kLoadShaderIndexDXT5AToR8, VK_FORMAT_R8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::REXGPU_SWIZZLE_RRRR,
    false};

VulkanTextureCache::~VulkanTextureCache() {
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  for (const std::pair<const SamplerParameters, Sampler>& sampler_pair : samplers_) {
    dfn.vkDestroySampler(device, sampler_pair.second.sampler, nullptr);
  }
  samplers_.clear();
  custom_border_color_sampler_count_ = 0;
  REX_PROFILE_PLOT("gpu/texture_cache/vulkan/samplers", 0);
  sampler_used_last_ = nullptr;
  sampler_used_first_ = nullptr;

  ShutdownScaledResolveBuffer();

  shared_memory_descriptor_set_ = VK_NULL_HANDLE;
  if (shared_memory_descriptor_pool_ != VK_NULL_HANDLE) {
    dfn.vkDestroyDescriptorPool(device, shared_memory_descriptor_pool_, nullptr);
  }

  if (null_image_view_3d_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_3d_, nullptr);
  }
  if (null_image_view_cube_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_cube_, nullptr);
  }
  if (null_image_view_2d_array_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_2d_array_, nullptr);
  }
  if (null_image_3d_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImage(device, null_image_3d_, nullptr);
  }
  if (null_image_2d_array_cube_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImage(device, null_image_2d_array_cube_, nullptr);
  }
  for (VkDeviceMemory null_images_memory : null_images_memory_) {
    if (null_images_memory != VK_NULL_HANDLE) {
      dfn.vkFreeMemory(device, null_images_memory, nullptr);
    }
  }
  for (VkPipeline load_pipeline : load_pipelines_scaled_) {
    if (load_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, load_pipeline, nullptr);
    }
  }
  for (VkPipeline load_pipeline : load_pipelines_) {
    if (load_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, load_pipeline, nullptr);
    }
  }
  if (load_pipeline_layout_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineLayout(device, load_pipeline_layout_, nullptr);
  }
  for (UploadBlitStaging& staging : upload_blit_staging_) {
    if (staging.view != VK_NULL_HANDLE) {
      dfn.vkDestroyImageView(device, staging.view, nullptr);
    }
    if (staging.image != VK_NULL_HANDLE) {
      dfn.vkDestroyImage(device, staging.image, nullptr);
    }
    if (staging.memory != VK_NULL_HANDLE) {
      dfn.vkFreeMemory(device, staging.memory, nullptr);
    }
  }
  for (VkPipeline upload_blit_pipeline : upload_blit_pipelines_) {
    if (upload_blit_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, upload_blit_pipeline, nullptr);
    }
  }
  if (upload_blit_pipeline_layout_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineLayout(device, upload_blit_pipeline_layout_, nullptr);
  }

  // Destroy all textures before VMA, which allocated their memory.
  DestroyAllTextures(true);

  if (vma_allocator_ != VK_NULL_HANDLE) {
    vmaDestroyAllocator(vma_allocator_);
  }
}

void VulkanTextureCache::BeginSubmission(u64 new_submission_index) {
  TextureCache::BeginSubmission(new_submission_index);

  if (!null_images_cleared_ && null_image_2d_array_cube_ != VK_NULL_HANDLE &&
      null_image_3d_ != VK_NULL_HANDLE) {
    VkImage null_images[] = {null_image_2d_array_cube_, null_image_3d_};
    VkImageSubresourceRange null_image_subresource_range(
        gpu::vulkan::objects::BuildSubresourceRange());
    for (VkImage image : null_images) {
      command_processor_.PushImageMemoryBarrier(
          image, null_image_subresource_range, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
          false);
    }
    command_processor_.SubmitBarriers(true);
    DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();
    VkClearColorValue null_image_clear_color = kInvalidTextureFetchFallbackColor;
    for (VkImage image : null_images) {
      command_buffer.CmdVkClearColorImage(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          &null_image_clear_color, 1,
                                          &null_image_subresource_range);
    }
    for (VkImage image : null_images) {
      command_processor_.PushImageMemoryBarrier(
          image, null_image_subresource_range, VK_PIPELINE_STAGE_TRANSFER_BIT,
          guest_shader_pipeline_stages_, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
    }
    null_images_cleared_ = true;
  }
}

void VulkanTextureCache::BeginFrame() {
  TextureCache::BeginFrame();

  std::memset(unsupported_format_features_used_, 0, sizeof(unsupported_format_features_used_));
}

void VulkanTextureCache::EndFrame() {
  bool unsupported_header_written = false;
  for (u32 i = 0; i < 64; ++i) {
    u32 unsupported_features = unsupported_format_features_used_[i];
    if (!unsupported_features) {
      continue;
    }
    if (!unsupported_header_written) {
      REXGPU_ERROR("Unsupported texture formats used in the frame");
      unsupported_header_written = true;
    }
    REXGPU_ERROR("* {}{}{}{}", xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(i))->name,
                 unsupported_features & kUnsupportedResourceBit ? " resource" : "",
                 unsupported_features & kUnsupportedUnormBit ? " unsigned" : "",
                 unsupported_features & kUnsupportedSnormBit ? " signed" : "");
    unsupported_format_features_used_[i] = 0;
  }
}

void VulkanTextureCache::RequestTextures(u32 used_texture_mask) {
  REX_PROFILE_SCOPE("gpu");

  TextureCache::RequestTextures(used_texture_mask);

  if (command_processor_.GetXenosSettings().texture_3d_to_2d.Get()) {
    u32 textures_3d = used_texture_mask;
    u32 index_3d;
    while (rex::bit_scan_forward(textures_3d, &index_3d)) {
      textures_3d &= ~(static_cast<u32>(1) << index_3d);
      const TextureBinding* binding = GetValidTextureBinding(index_3d);
      if (!binding || binding->key.dimension != xenos::DataDimension::k3D) {
        continue;
      }
      VulkanTexture* texture = static_cast<VulkanTexture*>(binding->texture);
      if (texture) {
        texture->Reload3DAs2DIfOutdated();
        texture->GetOrCreate3DAs2DImageView(false, binding->host_swizzle);
      }
      VulkanTexture* texture_signed = static_cast<VulkanTexture*>(binding->texture_signed);
      if (texture_signed) {
        texture_signed->Reload3DAs2DIfOutdated();
        texture_signed->GetOrCreate3DAs2DImageView(true, binding->host_swizzle);
      }
    }
  }

  VkPipelineStageFlags dst_stage_mask;
  VkAccessFlags dst_access_mask;
  VkImageLayout new_layout;
  GetTextureUsageMasks(VulkanTexture::Usage::kGuestShaderSampled, dst_stage_mask, dst_access_mask,
                       new_layout);
  u32 textures_remaining = used_texture_mask;
  u32 index;
  while (rex::bit_scan_forward(textures_remaining, &index)) {
    textures_remaining &= ~(static_cast<u32>(1) << index);
    const TextureBinding* binding = GetValidTextureBinding(index);
    if (!binding) {
      continue;
    }
    VulkanTexture* binding_texture = static_cast<VulkanTexture*>(binding->texture);
    if (binding_texture != nullptr) {
      binding_texture->MarkAsUsed();
      VulkanTexture::Usage old_usage =
          binding_texture->SetUsage(VulkanTexture::Usage::kGuestShaderSampled);
      if (old_usage != VulkanTexture::Usage::kGuestShaderSampled) {
        VkPipelineStageFlags src_stage_mask;
        VkAccessFlags src_access_mask;
        VkImageLayout old_layout;
        GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
        command_processor_.PushImageMemoryBarrier(binding_texture->GetImage(),
                                                  gpu::vulkan::objects::BuildSubresourceRange(),
                                                  src_stage_mask, dst_stage_mask, src_access_mask,
                                                  dst_access_mask, old_layout, new_layout);
      }
    }
    VulkanTexture* binding_texture_signed = static_cast<VulkanTexture*>(binding->texture_signed);
    if (binding_texture_signed != nullptr) {
      binding_texture_signed->MarkAsUsed();
      VulkanTexture::Usage old_usage =
          binding_texture_signed->SetUsage(VulkanTexture::Usage::kGuestShaderSampled);
      if (old_usage != VulkanTexture::Usage::kGuestShaderSampled) {
        VkPipelineStageFlags src_stage_mask;
        VkAccessFlags src_access_mask;
        VkImageLayout old_layout;
        GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
        command_processor_.PushImageMemoryBarrier(binding_texture_signed->GetImage(),
                                                  gpu::vulkan::objects::BuildSubresourceRange(),
                                                  src_stage_mask, dst_stage_mask, src_access_mask,
                                                  dst_access_mask, old_layout, new_layout);
      }
    }
  }
}

VkImageView VulkanTextureCache::GetActiveBindingOrNullImageView(u32 fetch_constant_index,
                                                                xenos::FetchOpDimension dimension,
                                                                bool is_signed) {
  VkImageView image_view = VK_NULL_HANDLE;
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (binding && AreDimensionsCompatible(dimension, binding->key.dimension)) {
    bool force_special_view =
        binding->key.dimension == xenos::DataDimension::k3D &&
        (dimension == xenos::FetchOpDimension::k1D || dimension == xenos::FetchOpDimension::k2D);
    if (force_special_view) {
      Texture* texture = nullptr;
      bool use_signed = is_signed && xenos::HasSignedComponent(binding->swizzled_signs);
      if (use_signed && IsSignedVersionSeparateForFormat(binding->key)) {
        texture = binding->texture_signed;
      } else {
        texture = binding->texture;
      }
      if (texture) {
        image_view = static_cast<VulkanTexture*>(texture)->GetOrCreate3DAs2DImageView(
            use_signed, binding->host_swizzle);
      }
    } else {
      const VulkanTextureBinding& vulkan_binding = vulkan_texture_bindings_[fetch_constant_index];
      image_view =
          is_signed ? vulkan_binding.image_view_signed : vulkan_binding.image_view_unsigned;
    }
  }
  if (image_view != VK_NULL_HANDLE) {
    return image_view;
  }
  if (command_processor_.GetVulkanDevice()->GetProperties().nullDescriptor) {
    return VK_NULL_HANDLE;
  }
  switch (dimension) {
    case xenos::FetchOpDimension::k3DOrStacked:
      return null_image_view_3d_;
    case xenos::FetchOpDimension::kCube:
      return null_image_view_cube_;
    default:
      return null_image_view_2d_array_;
  }
}

VulkanTextureCache::SamplerParameters VulkanTextureCache::GetSamplerParameters(
    const VulkanShader::SamplerBinding& binding) const {
  const auto& regs = GetRegisterFile();
  xenos::TextureFetch fetch = regs.GetTextureFetch(binding.fetch_constant);

  SamplerParameters parameters;

  xenos::ClampMode fetch_clamp_x, fetch_clamp_y, fetch_clamp_z;
  xenos::GetClampModesForDimension(fetch, fetch_clamp_x, fetch_clamp_y, fetch_clamp_z);
  parameters.clamp_x = NormalizeClampMode(fetch_clamp_x);
  parameters.clamp_y = NormalizeClampMode(fetch_clamp_y);
  parameters.clamp_z = NormalizeClampMode(fetch_clamp_z);
  if (xenos::ClampModeUsesBorder(parameters.clamp_x) ||
      xenos::ClampModeUsesBorder(parameters.clamp_y) ||
      xenos::ClampModeUsesBorder(parameters.clamp_z)) {
    parameters.border_color = fetch.border_color;
  } else {
    parameters.border_color = xenos::BorderColor::k_ABGR_Black;
  }

  xenos::TextureFilter mag_filter = binding.mag_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.mag_filter
                                        : binding.mag_filter;
  parameters.mag_linear = mag_filter == xenos::TextureFilter::kLinear;
  xenos::TextureFilter min_filter = binding.min_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.min_filter
                                        : binding.min_filter;
  parameters.min_linear = min_filter == xenos::TextureFilter::kLinear;
  xenos::TextureFilter mip_filter = binding.mip_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.mip_filter
                                        : binding.mip_filter;
  parameters.mip_linear = mip_filter == xenos::TextureFilter::kLinear;
  xenos::AnisoFilter aniso_filter = binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst
                                        ? fetch.aniso_filter
                                        : binding.aniso_filter;
  aniso_filter = std::min(aniso_filter, max_anisotropy_);
  if (parameters.mag_linear || parameters.min_linear || parameters.mip_linear ||
      aniso_filter != xenos::AnisoFilter::kDisabled) {
    bool linear_filterable = true;
    TextureKey texture_key;
    u8 texture_swizzled_signs;
    GetTextureKeyFromFetchConstant(fetch, texture_key, &texture_swizzled_signs);
    if (texture_key.is_valid) {
      const HostFormatPair& host_format_pair = GetHostFormatPair(texture_key);
      if ((xenos::HasNonSignedComponent(texture_swizzled_signs) &&
           !host_format_pair.format_unsigned.linear_filterable) ||
          (xenos::HasSignedComponent(texture_swizzled_signs) &&
           !host_format_pair.format_signed.linear_filterable)) {
        linear_filterable = false;
      }
    } else {
      linear_filterable = false;
    }
    if (!linear_filterable) {
      parameters.mag_linear = 0;
      parameters.min_linear = 0;
      parameters.mip_linear = 0;
      aniso_filter = xenos::AnisoFilter::kDisabled;
    }
  }
  bool min_mag_linear = parameters.mag_linear && parameters.min_linear;
  bool mip_filter_bilinear_or_trilinear =
      mip_filter == xenos::TextureFilter::kPoint || mip_filter == xenos::TextureFilter::kLinear;
  parameters.mip_base_map = mip_filter == xenos::TextureFilter::kBaseMap;
  u32 mip_min_level, mip_max_level;
  xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr,
                                          &mip_min_level, &mip_max_level);
  parameters.mip_min_level = mip_min_level;
  bool has_mips = mip_max_level > mip_min_level;
  i32 anisotropic_override = command_processor_.GetGraphicsDriver().GetAnisotropicOverride();
  if (anisotropic_override > -1 && anisotropic_override < 6 && has_mips &&
      !parameters.mip_base_map && min_mag_linear && mip_filter_bilinear_or_trilinear) {
    aniso_filter = static_cast<xenos::AnisoFilter>(anisotropic_override);
  }
  aniso_filter = std::min(aniso_filter, max_anisotropy_);
  if (aniso_filter != xenos::AnisoFilter::kDisabled) {
    // Anisotropic filtering forces linear min, mag and mip filters.
    parameters.mag_linear = 1;
    parameters.min_linear = 1;
    parameters.mip_linear = 1;
  }
  parameters.aniso_filter = aniso_filter;

  return parameters;
}

VkSampler VulkanTextureCache::UseSampler(SamplerParameters parameters, bool& has_overflown_out) {
  REX_ASSERT(command_processor_.IsSubmissionOpen());
  u64 submission_current = command_processor_.GetCurrentSubmission();

  auto it_existing = samplers_.find(parameters);
  if (it_existing != samplers_.end()) {
    std::pair<const SamplerParameters, Sampler>& sampler = *it_existing;
    REX_ASSERT(sampler.second.last_usage_submission <= submission_current);
    if (sampler.second.last_usage_submission < submission_current) {
      sampler.second.last_usage_submission = submission_current;
      if (sampler.second.used_next) {
        if (sampler.second.used_previous) {
          sampler.second.used_previous->second.used_next = sampler.second.used_next;
        } else {
          sampler_used_first_ = sampler.second.used_next;
        }
        sampler.second.used_next->second.used_previous = sampler.second.used_previous;
        sampler.second.used_previous = sampler_used_last_;
        sampler.second.used_next = nullptr;
        sampler_used_last_->second.used_next = &sampler;
        sampler_used_last_ = &sampler;
      }
    }
    has_overflown_out = false;
    return sampler.second.sampler;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  if (samplers_.size() >= sampler_max_count_) {
    REX_ASSERT(sampler_used_first_ != nullptr);
    if (!sampler_used_first_) {
      has_overflown_out = false;
      return VK_NULL_HANDLE;
    }
    if (sampler_used_first_->second.last_usage_submission >
        command_processor_.GetCompletedSubmission()) {
      has_overflown_out = true;
      return VK_NULL_HANDLE;
    }
    auto it_reuse = samplers_.find(sampler_used_first_->first);
    if (sampler_used_first_->second.uses_custom_border_color) {
      REX_ASSERT(custom_border_color_sampler_count_ > 0);
      if (custom_border_color_sampler_count_) {
        --custom_border_color_sampler_count_;
      }
    }
    dfn.vkDestroySampler(device, sampler_used_first_->second.sampler, nullptr);
    if (sampler_used_first_->second.used_next) {
      sampler_used_first_->second.used_next->second.used_previous =
          sampler_used_first_->second.used_previous;
    } else {
      sampler_used_last_ = sampler_used_first_->second.used_previous;
    }
    sampler_used_first_ = sampler_used_first_->second.used_next;
    REX_ASSERT(it_reuse != samplers_.end());
    if (it_reuse != samplers_.end()) {
      samplers_.erase(it_reuse);
      REX_PROFILE_PLOT("gpu/texture_cache/vulkan/samplers", samplers_.size());
    } else {
      has_overflown_out = false;
      return VK_NULL_HANDLE;
    }
  }

  // Values are normalized and unsupported ones excluded in GetSamplerParameters.
  VkSamplerCreateInfo sampler_create_info = {};
  sampler_create_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  if (vulkan_device->GetProperties().nonSeamlessCubeMap &&
      command_processor_.GetVulkanSettings().cube_map_edge_filtering_off.Get()) {
    sampler_create_info.flags |= VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT;
  }
  sampler_create_info.magFilter = parameters.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  sampler_create_info.minFilter = parameters.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  sampler_create_info.mipmapMode =
      parameters.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  static const VkSamplerAddressMode kAddressModeMap[] = {
      // kRepeat
      VK_SAMPLER_ADDRESS_MODE_REPEAT,
      // kMirroredRepeat
      VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
      // kClampToEdge
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      // kMirrorClampToEdge
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      // kClampToHalfway
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      // kMirrorClampToHalfway
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      // kClampToBorder
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
      // kMirrorClampToBorder
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
  };
  sampler_create_info.addressModeU = kAddressModeMap[static_cast<u32>(parameters.clamp_x)];
  sampler_create_info.addressModeV = kAddressModeMap[static_cast<u32>(parameters.clamp_y)];
  sampler_create_info.addressModeW = kAddressModeMap[static_cast<u32>(parameters.clamp_z)];
  // LOD biasing is performed in shaders.
  if (parameters.aniso_filter != xenos::AnisoFilter::kDisabled) {
    sampler_create_info.anisotropyEnable = VK_TRUE;
    sampler_create_info.maxAnisotropy =
        static_cast<f32>(UINT32_C(1) << (static_cast<u32>(parameters.aniso_filter) -
                                         std::to_underlying(xenos::AnisoFilter::kMax11)));
  }
  sampler_create_info.minLod = static_cast<f32>(parameters.mip_min_level);
  if (parameters.mip_base_map) {
    REX_ASSERT(!parameters.mip_linear);
    sampler_create_info.maxLod = sampler_create_info.minLod + 0.25f;
  } else {
    sampler_create_info.maxLod = VK_LOD_CLAMP_NONE;
  }
  bool uses_custom_border_color = false;
  VkSamplerCustomBorderColorCreateInfoEXT sampler_custom_border_color_create_info = {};
  const bool custom_border_colors_supported = vulkan_device->GetProperties().customBorderColors;
  const bool custom_border_color_slots_available =
      custom_border_color_sampler_count_ <
      vulkan_device->GetProperties().maxCustomBorderColorSamplers;
  switch (parameters.border_color) {
    case xenos::BorderColor::k_ABGR_White:
      sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
      break;
    case xenos::BorderColor::k_ACBYCR_Black:
    case xenos::BorderColor::k_ACBCRY_Black:
      if (custom_border_colors_supported && custom_border_color_slots_available) {
        sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        sampler_custom_border_color_create_info.sType =
            VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
        sampler_custom_border_color_create_info.pNext = sampler_create_info.pNext;
        sampler_custom_border_color_create_info.customBorderColor.float32[0] =
            parameters.border_color == xenos::BorderColor::k_ACBYCR_Black ? 0.5f : 0.0f;
        sampler_custom_border_color_create_info.customBorderColor.float32[1] =
            parameters.border_color == xenos::BorderColor::k_ACBYCR_Black ? 0.0f : 0.5f;
        sampler_custom_border_color_create_info.customBorderColor.float32[2] = 0.5f;
        sampler_custom_border_color_create_info.customBorderColor.float32[3] = 0.0f;
        sampler_custom_border_color_create_info.format =
            vulkan_device->GetProperties().customBorderColorWithoutFormat
                ? VK_FORMAT_UNDEFINED
                : VK_FORMAT_R32G32B32A32_SFLOAT;
        sampler_create_info.pNext = &sampler_custom_border_color_create_info;
        uses_custom_border_color = true;
      } else {
        static bool custom_border_color_fallback_logged = false;
        if (!custom_border_color_fallback_logged) {
          custom_border_color_fallback_logged = true;
          if (!custom_border_colors_supported) {
            REXGPU_WARN(
                "VulkanTextureCache: VK_EXT_custom_border_color support is unavailable, "
                "falling back to transparent black for YCbCr border color sampling");
          } else {
            REXGPU_WARN(
                "VulkanTextureCache: maxCustomBorderColorSamplers limit ({}) reached, "
                "falling back to transparent black for additional YCbCr border samplers",
                vulkan_device->GetProperties().maxCustomBorderColorSamplers);
          }
        }
        sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      }
      break;
    default:
      sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      break;
  }
  VkSampler vulkan_sampler;
  if (dfn.vkCreateSampler(device, &sampler_create_info, nullptr, &vulkan_sampler) != VK_SUCCESS) {
    REXGPU_ERROR(
        "VulkanTextureCache: Failed to create the sampler for parameters "
        "0x{:08X}",
        parameters.value);
    has_overflown_out = false;
    return VK_NULL_HANDLE;
  }
  std::pair<const SamplerParameters, Sampler>& new_sampler =
      *(samplers_
            .emplace(std::piecewise_construct, std::forward_as_tuple(parameters),
                     std::forward_as_tuple())
            .first);
  REX_PROFILE_PLOT("gpu/texture_cache/vulkan/samplers", samplers_.size());
  new_sampler.second.sampler = vulkan_sampler;
  new_sampler.second.uses_custom_border_color = uses_custom_border_color;
  new_sampler.second.last_usage_submission = submission_current;
  new_sampler.second.used_previous = sampler_used_last_;
  new_sampler.second.used_next = nullptr;
  if (uses_custom_border_color) {
    ++custom_border_color_sampler_count_;
  }
  if (sampler_used_last_) {
    sampler_used_last_->second.used_next = &new_sampler;
  } else {
    sampler_used_first_ = &new_sampler;
  }
  sampler_used_last_ = &new_sampler;
  return vulkan_sampler;
}

u64 VulkanTextureCache::GetSubmissionToAwaitOnSamplerOverflow(u32 overflowed_sampler_count) const {
  if (!overflowed_sampler_count) {
    return 0;
  }
  std::pair<const SamplerParameters, Sampler>* sampler_used = sampler_used_first_;
  if (!sampler_used_first_) {
    return 0;
  }
  for (u32 samplers_remaining = overflowed_sampler_count - 1; samplers_remaining;
       --samplers_remaining) {
    std::pair<const SamplerParameters, Sampler>* sampler_used_next = sampler_used->second.used_next;
    if (!sampler_used_next) {
      break;
    }
    sampler_used = sampler_used_next;
  }
  return sampler_used->second.last_usage_submission;
}

VkImageView VulkanTextureCache::RequestSwapTexture(u32& width_scaled_out, u32& height_scaled_out,
                                                   xenos::TextureFormat& format_out,
                                                   u32* width_unscaled_out,
                                                   u32* height_unscaled_out,
                                                   bool* swap_source_needs_rb_swap_out) {
  const auto& regs = GetRegisterFile();
  xenos::TextureFetch fetch = regs.GetTextureFetch(0);
  TextureKey key;
  GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  if (!key.is_valid || key.base_page == 0 || key.dimension != xenos::DataDimension::k2DOrStacked) {
    return nullptr;
  }
  VulkanTexture* texture = static_cast<VulkanTexture*>(FindOrCreateTexture(key));
  if (!texture) {
    return VK_NULL_HANDLE;
  }
  u32 host_swizzle = GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(key));
  if (swap_source_needs_rb_swap_out) {
    auto swizzle_component = [](u32 swizzle, u32 component_index) -> xenos::TextureSwizzle {
      return static_cast<xenos::TextureSwizzle>((swizzle >> (3 * component_index)) & 0b111);
    };
    *swap_source_needs_rb_swap_out =
        swizzle_component(host_swizzle, 0) == xenos::REXGPU_SWIZZLE_B &&
        swizzle_component(host_swizzle, 1) == xenos::REXGPU_SWIZZLE_G &&
        swizzle_component(host_swizzle, 2) == xenos::REXGPU_SWIZZLE_R;
  }
  VkImageView texture_view = texture->GetView(false, host_swizzle, false);
  if (texture_view == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  if (!LoadTextureData(*texture)) {
    return VK_NULL_HANDLE;
  }
  texture->MarkAsUsed();
  VulkanTexture::Usage old_usage = texture->SetUsage(VulkanTexture::Usage::kSwapSampled);
  if (old_usage != VulkanTexture::Usage::kSwapSampled) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    VkImageLayout old_layout, new_layout;
    GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
    GetTextureUsageMasks(VulkanTexture::Usage::kSwapSampled, dst_stage_mask, dst_access_mask,
                         new_layout);
    command_processor_.PushImageMemoryBarrier(
        texture->GetImage(), gpu::vulkan::objects::BuildSubresourceRange(), src_stage_mask,
        dst_stage_mask, src_access_mask, dst_access_mask, old_layout, new_layout);
  }
  // Only the texture key decides whether it is scaled.
  key = texture->GetKey();
  if (width_unscaled_out) {
    *width_unscaled_out = key.GetWidth();
  }
  if (height_unscaled_out) {
    *height_unscaled_out = key.GetHeight();
  }
  width_scaled_out = key.GetWidth() * (key.scaled_resolve ? GetDrawResolutionScaleX() : 1);
  height_scaled_out = key.GetHeight() * (key.scaled_resolve ? GetDrawResolutionScaleY() : 1);
  format_out = key.format;
  return texture_view;
}

bool VulkanTextureCache::IsSignedVersionSeparateForFormat(TextureKey key) const {
  const HostFormatPair& host_format_pair = GetHostFormatPair(key);
  if (host_format_pair.format_unsigned.format == VK_FORMAT_UNDEFINED ||
      host_format_pair.format_signed.format == VK_FORMAT_UNDEFINED) {
    return false;
  }
  return !host_format_pair.unsigned_signed_compatible;
}

bool VulkanTextureCache::IsScaledResolveSupportedForFormat(TextureKey key) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }
  const HostFormatPair& host_format_pair = GetHostFormatPair(key);
  bool host_format_is_signed;
  if (IsSignedVersionSeparateForFormat(key)) {
    host_format_is_signed = static_cast<bool>(key.signed_separate);
  } else {
    host_format_is_signed = host_format_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  LoadShaderIndex load_shader =
      (host_format_is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned)
          .load_shader;
  return load_shader != kLoadShaderIndexUnknown &&
         load_pipelines_scaled_[load_shader] != VK_NULL_HANDLE;
}

u32 VulkanTextureCache::GetHostFormatSwizzle(TextureKey key) const {
  return GetHostFormatPair(key).swizzle;
}

u32 VulkanTextureCache::GetMaxHostTextureWidthHeight(xenos::DataDimension dimension) const {
  const gpu::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->GetProperties();
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return device_properties.maxImageDimension2D;
    case xenos::DataDimension::k3D:
      return device_properties.maxImageDimension3D;
    case xenos::DataDimension::kCube:
      return device_properties.maxImageDimensionCube;
    default:
      REX_UNHANDLED_CASE(dimension);
      return 0;
  }
}

u32 VulkanTextureCache::GetMaxHostTextureDepthOrArraySize(xenos::DataDimension dimension) const {
  const gpu::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->GetProperties();
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return device_properties.maxImageArrayLayers;
    case xenos::DataDimension::k3D:
      return device_properties.maxImageDimension3D;
    case xenos::DataDimension::kCube:
      // imageCubeArray is not requested and the Xenos has no cube map arrays.
      return 6;
    default:
      REX_UNHANDLED_CASE(dimension);
      return 0;
  }
}

std::unique_ptr<TextureCache::Texture> VulkanTextureCache::CreateTexture(TextureKey key) {
  REX_PROFILE_SCOPE("gpu");
  VkFormat formats[] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
  const HostFormatPair& host_format = GetHostFormatPair(key);
  if (host_format.format_signed.format == VK_FORMAT_UNDEFINED) {
    formats[0] = host_format.format_unsigned.format;
  } else if (host_format.format_unsigned.format == VK_FORMAT_UNDEFINED) {
    formats[0] = host_format.format_signed.format;
  } else {
    if (IsSignedVersionSeparateForFormat(key)) {
      formats[0] = key.signed_separate ? host_format.format_signed.format
                                       : host_format.format_unsigned.format;
    } else {
      formats[0] = host_format.format_unsigned.format;
      if (host_format.format_signed.format != host_format.format_unsigned.format) {
        REX_ASSERT(host_format.unsigned_signed_compatible != 0);
        formats[1] = host_format.format_signed.format;
      }
    }
  }
  if (formats[0] == VK_FORMAT_UNDEFINED) {
    unsupported_format_features_used_[static_cast<u32>(key.format)] |= kUnsupportedResourceBit;
    return nullptr;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();

  bool is_3d = key.dimension == xenos::DataDimension::k3D;
  u32 depth_or_array_size = key.GetDepthOrArraySize();

  VkImageCreateInfo image_create_info;
  VkImageCreateInfo* image_create_info_last = &image_create_info;
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.pNext = nullptr;
  image_create_info.flags = 0;
  if (formats[1] != VK_FORMAT_UNDEFINED) {
    image_create_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
  }
  if (key.dimension == xenos::DataDimension::kCube) {
    image_create_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
  }
  image_create_info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
  image_create_info.format = formats[0];
  image_create_info.extent.width = key.GetWidth();
  image_create_info.extent.height = key.GetHeight();
  if (key.scaled_resolve) {
    image_create_info.extent.width *= GetDrawResolutionScaleX();
    image_create_info.extent.height *= GetDrawResolutionScaleY();
  }
  image_create_info.extent.depth = is_3d ? depth_or_array_size : 1;
  image_create_info.mipLevels = key.mip_max_level + 1;
  image_create_info.arrayLayers = is_3d ? 1 : depth_or_array_size;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  // Mips no resolve wrote are blitted from the base, which needs blits in the format.
  VkFilter scaled_mip_filter = VK_FILTER_NEAREST;
  bool generate_scaled_mips = false;
  if (key.scaled_resolve && key.mip_max_level && GetXenosSettings().resolution_scale_mips.Get()) {
    VkFormatProperties format_properties;
    vulkan_device->GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceFormatProperties(
        vulkan_device->GetPhysicalDevice(), formats[0], &format_properties);
    constexpr VkFormatFeatureFlags kBlitFeatures =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((format_properties.optimalTilingFeatures & kBlitFeatures) == kBlitFeatures) {
      generate_scaled_mips = true;
      image_create_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      if (format_properties.optimalTilingFeatures &
          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) {
        scaled_mip_filter = VK_FILTER_LINEAR;
      }
    }
  }
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.queueFamilyIndexCount = 0;
  image_create_info.pQueueFamilyIndices = nullptr;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageFormatListCreateInfo image_format_list_create_info;
  if (formats[1] != VK_FORMAT_UNDEFINED &&
      vulkan_device->GetExtensions().ext_1_2_KHR_image_format_list) {
    image_create_info_last->pNext = &image_format_list_create_info;
    image_create_info_last = reinterpret_cast<VkImageCreateInfo*>(&image_format_list_create_info);
    image_format_list_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    image_format_list_create_info.pNext = nullptr;
    image_format_list_create_info.viewFormatCount = 2;
    image_format_list_create_info.pViewFormats = formats;
  }

  VmaAllocationCreateInfo allocation_create_info = {};
  allocation_create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

  VkImage image;
  VmaAllocation allocation;
  if (vmaCreateImage(vma_allocator_, &image_create_info, &allocation_create_info, &image,
                     &allocation, nullptr)) {
    return nullptr;
  }

  auto texture = std::make_unique<VulkanTexture>(*this, key, image, allocation);
  if (generate_scaled_mips) {
    texture->SetScaledMipGeneration(scaled_mip_filter);
  }
  // Mips are blitted in formats[0], which a signed fetch reads as formats[1].
  if (formats[1] != VK_FORMAT_UNDEFINED) {
    texture->SetHasSharedSignedView();
  }
  return texture;
}

bool VulkanTextureCache::CommitScaledResolveMemory(u32 start_unscaled, u32 length_unscaled,
                                                   u32 length_scaled_alignment_log2) {
  u64 start_scaled, length_scaled;
  if (!GetScaledResolveRange(start_unscaled, length_unscaled, length_scaled_alignment_log2,
                             start_scaled, length_scaled)) {
    return false;
  }
  return AllocateScaledResolveBuffer(start_scaled, length_scaled);
}

bool VulkanTextureCache::LoadHostTextureDataFromResidentMemory(Texture& texture, bool load_base,
                                                               bool load_mips) {
  VulkanTexture& vulkan_texture = static_cast<VulkanTexture&>(texture);
  u32 mip_max_level = vulkan_texture.GetKey().mip_max_level;
  u32 generate_mask =
      vulkan_texture.CanGenerateScaledMips() ? GetScaledResolveMipGenerationMask(texture) : 0;
  // Resolved levels load first, as generated levels below them are made from them. Generated
  // levels are made again whenever the base or the mips change.
  u32 load_mask =
      GetLevelRangeMask(load_base ? 0 : 1, load_mips ? mip_max_level : 0) & ~generate_mask;
  u32 run_first, run_last;
  while (GetFirstLevelRun(load_mask, run_first, run_last)) {
    if (!LoadHostTextureLevelsFromResidentMemory(vulkan_texture, run_first, run_last)) {
      return false;
    }
    load_mask &= ~GetLevelRangeMask(run_first, run_last);
  }
  vulkan_texture.SetScaledMipsGenerated(generate_mask != 0);
  if (generate_mask) {
    GenerateScaledMips(vulkan_texture, generate_mask);
  }
  return true;
}

bool VulkanTextureCache::LoadHostTextureLevelsFromResidentMemory(VulkanTexture& vulkan_texture,
                                                                 u32 level_first, u32 level_last) {
  REX_PROFILE_SCOPE("gpu");
  TextureKey texture_key = vulkan_texture.GetKey();

  const HostFormatPair& host_format_pair = GetHostFormatPair(texture_key);
  bool host_format_is_signed;
  if (IsSignedVersionSeparateForFormat(texture_key)) {
    host_format_is_signed = static_cast<bool>(texture_key.signed_separate);
  } else {
    host_format_is_signed = host_format_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  const HostFormat& host_format =
      host_format_is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned;
  LoadShaderIndex load_shader = host_format.load_shader;
  if (load_shader == kLoadShaderIndexUnknown) {
    return false;
  }
  VkPipeline pipeline = texture_key.scaled_resolve ? load_pipelines_scaled_[load_shader]
                                                   : load_pipelines_[load_shader];
  if (pipeline == VK_NULL_HANDLE) {
    return false;
  }
  const LoadShaderInfo& load_shader_info = GetLoadShaderInfo(load_shader);
  LoadShaderIndex load_shader_float_convert = kLoadShaderIndexUnknown;
  if (host_format.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
    switch (load_shader) {
      case kLoadShaderIndexR10G11B11ToRGBA16:
      case kLoadShaderIndexR11G11B10ToRGBA16:
        load_shader_float_convert = kLoadShaderIndexRGBA16UNormToFloat;
        break;
      case kLoadShaderIndexR10G11B11ToRGBA16SNorm:
      case kLoadShaderIndexR11G11B10ToRGBA16SNorm:
        load_shader_float_convert = kLoadShaderIndexRGBA16SNormToFloat;
        break;
      default:
        break;
    }
  }
  const LoadShaderInfo* load_shader_info_float_convert = nullptr;
  VkPipeline pipeline_float_convert = VK_NULL_HANDLE;
  if (load_shader_float_convert != kLoadShaderIndexUnknown) {
    pipeline_float_convert = texture_key.scaled_resolve
                                 ? load_pipelines_scaled_[load_shader_float_convert]
                                 : load_pipelines_[load_shader_float_convert];
    if (pipeline_float_convert == VK_NULL_HANDLE) {
      return false;
    }
    load_shader_info_float_convert = &GetLoadShaderInfo(load_shader_float_convert);
  }

  const xenos::GuestTextureLayout& guest_layout = vulkan_texture.GetGuestLayout();
  xenos::DataDimension dimension = texture_key.dimension;
  bool is_3d = dimension == xenos::DataDimension::k3D;
  bool is_3d_tiling = is_3d || vulkan_texture.IsForceLoad3DTiling();
  u32 width = texture_key.GetWidth();
  u32 height = texture_key.GetHeight();
  u32 depth_or_array_size = texture_key.GetDepthOrArraySize();
  u32 depth = is_3d ? depth_or_array_size : 1;
  u32 array_size = is_3d ? 1 : depth_or_array_size;
  xenos::TextureFormat guest_format = texture_key.format;
  const xenos::FormatInfo* guest_format_info = xenos::FormatInfo::Get(guest_format);
  u32 block_width = guest_format_info->block_width;
  u32 block_height = guest_format_info->block_height;
  u32 bytes_per_block = guest_format_info->GetBytesPerBlock();
  REX_ASSERT(level_first <= level_last);
  u32 level_packed = guest_layout.packed_level;
  u32 level_stored_first = std::min(level_first, level_packed);
  u32 level_stored_last = std::min(level_last, level_packed);
  u32 texture_resolution_scale_x = texture_key.scaled_resolve ? GetDrawResolutionScaleX() : 1;
  u32 texture_resolution_scale_y = texture_key.scaled_resolve ? GetDrawResolutionScaleY() : 1;

  // Iteration 0 is the base packed tail and 1 the mips packed tail when level 0 is packed.
  u32 loop_level_first, loop_level_last;
  if (level_packed == 0) {
    loop_level_first = static_cast<u32>(level_first != 0);
    loop_level_last = static_cast<u32>(level_last != 0);
  } else {
    loop_level_first = level_stored_first;
    loop_level_last = level_stored_last;
  }

  u32 host_block_width = host_format.block_compressed ? block_width : 1;
  u32 host_block_height = host_format.block_compressed ? block_height : 1;
  u32 host_x_blocks_per_thread = UINT32_C(1) << load_shader_info.guest_x_blocks_per_thread_log2;
  if (!host_format.block_compressed) {
    host_x_blocks_per_thread *= block_width;
  }
  VkDeviceSize host_buffer_size = 0;
  struct HostLayout {
    VkDeviceSize offset_bytes;
    VkDeviceSize layer_size_bytes;
    u32 x_pitch_blocks;
    u32 y_pitch_blocks;
  };
  HostLayout host_layout_base;
  // Holds mips 1 to min(level_last, level_packed), or only mip 0 when level_packed is 0.
  HostLayout host_layout_mips[xenos::kTextureMaxMips];
  for (u32 loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    bool is_base = loop_level == 0;
    u32 level = (level_packed == 0) ? 0 : loop_level;
    HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
    level_host_layout.offset_bytes = host_buffer_size;
    u32 level_guest_x_extent_texels_unscaled;
    u32 level_guest_y_extent_texels_unscaled;
    u32 level_guest_z_extent_texels;
    if (level == level_packed) {
      // The whole packed tail loads to copy regions out of it.
      const xenos::GuestTextureLayout::Level& guest_layout_packed =
          is_base ? guest_layout.base : guest_layout.mips[level];
      level_guest_x_extent_texels_unscaled = guest_layout_packed.x_extent_blocks * block_width;
      level_guest_y_extent_texels_unscaled = guest_layout_packed.y_extent_blocks * block_height;
      level_guest_z_extent_texels = guest_layout_packed.z_extent;
    } else {
      level_guest_x_extent_texels_unscaled = std::max(width >> level, UINT32_C(1));
      level_guest_y_extent_texels_unscaled = std::max(height >> level, UINT32_C(1));
      level_guest_z_extent_texels = std::max(depth >> level, UINT32_C(1));
    }
    level_host_layout.x_pitch_blocks =
        rex::RoundUpNonZero((level_guest_x_extent_texels_unscaled * texture_resolution_scale_x +
                             (host_block_width - 1)) /
                                host_block_width,
                            host_x_blocks_per_thread);
    level_host_layout.y_pitch_blocks =
        (level_guest_y_extent_texels_unscaled * texture_resolution_scale_y +
         (host_block_height - 1)) /
        host_block_height;
    level_host_layout.layer_size_bytes =
        static_cast<VkDeviceSize>(load_shader_info.bytes_per_host_block) *
        level_host_layout.x_pitch_blocks * level_host_layout.y_pitch_blocks *
        level_guest_z_extent_texels;
    host_buffer_size += level_host_layout.layer_size_bytes * array_size;
  }
  VulkanCommandProcessor::ScratchBufferAcquisition scratch_buffer_acquisition(
      command_processor_.AcquireScratchGPUBuffer(
          host_buffer_size, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT));
  VkBuffer scratch_buffer = scratch_buffer_acquisition.GetBuffer();
  if (scratch_buffer == VK_NULL_HANDLE) {
    return false;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VulkanSharedMemory& vulkan_shared_memory = static_cast<VulkanSharedMemory&>(GetSharedMemory());
  std::array<VkWriteDescriptorSet, 3> write_descriptor_sets;
  u32 write_descriptor_set_count = 0;
  VkDescriptorSet descriptor_set_dest = command_processor_.AllocateSingleTransientDescriptor(
      VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
  if (!descriptor_set_dest) {
    return false;
  }
  VkDescriptorBufferInfo write_descriptor_set_dest_buffer_info;
  {
    write_descriptor_set_dest_buffer_info.buffer = scratch_buffer;
    write_descriptor_set_dest_buffer_info.offset = 0;
    write_descriptor_set_dest_buffer_info.range = host_buffer_size;
    VkWriteDescriptorSet& write_descriptor_set_dest =
        write_descriptor_sets[write_descriptor_set_count++];
    write_descriptor_set_dest.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_dest.pNext = nullptr;
    write_descriptor_set_dest.dstSet = descriptor_set_dest;
    write_descriptor_set_dest.dstBinding = 0;
    write_descriptor_set_dest.dstArrayElement = 0;
    write_descriptor_set_dest.descriptorCount = 1;
    write_descriptor_set_dest.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_dest.pImageInfo = nullptr;
    write_descriptor_set_dest.pBufferInfo = &write_descriptor_set_dest_buffer_info;
    write_descriptor_set_dest.pTexelBufferView = nullptr;
  }
  // Aligned because a partially provided vector reads as zero and breaks small linear textures.
  u32 source_length_alignment = UINT32_C(1) << load_shader_info.source_bpe_log2;
  VkDescriptorSet descriptor_set_source_base = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set_source_mips = VK_NULL_HANDLE;
  VkDescriptorBufferInfo write_descriptor_set_source_base_buffer_info;
  VkDescriptorBufferInfo write_descriptor_set_source_mips_buffer_info;
  bool source_whole_shared_memory = UseWholeSharedMemoryDescriptor(
      texture_key.scaled_resolve, shared_memory_descriptor_set_ != VK_NULL_HANDLE);
  if (level_first == 0 && source_whole_shared_memory) {
    u64 source_base_range = rex::RoundUpPow2(static_cast<u64>(vulkan_texture.GetGuestBaseSize()),
                                             static_cast<u64>(source_length_alignment));
    if (source_base_range >
        static_cast<u64>(SharedMemory::kBufferSize) - (u64{texture_key.base_page} << 12)) {
      return false;
    }
    descriptor_set_source_base = shared_memory_descriptor_set_;
  } else if (level_first == 0) {
    descriptor_set_source_base = command_processor_.AllocateSingleTransientDescriptor(
        VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
    if (!descriptor_set_source_base) {
      return false;
    }
    u32 source_base_start_unscaled = texture_key.base_page << 12;
    u64 source_base_start;
    u64 source_base_range;
    if (texture_key.scaled_resolve) {
      if (!GetScaledResolveRange(source_base_start_unscaled, vulkan_texture.GetGuestBaseSize(),
                                 load_shader_info.source_bpe_log2, source_base_start,
                                 source_base_range)) {
        return false;
      }
      write_descriptor_set_source_base_buffer_info.buffer = scaled_resolve_buffer_;
    } else {
      source_base_start = source_base_start_unscaled;
      source_base_range = rex::RoundUpPow2(static_cast<u64>(vulkan_texture.GetGuestBaseSize()),
                                           static_cast<u64>(source_length_alignment));
      if (source_base_range > static_cast<u64>(SharedMemory::kBufferSize) - source_base_start) {
        return false;
      }
      write_descriptor_set_source_base_buffer_info.buffer = vulkan_shared_memory.GetBuffer();
    }
    write_descriptor_set_source_base_buffer_info.offset = source_base_start;
    write_descriptor_set_source_base_buffer_info.range = source_base_range;
    VkWriteDescriptorSet& write_descriptor_set_source_base =
        write_descriptor_sets[write_descriptor_set_count++];
    write_descriptor_set_source_base.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_source_base.pNext = nullptr;
    write_descriptor_set_source_base.dstSet = descriptor_set_source_base;
    write_descriptor_set_source_base.dstBinding = 0;
    write_descriptor_set_source_base.dstArrayElement = 0;
    write_descriptor_set_source_base.descriptorCount = 1;
    write_descriptor_set_source_base.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_source_base.pImageInfo = nullptr;
    write_descriptor_set_source_base.pBufferInfo = &write_descriptor_set_source_base_buffer_info;
    write_descriptor_set_source_base.pTexelBufferView = nullptr;
  }
  if (level_last != 0 && source_whole_shared_memory) {
    u64 source_mips_range = rex::RoundUpPow2(static_cast<u64>(vulkan_texture.GetGuestMipsSize()),
                                             static_cast<u64>(source_length_alignment));
    if (source_mips_range >
        static_cast<u64>(SharedMemory::kBufferSize) - (u64{texture_key.mip_page} << 12)) {
      return false;
    }
    descriptor_set_source_mips = shared_memory_descriptor_set_;
  } else if (level_last != 0) {
    descriptor_set_source_mips = command_processor_.AllocateSingleTransientDescriptor(
        VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
    if (!descriptor_set_source_mips) {
      return false;
    }
    u32 source_mips_start_unscaled = texture_key.mip_page << 12;
    u64 source_mips_start;
    u64 source_mips_range;
    if (texture_key.scaled_resolve) {
      if (!GetScaledResolveRange(source_mips_start_unscaled, vulkan_texture.GetGuestMipsSize(),
                                 load_shader_info.source_bpe_log2, source_mips_start,
                                 source_mips_range)) {
        return false;
      }
      write_descriptor_set_source_mips_buffer_info.buffer = scaled_resolve_buffer_;
    } else {
      source_mips_start = source_mips_start_unscaled;
      source_mips_range = rex::RoundUpPow2(static_cast<u64>(vulkan_texture.GetGuestMipsSize()),
                                           static_cast<u64>(source_length_alignment));
      if (source_mips_range > static_cast<u64>(SharedMemory::kBufferSize) - source_mips_start) {
        return false;
      }
      write_descriptor_set_source_mips_buffer_info.buffer = vulkan_shared_memory.GetBuffer();
    }
    write_descriptor_set_source_mips_buffer_info.offset = source_mips_start;
    write_descriptor_set_source_mips_buffer_info.range = source_mips_range;
    VkWriteDescriptorSet& write_descriptor_set_source_mips =
        write_descriptor_sets[write_descriptor_set_count++];
    write_descriptor_set_source_mips.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_source_mips.pNext = nullptr;
    write_descriptor_set_source_mips.dstSet = descriptor_set_source_mips;
    write_descriptor_set_source_mips.dstBinding = 0;
    write_descriptor_set_source_mips.dstArrayElement = 0;
    write_descriptor_set_source_mips.descriptorCount = 1;
    write_descriptor_set_source_mips.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_source_mips.pImageInfo = nullptr;
    write_descriptor_set_source_mips.pBufferInfo = &write_descriptor_set_source_mips_buffer_info;
    write_descriptor_set_source_mips.pTexelBufferView = nullptr;
  }
  if (write_descriptor_set_count) {
    dfn.vkUpdateDescriptorSets(device, write_descriptor_set_count, write_descriptor_sets.data(), 0,
                               nullptr);
  }
  if (texture_key.scaled_resolve) {
    UseScaledResolveBufferForRead();
  } else {
    vulkan_shared_memory.Use(VulkanSharedMemory::Usage::kRead);
  }

  DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();

  command_processor_.BindExternalComputePipeline(pipeline);

  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                         kLoadDescriptorSetIndexDestination, 1,
                                         &descriptor_set_dest, 0, nullptr);

  VkDescriptorSet descriptor_set_source_current = VK_NULL_HANDLE;

  LoadConstants load_constants;
  // 3 bits for each.
  REX_ASSERT(texture_resolution_scale_x <= 7);
  REX_ASSERT(texture_resolution_scale_y <= 7);
  load_constants.is_tiled_3d_endian_scale =
      static_cast<u32>(texture_key.tiled) | (static_cast<u32>(is_3d_tiling) << 1) |
      (static_cast<u32>(texture_key.endianness) << 2) | (texture_resolution_scale_x << 4) |
      (texture_resolution_scale_y << 7);

  u32 guest_x_blocks_per_group_log2 = load_shader_info.GetGuestXBlocksPerGroupLog2();
  for (u32 loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    bool is_base = loop_level == 0;
    u32 level = (level_packed == 0) ? 0 : loop_level;

    VkDescriptorSet descriptor_set_source =
        is_base ? descriptor_set_source_base : descriptor_set_source_mips;
    if (descriptor_set_source_current != descriptor_set_source) {
      descriptor_set_source_current = descriptor_set_source;
      command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                             kLoadDescriptorSetIndexSource, 1,
                                             &descriptor_set_source, 0, nullptr);
    }

    load_constants.guest_offset = 0;
    if (source_whole_shared_memory) {
      load_constants.guest_offset = (is_base ? texture_key.base_page : texture_key.mip_page) << 12;
    }
    if (!is_base) {
      load_constants.guest_offset += guest_layout.mip_offsets_bytes[level] *
                                     (texture_resolution_scale_x * texture_resolution_scale_y);
    }
    const xenos::GuestTextureLayout::Level& level_guest_layout =
        is_base ? guest_layout.base : guest_layout.mips[level];
    u32 level_guest_pitch = level_guest_layout.row_pitch_bytes;
    if (texture_key.tiled) {
      // Shaders expect pitch in blocks for tiled textures.
      level_guest_pitch /= bytes_per_block;
      REX_ASSERT((level_guest_pitch & (xenos::kTextureTileWidthHeight - 1)) == 0);
    }
    load_constants.guest_pitch_aligned = level_guest_pitch;
    load_constants.guest_z_stride_block_rows_aligned = level_guest_layout.z_layer_stride_block_rows;
    REX_ASSERT(!is_3d_tiling || !(load_constants.guest_z_stride_block_rows_aligned &
                                  (xenos::kTextureTileWidthHeight - 1)));

    u32 level_width, level_height, level_depth;
    if (level == level_packed) {
      // The packed mip tail holds other levels at other offsets, so the extents load.
      level_width = level_guest_layout.x_extent_blocks * block_width;
      level_height = level_guest_layout.y_extent_blocks * block_height;
      level_depth = level_guest_layout.z_extent;
    } else {
      level_width = std::max(width >> level, UINT32_C(1));
      level_height = std::max(height >> level, UINT32_C(1));
      level_depth = std::max(depth >> level, UINT32_C(1));
    }
    load_constants.size_blocks[0] =
        (level_width + (block_width - 1)) / block_width * texture_resolution_scale_x;
    load_constants.size_blocks[1] =
        (level_height + (block_height - 1)) / block_height * texture_resolution_scale_y;
    load_constants.size_blocks[2] = level_depth;
    load_constants.height_texels = level_height;

    u32 group_count_x =
        (load_constants.size_blocks[0] + ((UINT32_C(1) << guest_x_blocks_per_group_log2) - 1)) >>
        guest_x_blocks_per_group_log2;
    u32 group_count_y =
        (load_constants.size_blocks[1] + ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
        kLoadGuestYBlocksPerGroupLog2;

    const HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
    load_constants.host_offset = static_cast<u32>(level_host_layout.offset_bytes);
    load_constants.host_pitch =
        load_shader_info.bytes_per_host_block * level_host_layout.x_pitch_blocks;

    command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                      sizeof(load_constants), &load_constants);

    u32 level_array_layer_stride_bytes_scaled =
        level_guest_layout.array_layer_stride_bytes *
        (texture_resolution_scale_x * texture_resolution_scale_y);
    for (u32 layer = 0; layer < array_size; ++layer) {
      if (layer != 0) {
        command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                          offsetof(LoadConstants, guest_offset),
                                          sizeof(load_constants.guest_offset),
                                          &load_constants.guest_offset);
        command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                          offsetof(LoadConstants, host_offset),
                                          sizeof(load_constants.host_offset),
                                          &load_constants.host_offset);
      }
      command_processor_.SubmitBarriers(true);
      command_buffer.CmdVkDispatch(group_count_x, group_count_y, load_constants.size_blocks[2]);
      load_constants.guest_offset += level_array_layer_stride_bytes_scaled;
      load_constants.host_offset += static_cast<u32>(level_host_layout.layer_size_bytes);
    }
  }

  if (pipeline_float_convert != VK_NULL_HANDLE) {
    REX_ASSERT(load_shader_info_float_convert != nullptr);
    static std::array<u8, 64> float_fallback_log_mask = {};
    u8 float_fallback_log_bit =
        host_format_is_signed ? static_cast<u8>(1 << 1) : static_cast<u8>(1 << 0);
    u8& float_fallback_log_state = float_fallback_log_mask[static_cast<u32>(texture_key.format)];
    if ((float_fallback_log_state & float_fallback_log_bit) == 0) {
      float_fallback_log_state |= float_fallback_log_bit;
      REXGPU_INFO("VulkanTextureCache: Using 2 pass float fallback for format {} ({})",
                  xenos::FormatInfo::Get(texture_key.format)->name,
                  host_format_is_signed ? "signed" : "unsigned");
    }
    // The normalized data must be visible and stay writable for the in place float16 pass.
    command_processor_.PushBufferMemoryBarrier(
        scratch_buffer, 0, VK_WHOLE_SIZE,
        scratch_buffer_acquisition.SetStageMask(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT),
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        scratch_buffer_acquisition.SetAccessMask(VK_ACCESS_SHADER_READ_BIT |
                                                 VK_ACCESS_SHADER_WRITE_BIT),
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    command_processor_.BindExternalComputePipeline(pipeline_float_convert);
    command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                           kLoadDescriptorSetIndexDestination, 1,
                                           &descriptor_set_dest, 0, nullptr);
    command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                           kLoadDescriptorSetIndexSource, 1, &descriptor_set_dest,
                                           0, nullptr);

    LoadConstants load_constants_float_convert;
    // Linear source and destination in the same scratch buffer, 1x1 scaling.
    load_constants_float_convert.is_tiled_3d_endian_scale =
        (static_cast<u32>(is_3d) << 1) | (UINT32_C(1) << 4) | (UINT32_C(1) << 7);
    u32 guest_x_blocks_per_group_log2_float_convert =
        load_shader_info_float_convert->GetGuestXBlocksPerGroupLog2();

    for (u32 loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
      bool is_base = loop_level == 0;
      u32 level = (level_packed == 0) ? 0 : loop_level;

      const xenos::GuestTextureLayout::Level& level_guest_layout =
          is_base ? guest_layout.base : guest_layout.mips[level];
      u32 level_width, level_height, level_depth;
      if (level == level_packed) {
        level_width = level_guest_layout.x_extent_blocks * block_width;
        level_height = level_guest_layout.y_extent_blocks * block_height;
        level_depth = level_guest_layout.z_extent;
      } else {
        level_width = std::max(width >> level, UINT32_C(1));
        level_height = std::max(height >> level, UINT32_C(1));
        level_depth = std::max(depth >> level, UINT32_C(1));
      }
      load_constants_float_convert.size_blocks[0] =
          (level_width + (block_width - 1)) / block_width * texture_resolution_scale_x;
      load_constants_float_convert.size_blocks[1] =
          (level_height + (block_height - 1)) / block_height * texture_resolution_scale_y;
      load_constants_float_convert.size_blocks[2] = level_depth;
      load_constants_float_convert.height_texels = level_height;

      u32 group_count_x = (load_constants_float_convert.size_blocks[0] +
                           ((UINT32_C(1) << guest_x_blocks_per_group_log2_float_convert) - 1)) >>
                          guest_x_blocks_per_group_log2_float_convert;
      u32 group_count_y = (load_constants_float_convert.size_blocks[1] +
                           ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
                          kLoadGuestYBlocksPerGroupLog2;

      const HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
      load_constants_float_convert.guest_offset = static_cast<u32>(level_host_layout.offset_bytes);
      load_constants_float_convert.guest_pitch_aligned =
          load_shader_info_float_convert->bytes_per_host_block * level_host_layout.x_pitch_blocks;
      load_constants_float_convert.guest_z_stride_block_rows_aligned =
          level_host_layout.y_pitch_blocks;
      load_constants_float_convert.host_offset = static_cast<u32>(level_host_layout.offset_bytes);
      load_constants_float_convert.host_pitch =
          load_shader_info_float_convert->bytes_per_host_block * level_host_layout.x_pitch_blocks;

      command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                        sizeof(load_constants_float_convert),
                                        &load_constants_float_convert);

      u32 level_array_layer_stride_bytes = static_cast<u32>(level_host_layout.layer_size_bytes);
      for (u32 layer = 0; layer < array_size; ++layer) {
        if (layer != 0) {
          command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                            offsetof(LoadConstants, guest_offset),
                                            sizeof(load_constants_float_convert.guest_offset),
                                            &load_constants_float_convert.guest_offset);
          command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                            offsetof(LoadConstants, host_offset),
                                            sizeof(load_constants_float_convert.host_offset),
                                            &load_constants_float_convert.host_offset);
        }
        command_processor_.SubmitBarriers(true);
        command_buffer.CmdVkDispatch(group_count_x, group_count_y,
                                     load_constants_float_convert.size_blocks[2]);
        load_constants_float_convert.guest_offset += level_array_layer_stride_bytes;
        load_constants_float_convert.host_offset += level_array_layer_stride_bytes;
      }
    }
  }

  // Scratch buffer offset of a level, inside the packed tail for packed levels.
  auto get_level_buffer_offset = [&](u32 level) -> VkDeviceSize {
    const HostLayout& level_host_layout =
        level != 0 ? host_layout_mips[std::min(level, level_packed)] : host_layout_base;
    VkDeviceSize offset = level_host_layout.offset_bytes;
    if (level >= level_packed) {
      u32 level_offset_blocks_x, level_offset_blocks_y, level_offset_z;
      xenos::GetPackedMipOffset(width, height, depth, guest_format, level, level_offset_blocks_x,
                                level_offset_blocks_y, level_offset_z);
      u32 level_offset_host_blocks_x = texture_resolution_scale_x * level_offset_blocks_x;
      u32 level_offset_host_blocks_y = texture_resolution_scale_y * level_offset_blocks_y;
      if (!host_format.block_compressed) {
        level_offset_host_blocks_x *= block_width;
        level_offset_host_blocks_y *= block_height;
      }
      offset += load_shader_info.bytes_per_host_block *
                (level_offset_host_blocks_x +
                 level_host_layout.x_pitch_blocks *
                     (level_offset_host_blocks_y + level_host_layout.y_pitch_blocks *
                                                       static_cast<VkDeviceSize>(level_offset_z)));
    }
    return offset;
  };

  // With gpu.vulkan.compute_blit_upload, levels go through a staging image the shader writes and
  // an image copy. A level that is not whole host blocks cannot be copied out of it, so it and the
  // levels after it keep the buffer copy, as do 3D and depth textures.
  UploadBlitPlan blit_plan;
  u32 blit_shader_index = kUploadBlitShaderNone;
  if (command_processor_.GetVulkanSettings().compute_blit_upload.Get() && !is_3d &&
      load_shader != kLoadShaderIndexDepthUnorm && load_shader != kLoadShaderIndexDepthFloat &&
      InitializeUploadBlit()) {
    blit_shader_index = GetUploadBlitShaderIndex(load_shader_info.bytes_per_host_block);
    if (blit_shader_index != kUploadBlitShaderNone &&
        upload_blit_pipelines_[blit_shader_index] != VK_NULL_HANDLE) {
      for (u32 level = level_first; level <= level_last; ++level) {
        const HostLayout& level_host_layout =
            level != 0 ? host_layout_mips[std::min(level, level_packed)] : host_layout_base;
        // The same extent as the buffer copy below.
        u32 level_texels_x =
            ClampScaledMipCopyExtent(width, texture_resolution_scale_x, level,
                                     level_host_layout.x_pitch_blocks * host_block_width);
        u32 level_texels_y =
            ClampScaledMipCopyExtent(height, texture_resolution_scale_y, level,
                                     level_host_layout.y_pitch_blocks * host_block_height);
        if (!blit_plan.AddLevel(level, get_level_buffer_offset(level),
                                level_host_layout.x_pitch_blocks,
                                level_host_layout.layer_size_bytes, level_texels_x, level_texels_y,
                                host_block_width, host_block_height,
                                load_shader_info.bytes_per_host_block, array_size)) {
          break;
        }
      }
    }
  }
  VkImage blit_staging_image = VK_NULL_HANDLE;
  VkImageLayout blit_staging_layout = VK_IMAGE_LAYOUT_GENERAL;
  if (blit_plan.level_count &&
      AcquireUploadBlitStaging(blit_shader_index, blit_plan.columns, blit_plan.rows, array_size)) {
    UploadBlitStaging& staging = upload_blit_staging_[blit_shader_index];
    // The staging image first, so a set is not allocated for an upload that falls back.
    VkDescriptorSet blit_descriptor_set = command_processor_.AllocateSingleTransientDescriptor(
        VulkanCommandProcessor::SingleTransientDescriptorLayout::kStorageBufferAndImageCompute);
    if (blit_descriptor_set != VK_NULL_HANDLE) {
      VkDescriptorBufferInfo blit_source_buffer_info;
      blit_source_buffer_info.buffer = scratch_buffer;
      blit_source_buffer_info.offset = 0;
      blit_source_buffer_info.range = host_buffer_size;
      VkDescriptorImageInfo blit_dest_image_info;
      blit_dest_image_info.sampler = VK_NULL_HANDLE;
      blit_dest_image_info.imageView = staging.view;
      blit_dest_image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      std::array<VkWriteDescriptorSet, 2> blit_write_descriptor_sets;
      for (VkWriteDescriptorSet& blit_write_descriptor_set : blit_write_descriptor_sets) {
        blit_write_descriptor_set.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        blit_write_descriptor_set.pNext = nullptr;
        blit_write_descriptor_set.dstSet = blit_descriptor_set;
        blit_write_descriptor_set.dstArrayElement = 0;
        blit_write_descriptor_set.descriptorCount = 1;
        blit_write_descriptor_set.pImageInfo = nullptr;
        blit_write_descriptor_set.pBufferInfo = nullptr;
        blit_write_descriptor_set.pTexelBufferView = nullptr;
      }
      blit_write_descriptor_sets[0].dstBinding = 0;
      blit_write_descriptor_sets[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      blit_write_descriptor_sets[0].pBufferInfo = &blit_source_buffer_info;
      blit_write_descriptor_sets[1].dstBinding = 1;
      blit_write_descriptor_sets[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      blit_write_descriptor_sets[1].pImageInfo = &blit_dest_image_info;
      dfn.vkUpdateDescriptorSets(device, static_cast<u32>(blit_write_descriptor_sets.size()),
                                 blit_write_descriptor_sets.data(), 0, nullptr);

      command_processor_.PushBufferMemoryBarrier(
          scratch_buffer, 0, VK_WHOLE_SIZE,
          scratch_buffer_acquisition.SetStageMask(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT),
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          scratch_buffer_acquisition.SetAccessMask(VK_ACCESS_SHADER_READ_BIT),
          VK_ACCESS_SHADER_READ_BIT);
      // The staging image stays in GENERAL, which the copy reads too. After the first upload, the
      // previous copy out of it must finish before the shader overwrites it.
      bool staging_initialized = staging.layout == VK_IMAGE_LAYOUT_GENERAL;
      command_processor_.PushImageMemoryBarrier(
          staging.image,
          staging_initialized ? gpu::vulkan::objects::BuildSubresourceRange(
                                    VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, array_size)
                              : gpu::vulkan::objects::BuildSubresourceRange(),
          staging_initialized ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          staging_initialized ? VK_ACCESS_TRANSFER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT,
          staging.layout, VK_IMAGE_LAYOUT_GENERAL);
      staging.layout = VK_IMAGE_LAYOUT_GENERAL;
      command_processor_.SubmitBarriers(true);

      command_processor_.BindExternalComputePipeline(upload_blit_pipelines_[blit_shader_index]);
      command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                             upload_blit_pipeline_layout_, 0, 1,
                                             &blit_descriptor_set, 0, nullptr);
      // Levels write disjoint staging rows, so no barriers between them.
      for (u32 i = 0; i < blit_plan.level_count; ++i) {
        const UploadBlitConstants& blit_constants = blit_plan.levels[i].constants;
        command_buffer.CmdVkPushConstants(upload_blit_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                          0, sizeof(blit_constants), &blit_constants);
        command_buffer.CmdVkDispatch((blit_constants.size_blocks[0] + 7) / 8,
                                     (blit_constants.size_blocks[1] + 7) / 8, array_size);
      }

      command_processor_.PushImageMemoryBarrier(
          staging.image,
          gpu::vulkan::objects::BuildSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                                      array_size),
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
          VK_IMAGE_LAYOUT_GENERAL);
      blit_staging_image = staging.image;
      blit_staging_layout = staging.layout;
    }
  }
  // Levels the blit did not take are copied from the buffer.
  u32 copy_level_first =
      blit_staging_image != VK_NULL_HANDLE ? level_first + blit_plan.level_count : level_first;

  if (copy_level_first <= level_last) {
    command_processor_.PushBufferMemoryBarrier(
        scratch_buffer, 0, VK_WHOLE_SIZE,
        scratch_buffer_acquisition.SetStageMask(VK_PIPELINE_STAGE_TRANSFER_BIT),
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        scratch_buffer_acquisition.SetAccessMask(VK_ACCESS_TRANSFER_READ_BIT),
        VK_ACCESS_TRANSFER_READ_BIT);
  }
  vulkan_texture.MarkAsUsed();
  VulkanTexture::Usage texture_old_usage =
      vulkan_texture.SetUsage(VulkanTexture::Usage::kTransferDestination);
  if (texture_old_usage != VulkanTexture::Usage::kTransferDestination) {
    VkPipelineStageFlags texture_src_stage_mask, texture_dst_stage_mask;
    VkAccessFlags texture_src_access_mask, texture_dst_access_mask;
    VkImageLayout texture_old_layout, texture_new_layout;
    GetTextureUsageMasks(texture_old_usage, texture_src_stage_mask, texture_src_access_mask,
                         texture_old_layout);
    GetTextureUsageMasks(VulkanTexture::Usage::kTransferDestination, texture_dst_stage_mask,
                         texture_dst_access_mask, texture_new_layout);
    command_processor_.PushImageMemoryBarrier(
        vulkan_texture.GetImage(), gpu::vulkan::objects::BuildSubresourceRange(),
        texture_src_stage_mask, texture_dst_stage_mask, texture_src_access_mask,
        texture_dst_access_mask, texture_old_layout, texture_new_layout);
  } else {
    // Orders this copy after an earlier upload to the image in the same submission. The masks
    // match on both sides, so the barrier must not be skipped as a no-op.
    command_processor_.PushImageMemoryBarrier(
        vulkan_texture.GetImage(), gpu::vulkan::objects::BuildSubresourceRange(),
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  }
  command_processor_.SubmitBarriers(true);
  if (blit_staging_image != VK_NULL_HANDLE) {
    // Size-compatible formats: a staging texel is one host block, so for a compressed texture the
    // extent is in blocks and the texture receives it times the block size.
    VkImageCopy* blit_copy_regions = command_buffer.CmdVkCopyImageEmplace(
        blit_staging_image, blit_staging_layout, vulkan_texture.GetImage(),
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit_plan.level_count);
    for (u32 i = 0; i < blit_plan.level_count; ++i) {
      const UploadBlitLevel& blit_level = blit_plan.levels[i];
      VkImageCopy& blit_copy_region = blit_copy_regions[i];
      blit_copy_region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      blit_copy_region.srcSubresource.mipLevel = 0;
      blit_copy_region.srcSubresource.baseArrayLayer = 0;
      blit_copy_region.srcSubresource.layerCount = array_size;
      blit_copy_region.srcOffset = {0, static_cast<i32>(blit_level.constants.dest_offset_y), 0};
      blit_copy_region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      blit_copy_region.dstSubresource.mipLevel = blit_level.level;
      blit_copy_region.dstSubresource.baseArrayLayer = 0;
      blit_copy_region.dstSubresource.layerCount = array_size;
      blit_copy_region.dstOffset = {0, 0, 0};
      blit_copy_region.extent = {blit_level.constants.size_blocks[0],
                                 blit_level.constants.size_blocks[1], 1};
    }
  }
  if (copy_level_first > level_last) {
    return true;
  }
  VkBufferImageCopy* copy_regions = command_buffer.CmdVkCopyBufferToImageEmplace(
      scratch_buffer, vulkan_texture.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      level_last - copy_level_first + 1);
  for (u32 level = copy_level_first; level <= level_last; ++level) {
    VkBufferImageCopy& copy_region = copy_regions[level - copy_level_first];
    const HostLayout& level_host_layout =
        level != 0 ? host_layout_mips[std::min(level, level_packed)] : host_layout_base;
    copy_region.bufferOffset = get_level_buffer_offset(level);
    copy_region.bufferRowLength = level_host_layout.x_pitch_blocks * host_block_width;
    copy_region.bufferImageHeight = level_host_layout.y_pitch_blocks * host_block_height;
    copy_region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy_region.imageSubresource.mipLevel = level;
    copy_region.imageSubresource.baseArrayLayer = 0;
    copy_region.imageSubresource.layerCount = array_size;
    copy_region.imageOffset.x = 0;
    copy_region.imageOffset.y = 0;
    copy_region.imageOffset.z = 0;
    // A scaled host mip can be a row or column larger than the footprint, so the copy is
    // clamped to stay inside the buffer.
    copy_region.imageExtent.width = ClampScaledMipCopyExtent(width, texture_resolution_scale_x,
                                                             level, copy_region.bufferRowLength);
    copy_region.imageExtent.height = ClampScaledMipCopyExtent(height, texture_resolution_scale_y,
                                                              level, copy_region.bufferImageHeight);
    copy_region.imageExtent.depth = std::max(depth >> level, UINT32_C(1));
  }

  return true;
}

void VulkanTextureCache::GenerateScaledMips(VulkanTexture& texture, u32 level_mask) {
  const TextureKey& key = texture.GetKey();
  REX_ASSERT(level_mask && !(level_mask & 1) && !(level_mask >> (key.mip_max_level + 1)));
  bool is_3d = key.dimension == xenos::DataDimension::k3D;
  u32 depth_or_array_size = key.GetDepthOrArraySize();
  u32 depth = is_3d ? depth_or_array_size : 1;
  u32 array_size = is_3d ? 1 : depth_or_array_size;
  VkImage image = texture.GetImage();
  DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();

  texture.MarkAsUsed();
  VulkanTexture::Usage old_usage = texture.SetUsage(VulkanTexture::Usage::kTransferDestination);
  if (old_usage != VulkanTexture::Usage::kTransferDestination) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    VkImageLayout old_layout, new_layout;
    GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
    GetTextureUsageMasks(VulkanTexture::Usage::kTransferDestination, dst_stage_mask,
                         dst_access_mask, new_layout);
    command_processor_.PushImageMemoryBarrier(image, gpu::vulkan::objects::BuildSubresourceRange(),
                                              src_stage_mask, dst_stage_mask, src_access_mask,
                                              dst_access_mask, old_layout, new_layout);
  }

  u32 levels_remaining = level_mask;
  u32 level;
  while (rex::bit_scan_forward(levels_remaining, &level)) {
    levels_remaining &= ~(UINT32_C(1) << level);
    // The level above was written by the upload or the previous blit.
    command_processor_.PushImageMemoryBarrier(
        image,
        gpu::vulkan::objects::BuildSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0,
                                                    array_size),
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    command_processor_.SubmitBarriers(true);
    ScaledMipGeneration mip =
        GetScaledMipGeneration(key.GetWidth(), key.GetHeight(), depth, GetDrawResolutionScaleX(),
                               GetDrawResolutionScaleY(), level);
    VkImageBlit region;
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.mipLevel = level - 1;
    region.srcSubresource.baseArrayLayer = 0;
    region.srcSubresource.layerCount = array_size;
    region.srcOffsets[0] = {0, 0, 0};
    region.srcOffsets[1] = {static_cast<i32>(mip.src_width), static_cast<i32>(mip.src_height),
                            static_cast<i32>(mip.src_depth)};
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.mipLevel = level;
    region.dstSubresource.baseArrayLayer = 0;
    region.dstSubresource.layerCount = array_size;
    region.dstOffsets[0] = {0, 0, 0};
    region.dstOffsets[1] = {static_cast<i32>(mip.dst_width), static_cast<i32>(mip.dst_height),
                            static_cast<i32>(mip.dst_depth)};
    command_buffer.CmdVkBlitImage(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                                  texture.GetScaledMipFilter());
    // The usage says transfer target, so the source level goes back to it.
    command_processor_.PushImageMemoryBarrier(
        image,
        gpu::vulkan::objects::BuildSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0,
                                                    array_size),
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  }
  command_processor_.SubmitBarriers(true);
}

bool VulkanTextureCache::InitializeUploadBlit() {
  if (upload_blit_initialized_) {
    return upload_blit_pipeline_layout_ != VK_NULL_HANDLE;
  }
  upload_blit_initialized_ = true;
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanInstance::Functions& ifn =
      vulkan_device->GetVulkanInstance()->GetFunctions();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  VkDescriptorSetLayout descriptor_set_layout =
      command_processor_.GetSingleTransientDescriptorLayout(
          VulkanCommandProcessor::SingleTransientDescriptorLayout::kStorageBufferAndImageCompute);
  if (descriptor_set_layout == VK_NULL_HANDLE) {
    return false;
  }
  VkPushConstantRange push_constant_range;
  push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_constant_range.offset = 0;
  push_constant_range.size = sizeof(UploadBlitConstants);
  VkPipelineLayoutCreateInfo pipeline_layout_create_info;
  pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_create_info.pNext = nullptr;
  pipeline_layout_create_info.flags = 0;
  pipeline_layout_create_info.setLayoutCount = 1;
  pipeline_layout_create_info.pSetLayouts = &descriptor_set_layout;
  pipeline_layout_create_info.pushConstantRangeCount = 1;
  pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                 &upload_blit_pipeline_layout_) != VK_SUCCESS) {
    upload_blit_pipeline_layout_ = VK_NULL_HANDLE;
    REXGPU_WARN(
        "VulkanTextureCache: Failed to create the upload blit pipeline layout, textures will be "
        "uploaded with buffer copies");
    return false;
  }

  static const std::pair<const u32*, size_t> kShaders[kUploadBlitShaderCount] = {
      {shaders::kTextureUploadBlit32BPBCS, sizeof(shaders::kTextureUploadBlit32BPBCS)},
      {shaders::kTextureUploadBlit64BPBCS, sizeof(shaders::kTextureUploadBlit64BPBCS)},
      {shaders::kTextureUploadBlit128BPBCS, sizeof(shaders::kTextureUploadBlit128BPBCS)},
  };
  for (u32 i = 0; i < kUploadBlitShaderCount; ++i) {
    // Storage support for the staging format is checked, a null pipeline keeps the buffer copy.
    VkFormatProperties format_properties;
    ifn.vkGetPhysicalDeviceFormatProperties(vulkan_device->GetPhysicalDevice(),
                                            kUploadBlitStagingFormats[i], &format_properties);
    if (!(format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
      continue;
    }
    upload_blit_pipelines_[i] = gpu::vulkan::objects::CreateComputePipeline(
        vulkan_device, upload_blit_pipeline_layout_, kShaders[i].first, kShaders[i].second);
    if (upload_blit_pipelines_[i] == VK_NULL_HANDLE) {
      REXGPU_WARN("VulkanTextureCache: Failed to create upload blit pipeline {}", i);
    }
  }
  return true;
}

bool VulkanTextureCache::AcquireUploadBlitStaging(u32 shader_index, u32 width, u32 height,
                                                  u32 layers) {
  UploadBlitStaging& staging = upload_blit_staging_[shader_index];
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->GetProperties();
  UploadBlitStagingDecision decision = ChooseUploadBlitStaging(
      staging.image != VK_NULL_HANDLE ? staging.size : UploadBlitStagingSize{},
      {width, height, layers}, GetUploadBlitTexelBytes(shader_index), staging.failed_bytes,
      device_properties.maxImageDimension2D, device_properties.maxImageArrayLayers);
  if (decision.action == UploadBlitStagingAction::kReuse) {
    return true;
  }
  if (decision.action == UploadBlitStagingAction::kDecline) {
    return false;
  }

  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VkFormat format = kUploadBlitStagingFormats[shader_index];
  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): set before use
  VkImageCreateInfo image_create_info = {};
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.format = format;
  image_create_info.extent = {decision.size.width, decision.size.height, 1};
  image_create_info.mipLevels = 1;
  image_create_info.arrayLayers = decision.size.layers;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage image;
  VkDeviceMemory memory;
  if (!gpu::vulkan::objects::CreateDedicatedAllocationImage(
          vulkan_device, image_create_info, gpu::vulkan::objects::MemoryPurpose::kDeviceLocal,
          image, memory)) {
    REXGPU_WARN("VulkanTextureCache: Failed to create a {}x{}x{} upload blit staging image",
                decision.size.width, decision.size.height, decision.size.layers);
    staging.failed_bytes = decision.bytes;
    return false;
  }
  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.image = image;
  // An array view, so one shader serves 2D, arrays and cubes.
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
  view_create_info.format = format;
  view_create_info.subresourceRange = gpu::vulkan::objects::BuildSubresourceRange(
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, decision.size.layers);
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) != VK_SUCCESS) {
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    REXGPU_WARN("VulkanTextureCache: Failed to create the upload blit staging image view");
    staging.failed_bytes = decision.bytes;
    return false;
  }
  // The old image may be in use by a submission in flight.
  command_processor_.DestroyImageWhenIdle(staging.image, staging.view, staging.memory);
  staging.image = image;
  staging.memory = memory;
  staging.view = view;
  staging.size = decision.size;
  staging.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  staging.failed_bytes = 0;
  return true;
}

void VulkanTextureCache::UpdateHostTextureBindings(u32 fetch_constant_mask) {
  u32 bindings_remaining = fetch_constant_mask;
  u32 binding_index;
  while (rex::bit_scan_forward(bindings_remaining, &binding_index)) {
    bindings_remaining &= ~(UINT32_C(1) << binding_index);
    VulkanTextureBinding& vulkan_binding = vulkan_texture_bindings_[binding_index];
    vulkan_binding.Reset();
    const TextureBinding* binding = GetValidTextureBinding(binding_index);
    if (!binding) {
      continue;
    }
    const HostFormatPair& host_format_pair = GetHostFormatPair(binding->key);
    bool uses_unsigned = xenos::HasNonSignedComponent(binding->swizzled_signs);
    bool uses_signed = xenos::HasSignedComponent(binding->swizzled_signs);
    xenos::TextureFormat format = binding->key.format;
    if (uses_unsigned && host_format_pair.format_unsigned.format == VK_FORMAT_UNDEFINED) {
      unsupported_format_features_used_[static_cast<u32>(format)] |= kUnsupportedUnormBit;
    }
    if (uses_signed && host_format_pair.format_signed.format == VK_FORMAT_UNDEFINED) {
      unsupported_format_features_used_[static_cast<u32>(format)] |= kUnsupportedSnormBit;
    }
    if (IsSignedVersionSeparateForFormat(binding->key)) {
      if (binding->texture && uses_unsigned &&
          host_format_pair.format_unsigned.format != VK_FORMAT_UNDEFINED) {
        vulkan_binding.image_view_unsigned =
            static_cast<VulkanTexture*>(binding->texture)->GetView(false, binding->host_swizzle);
      }
      if (binding->texture_signed && uses_signed &&
          host_format_pair.format_signed.format != VK_FORMAT_UNDEFINED) {
        vulkan_binding.image_view_signed = static_cast<VulkanTexture*>(binding->texture_signed)
                                               ->GetView(true, binding->host_swizzle);
      }
    } else {
      VulkanTexture* texture = static_cast<VulkanTexture*>(binding->texture);
      if (texture) {
        if (uses_unsigned && host_format_pair.format_unsigned.format != VK_FORMAT_UNDEFINED) {
          vulkan_binding.image_view_unsigned = texture->GetView(false, binding->host_swizzle);
        }
        if (uses_signed && host_format_pair.format_signed.format != VK_FORMAT_UNDEFINED) {
          vulkan_binding.image_view_signed = texture->GetView(true, binding->host_swizzle);
        }
      }
    }
  }
}

VulkanTextureCache::VulkanTexture::VulkanTexture(VulkanTextureCache& texture_cache,
                                                 const TextureKey& key, VkImage image,
                                                 VmaAllocation allocation, bool track_usage)
    : Texture(texture_cache, key, track_usage), image_(image), allocation_(allocation) {
  VmaAllocationInfo allocation_info;
  vmaGetAllocationInfo(texture_cache.vma_allocator_, allocation_, &allocation_info);
  SetHostMemoryUsage(static_cast<u64>(allocation_info.size));
}

VulkanTextureCache::VulkanTexture::~VulkanTexture() {
  const VulkanTextureCache& vulkan_texture_cache =
      static_cast<const VulkanTextureCache&>(GetTextureCache());
  const gpu::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  for (const auto& view_pair : views_) {
    dfn.vkDestroyImageView(device, view_pair.second, nullptr);
  }
  if (image_view_3d_as_2d_unsigned_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, image_view_3d_as_2d_unsigned_, nullptr);
  }
  if (image_view_3d_as_2d_signed_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, image_view_3d_as_2d_signed_, nullptr);
  }
  vmaDestroyImage(vulkan_texture_cache.vma_allocator_, image_, allocation_);
}

VkImageView VulkanTextureCache::VulkanTexture::GetView(bool is_signed, u32 host_swizzle,
                                                       bool is_array) {
  xenos::DataDimension dimension = GetKey().dimension;
  if (dimension == xenos::DataDimension::k3D || dimension == xenos::DataDimension::kCube) {
    is_array = false;
  }

  const VulkanTextureCache& vulkan_texture_cache =
      static_cast<const VulkanTextureCache&>(GetTextureCache());

  ViewKey view_key;

  const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(GetKey());
  VkFormat format =
      (is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned).format;
  if (format == VK_FORMAT_UNDEFINED) {
    return VK_NULL_HANDLE;
  }
  // Unsigned and signed share one view when the formats match within an image.
  view_key.is_signed_separate_view = is_signed && (host_format_pair.format_signed.format !=
                                                   host_format_pair.format_unsigned.format);

  const gpu::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();

  if (!vulkan_device->GetProperties().imageViewFormatSwizzle) {
    host_swizzle = xenos::REXGPU_SWIZZLE_RGBA;
  }
  view_key.host_swizzle = host_swizzle;

  view_key.is_array = static_cast<u32>(is_array);

  auto it = views_.find(view_key);
  if (it != views_.end()) {
    return it->second;
  }

  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VkImageViewCreateInfo view_create_info;
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = nullptr;
  view_create_info.flags = 0;
  view_create_info.image = GetImage();
  view_create_info.format = format;
  view_create_info.components.r = GetComponentSwizzle(host_swizzle, 0);
  view_create_info.components.g = GetComponentSwizzle(host_swizzle, 1);
  view_create_info.components.b = GetComponentSwizzle(host_swizzle, 2);
  view_create_info.components.a = GetComponentSwizzle(host_swizzle, 3);
  view_create_info.subresourceRange = gpu::vulkan::objects::BuildSubresourceRange();
  switch (dimension) {
    case xenos::DataDimension::k3D:
      view_create_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
      break;
    case xenos::DataDimension::kCube:
      view_create_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
      break;
    default:
      if (is_array) {
        view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      } else {
        view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_create_info.subresourceRange.layerCount = 1;
      }
      break;
  }
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) != VK_SUCCESS) {
    REXGPU_FAIL(VK_NULL_HANDLE,
                "VulkanTextureCache: Failed to create an image view for Vulkan format "
                "{} ({}signed) with swizzle 0x{:3X}",
                static_cast<u32>(format), is_signed ? "" : "un", host_swizzle);
  }
  views_.emplace(view_key, view);
  return view;
}

VkImageView VulkanTextureCache::VulkanTexture::GetOrCreate3DAs2DImageView(bool is_signed,
                                                                          u32 host_swizzle) {
  if (!GetTextureCache().GetXenosSettings().texture_3d_to_2d.Get()) {
    return VK_NULL_HANDLE;
  }

  VkImageView& cached_view =
      is_signed ? image_view_3d_as_2d_signed_ : image_view_3d_as_2d_unsigned_;
  if (cached_view != VK_NULL_HANDLE) {
    return cached_view;
  }

  VulkanTextureCache& vulkan_texture_cache = static_cast<VulkanTextureCache&>(GetTextureCache());

  if (!texture_3d_as_2d_) {
    const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(GetKey());
    VkFormat texture_3d_as_2d_format = host_format_pair.format_unsigned.format;
    if (texture_3d_as_2d_format == VK_FORMAT_UNDEFINED) {
      texture_3d_as_2d_format = host_format_pair.format_signed.format;
    }
    if (texture_3d_as_2d_format == VK_FORMAT_UNDEFINED) {
      return VK_NULL_HANDLE;
    }

    // A scaled resolve loads scaled, so the wrapper has the host size of the texture.
    const TextureHostExtent host_extent = vulkan_texture_cache.GetHostExtent(GetKey());
    const VkImageCreateInfo image_create_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = texture_3d_as_2d_format,
        .extent = {.width = host_extent.width, .height = host_extent.height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};

    VmaAllocationCreateInfo allocation_create_info = {};
    allocation_create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage image_2d;
    VmaAllocation allocation_2d;
    if (vmaCreateImage(vulkan_texture_cache.vma_allocator_, &image_create_info,
                       &allocation_create_info, &image_2d, &allocation_2d, nullptr) != VK_SUCCESS) {
      REXGPU_FAIL(VK_NULL_HANDLE, "VulkanTextureCache: Failed to create 3D as 2D wrapper image");
    }

    TextureKey key_2d = GetKey();
    key_2d.depth_or_array_size_minus_1 = 0;
    key_2d.mip_max_level = 0;
    texture_3d_as_2d_ = std::make_unique<VulkanTexture>(vulkan_texture_cache, key_2d, image_2d,
                                                        allocation_2d, false);
    texture_3d_as_2d_->SetForceLoad3DTiling(true);

    if (!vulkan_texture_cache.LoadTextureData(*texture_3d_as_2d_)) {
      REXGPU_ERROR("VulkanTextureCache: Failed to load 3D as 2D wrapper data");
      texture_3d_as_2d_.reset();
      return VK_NULL_HANDLE;
    }

    if (!vulkan_texture_cache.command_processor_.PushImageMemoryBarrier(
            texture_3d_as_2d_->GetImage(), gpu::vulkan::objects::BuildSubresourceRange(),
            VK_PIPELINE_STAGE_TRANSFER_BIT, vulkan_texture_cache.guest_shader_pipeline_stages_,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
      texture_3d_as_2d_.reset();
      return VK_NULL_HANDLE;
    }
    texture_3d_as_2d_->SetUsage(Usage::kGuestShaderSampled);
  }

  const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(GetKey());
  VkFormat view_format =
      (is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned).format;
  if (view_format == VK_FORMAT_UNDEFINED) {
    return VK_NULL_HANDLE;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();
  if (!vulkan_device->GetProperties().imageViewFormatSwizzle) {
    host_swizzle = xenos::REXGPU_SWIZZLE_RGBA;
  }

  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = nullptr;
  view_create_info.flags = 0;
  view_create_info.image = texture_3d_as_2d_->GetImage();
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
  view_create_info.format = view_format;
  view_create_info.components.r = GetComponentSwizzle(host_swizzle, 0);
  view_create_info.components.g = GetComponentSwizzle(host_swizzle, 1);
  view_create_info.components.b = GetComponentSwizzle(host_swizzle, 2);
  view_create_info.components.a = GetComponentSwizzle(host_swizzle, 3);
  view_create_info.subresourceRange = gpu::vulkan::objects::BuildSubresourceRange();
  view_create_info.subresourceRange.layerCount = 1;

  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &cached_view) != VK_SUCCESS) {
    REXGPU_FAIL(VK_NULL_HANDLE, "VulkanTextureCache: Failed to create 3D as 2D wrapper image view");
  }

  return cached_view;
}

bool VulkanTextureCache::VulkanTexture::Reload3DAs2DIfOutdated() {
  if (!texture_3d_as_2d_) {
    return true;
  }
  // The wrapper watches its own copy of the guest data, so a write leaves it outdated here.
  VulkanTextureCache& vulkan_texture_cache = static_cast<VulkanTextureCache&>(GetTextureCache());
  if (!vulkan_texture_cache.LoadTextureData(*texture_3d_as_2d_)) {
    REXGPU_ERROR("VulkanTextureCache: Failed to reload 3D as 2D wrapper data");
    return false;
  }
  Usage old_usage = texture_3d_as_2d_->SetUsage(Usage::kGuestShaderSampled);
  if (old_usage != Usage::kGuestShaderSampled) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    VkImageLayout old_layout, new_layout;
    vulkan_texture_cache.GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask,
                                              old_layout);
    vulkan_texture_cache.GetTextureUsageMasks(Usage::kGuestShaderSampled, dst_stage_mask,
                                              dst_access_mask, new_layout);
    vulkan_texture_cache.command_processor_.PushImageMemoryBarrier(
        texture_3d_as_2d_->GetImage(), gpu::vulkan::objects::BuildSubresourceRange(),
        src_stage_mask, dst_stage_mask, src_access_mask, dst_access_mask, old_layout, new_layout);
  }
  return true;
}

VulkanTextureCache::VulkanTextureCache(Key, const xenos::RegisterFile& register_file,
                                       const XenosSettings& settings,
                                       VulkanSharedMemory& shared_memory,
                                       u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                                       VulkanCommandProcessor& command_processor,
                                       VkPipelineStageFlags guest_shader_pipeline_stages)
    : TextureCache(register_file, settings, shared_memory, draw_resolution_scale_x,
                   draw_resolution_scale_y),
      command_processor_(command_processor),
      guest_shader_pipeline_stages_(guest_shader_pipeline_stages) {}

bool VulkanTextureCache::InitializeScaledResolveBuffer() {
  REX_ASSERT(IsDrawResolutionScaled());

  u64 scale_area =
      static_cast<u64>(GetDrawResolutionScaleX()) * static_cast<u64>(GetDrawResolutionScaleY());
  scaled_resolve_buffer_size_ = static_cast<u64>(SharedMemory::kBufferSize) * scale_area;

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  const VkBufferCreateFlags sparse_flags =
      VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;

  VkBufferCreateInfo buffer_create_info;
  buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_create_info.pNext = nullptr;
  buffer_create_info.flags = sparse_flags;
  buffer_create_info.size = scaled_resolve_buffer_size_;
  buffer_create_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  buffer_create_info.queueFamilyIndexCount = 0;
  buffer_create_info.pQueueFamilyIndices = nullptr;

  if (vulkan_device->GetProperties().sparseResidencyBuffer &&
      dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &scaled_resolve_buffer_) ==
          VK_SUCCESS) {
    VkMemoryRequirements memory_requirements;
    dfn.vkGetBufferMemoryRequirements(device, scaled_resolve_buffer_, &memory_requirements);
    if (rex::bit_scan_forward(
            memory_requirements.memoryTypeBits & vulkan_device->GetMemoryTypes().device_local,
            &scaled_resolve_buffer_memory_type_)) {
      u32 alignment_log2;
      rex::bit_scan_forward(std::max(memory_requirements.alignment, static_cast<VkDeviceSize>(1)),
                            &alignment_log2);
      u32 size_log2 = rex::log2_ceil(scaled_resolve_buffer_size_);
      u32 preferred_log2 = std::max(static_cast<u32>(0), size_log2 - static_cast<u32>(10));
      scaled_resolve_sparse_granularity_log2_ =
          std::max(alignment_log2, std::max(static_cast<u32>(22), preferred_log2));
      scaled_resolve_sparse_granularity_log2_ =
          std::min(scaled_resolve_sparse_granularity_log2_, size_log2);
      u32 allocation_count_log2 =
          std::max(static_cast<u32>(6), size_log2 - scaled_resolve_sparse_granularity_log2_);
      scaled_resolve_sparse_allocated_.resize(static_cast<size_t>(1)
                                              << (allocation_count_log2 - static_cast<u32>(6)));
      scaled_resolve_buffer_sparse_ = true;
    } else {
      dfn.vkDestroyBuffer(device, scaled_resolve_buffer_, nullptr);
      scaled_resolve_buffer_ = VK_NULL_HANDLE;
    }
  }

  if (scaled_resolve_buffer_ == VK_NULL_HANDLE) {
    buffer_create_info.flags = 0;
    if (!gpu::vulkan::objects::CreateDedicatedAllocationBuffer(
            vulkan_device, scaled_resolve_buffer_size_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            gpu::vulkan::objects::MemoryPurpose::kDeviceLocal, scaled_resolve_buffer_,
            scaled_resolve_buffer_memory_.emplace_back(), &scaled_resolve_buffer_memory_type_)) {
      REXGPU_FAIL(false,
                  "VulkanTextureCache: Failed to create a scaled resolve buffer with "
                  "{} MB address space",
                  scaled_resolve_buffer_size_ >> 20);
    }
    scaled_resolve_buffer_sparse_ = false;
    scaled_resolve_sparse_granularity_log2_ = UINT32_MAX;
    scaled_resolve_sparse_allocated_.clear();
  }

  scaled_resolve_last_usage_write_ = false;
  scaled_resolve_last_written_range_ = std::make_pair(static_cast<u64>(0), static_cast<u64>(0));
  return true;
}

void VulkanTextureCache::ShutdownScaledResolveBuffer() {
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, scaled_resolve_buffer_);
  for (VkDeviceMemory memory : scaled_resolve_buffer_memory_) {
    dfn.vkFreeMemory(device, memory, nullptr);
  }
  scaled_resolve_buffer_memory_.clear();
  scaled_resolve_sparse_allocated_.clear();
  scaled_resolve_buffer_size_ = 0;
  scaled_resolve_buffer_sparse_ = false;
  scaled_resolve_buffer_memory_type_ = UINT32_MAX;
  scaled_resolve_sparse_granularity_log2_ = UINT32_MAX;
  scaled_resolve_last_usage_write_ = false;
  scaled_resolve_last_written_range_ = std::make_pair(static_cast<u64>(0), static_cast<u64>(0));
}

bool VulkanTextureCache::GetScaledResolveRange(u32 start_unscaled, u32 length_unscaled,
                                               u32 length_scaled_alignment_log2,
                                               u64& start_scaled_out,
                                               u64& length_scaled_out) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }
  if (length_unscaled == 0) {
    start_scaled_out = 0;
    length_scaled_out = 0;
    return true;
  }
  if (start_unscaled > SharedMemory::kBufferSize ||
      (SharedMemory::kBufferSize - start_unscaled) < length_unscaled) {
    return false;
  }

  u64 scale_area =
      static_cast<u64>(GetDrawResolutionScaleX()) * static_cast<u64>(GetDrawResolutionScaleY());
  u64 start_scaled = static_cast<u64>(start_unscaled) * scale_area;
  u64 length_scaled = static_cast<u64>(length_unscaled) * scale_area;
  u64 alignment = static_cast<u64>(1) << length_scaled_alignment_log2;
  length_scaled = rex::RoundUpPow2(length_scaled, alignment);

  if (start_scaled > scaled_resolve_buffer_size_ ||
      length_scaled > scaled_resolve_buffer_size_ - start_scaled) {
    return false;
  }

  start_scaled_out = start_scaled;
  length_scaled_out = length_scaled;
  return true;
}

bool VulkanTextureCache::AllocateScaledResolveBuffer(u64 start_scaled, u64 length_scaled) {
  if (!length_scaled || !scaled_resolve_buffer_sparse_) {
    return true;
  }
  u32 allocation_first = static_cast<u32>(start_scaled >> scaled_resolve_sparse_granularity_log2_);
  u32 allocation_last = static_cast<u32>((start_scaled + (length_scaled - 1)) >>
                                         scaled_resolve_sparse_granularity_log2_);
  while (true) {
    std::pair<size_t, size_t> allocation_range =
        rex::GetNextRangeUnset(scaled_resolve_sparse_allocated_.data(), allocation_first,
                               allocation_last - allocation_first + 1);
    if (!allocation_range.second) {
      break;
    }

    const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
    const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
    const VkDevice device = vulkan_device->GetDevice();

    VkMemoryAllocateInfo memory_allocate_info;
    memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    memory_allocate_info.pNext = nullptr;
    memory_allocate_info.allocationSize = static_cast<VkDeviceSize>(allocation_range.second)
                                          << scaled_resolve_sparse_granularity_log2_;
    memory_allocate_info.memoryTypeIndex = scaled_resolve_buffer_memory_type_;
    VkDeviceMemory allocation_memory;
    if (dfn.vkAllocateMemory(device, &memory_allocate_info, nullptr, &allocation_memory) !=
        VK_SUCCESS) {
      REXGPU_FAIL(false,
                  "VulkanTextureCache: Failed to allocate sparse memory for the "
                  "scaled resolve buffer");
    }
    scaled_resolve_buffer_memory_.push_back(allocation_memory);

    VkSparseMemoryBind bind;
    bind.resourceOffset = static_cast<VkDeviceSize>(allocation_range.first)
                          << scaled_resolve_sparse_granularity_log2_;
    bind.size = memory_allocate_info.allocationSize;
    bind.memory = allocation_memory;
    bind.memoryOffset = 0;
    bind.flags = 0;
    command_processor_.SparseBindBuffer(
        scaled_resolve_buffer_, 1, &bind,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);

    rex::SetRange(scaled_resolve_sparse_allocated_.data(), allocation_range.first,
                  allocation_range.second);
    allocation_first = static_cast<u32>(allocation_range.first + allocation_range.second);
  }
  return true;
}

void VulkanTextureCache::GetScaledResolveUsageMasks(VkPipelineStageFlags& stage_mask_out,
                                                    VkAccessFlags& access_mask_out,
                                                    bool write) const {
  stage_mask_out = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  access_mask_out = VK_ACCESS_SHADER_READ_BIT;
  if (write) {
    access_mask_out |= VK_ACCESS_SHADER_WRITE_BIT;
  }
}

void VulkanTextureCache::UseScaledResolveBufferForRead() {
  if (!scaled_resolve_buffer_) {
    return;
  }
  if (!scaled_resolve_last_usage_write_ && !scaled_resolve_last_written_range_.second) {
    return;
  }

  VkPipelineStageFlags src_stage_mask, dst_stage_mask;
  VkAccessFlags src_access_mask, dst_access_mask;
  GetScaledResolveUsageMasks(src_stage_mask, src_access_mask, scaled_resolve_last_usage_write_);
  GetScaledResolveUsageMasks(dst_stage_mask, dst_access_mask, false);
  VkDeviceSize offset;
  VkDeviceSize size;
  if (!scaled_resolve_last_usage_write_) {
    offset = static_cast<VkDeviceSize>(scaled_resolve_last_written_range_.first);
    size = static_cast<VkDeviceSize>(scaled_resolve_last_written_range_.second);
  } else {
    offset = 0;
    size = VK_WHOLE_SIZE;
    scaled_resolve_last_usage_write_ = false;
  }
  command_processor_.PushBufferMemoryBarrier(
      scaled_resolve_buffer_, offset, size, src_stage_mask, dst_stage_mask, src_access_mask,
      dst_access_mask, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  scaled_resolve_last_written_range_ = std::make_pair(static_cast<u64>(0), static_cast<u64>(0));
}

void VulkanTextureCache::UseScaledResolveBufferForWrite(u64 written_start_scaled,
                                                        u64 written_length_scaled) {
  if (!scaled_resolve_buffer_) {
    return;
  }
  if (written_start_scaled > scaled_resolve_buffer_size_) {
    written_start_scaled = scaled_resolve_buffer_size_;
  }
  written_length_scaled =
      std::min(written_length_scaled, scaled_resolve_buffer_size_ - written_start_scaled);

  if (scaled_resolve_last_usage_write_ && scaled_resolve_last_written_range_.second) {
    VkPipelineStageFlags stage_mask;
    VkAccessFlags access_mask;
    GetScaledResolveUsageMasks(stage_mask, access_mask, true);
    command_processor_.PushBufferMemoryBarrier(
        scaled_resolve_buffer_, static_cast<VkDeviceSize>(scaled_resolve_last_written_range_.first),
        static_cast<VkDeviceSize>(scaled_resolve_last_written_range_.second), stage_mask,
        stage_mask, access_mask, access_mask, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        false);
  } else if (!scaled_resolve_last_usage_write_) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    GetScaledResolveUsageMasks(src_stage_mask, src_access_mask, false);
    GetScaledResolveUsageMasks(dst_stage_mask, dst_access_mask, true);
    command_processor_.PushBufferMemoryBarrier(
        scaled_resolve_buffer_, 0, VK_WHOLE_SIZE, src_stage_mask, dst_stage_mask, src_access_mask,
        dst_access_mask, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
    scaled_resolve_last_usage_write_ = true;
  }

  scaled_resolve_last_written_range_ = std::make_pair(written_start_scaled, written_length_scaled);
}

bool VulkanTextureCache::Initialize() {
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanInstance::Functions& ifn =
      vulkan_device->GetVulkanInstance()->GetFunctions();
  const VkPhysicalDevice physical_device = vulkan_device->GetPhysicalDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  const gpu::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->GetProperties();

  vma_allocator_ = gpu::vulkan::CreateVMAAllocator(vulkan_device, true);
  if (vma_allocator_ == VK_NULL_HANDLE) {
    return false;
  }

  if (IsDrawResolutionScaled() && !InitializeScaledResolveBuffer()) {
    return false;
  }

  for (size_t i = 0; i < rex::CountOf(host_formats_); ++i) {
    host_formats_[i] = kBestHostFormats[i];
  }

  constexpr VkFormatFeatureFlags kLinearFilterFeatures =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  VkFormatProperties r16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_UNORM,
                                          &r16_unorm_properties);
  VkFormatProperties r16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_SNORM,
                                          &r16_snorm_properties);
  VkFormatProperties r16g16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16_UNORM,
                                          &r16g16_unorm_properties);
  VkFormatProperties r16g16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16_SNORM,
                                          &r16g16_snorm_properties);
  VkFormatProperties r16g16b16a16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_UNORM,
                                          &r16g16b16a16_unorm_properties);
  VkFormatProperties r16g16b16a16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_SNORM,
                                          &r16g16b16a16_snorm_properties);
  VkFormatProperties r16g16b16a16_sfloat_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_SFLOAT,
                                          &r16g16b16a16_sfloat_properties);
  VkFormatProperties format_properties;
  HostFormatPair& host_format_gbgr =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP)];
  REX_ASSERT(host_format_gbgr.format_unsigned.format == VK_FORMAT_G8B8G8R8_422_UNORM_KHR);
  REX_ASSERT(host_format_gbgr.format_signed.format == VK_FORMAT_UNDEFINED);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_G8B8G8R8_422_UNORM_KHR,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_gbgr.format_unsigned.load_shader = kLoadShaderIndexGBGR8ToRGB8;
    host_format_gbgr.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_gbgr.format_unsigned.block_compressed = false;
    host_format_gbgr.unsigned_signed_compatible = false;
  }
  HostFormatPair& host_format_bgrg =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP)];
  REX_ASSERT(host_format_bgrg.format_unsigned.format == VK_FORMAT_B8G8R8G8_422_UNORM_KHR);
  REX_ASSERT(host_format_bgrg.format_signed.format == VK_FORMAT_UNDEFINED);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_B8G8R8G8_422_UNORM_KHR,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_bgrg.format_unsigned.load_shader = kLoadShaderIndexBGRG8ToRGB8;
    host_format_bgrg.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_bgrg.format_unsigned.block_compressed = false;
    host_format_bgrg.unsigned_signed_compatible = false;
  }
  HostFormatPair& host_format_r5g6b5 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_5_6_5)];
  REX_ASSERT(host_format_r5g6b5.format_unsigned.format == VK_FORMAT_R5G6B5_UNORM_PACK16);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R5G6B5_UNORM_PACK16,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_r5g6b5.format_unsigned.load_shader = kLoadShaderIndexR5G6B5ToRGBA8;
    host_format_r5g6b5.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_r5g6b5.format_unsigned.block_compressed = false;
    host_format_r5g6b5.unsigned_signed_compatible = false;
  }
  // MoltenVK lacks B4G4R4A4 sampling on some Metal devices, so RGBA4 expands to RGBA8.
  HostFormatPair& host_format_rgba4 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_4_4_4_4)];
  REX_ASSERT(host_format_rgba4.format_unsigned.format == VK_FORMAT_B4G4R4A4_UNORM_PACK16);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_B4G4R4A4_UNORM_PACK16,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_rgba4.format_unsigned.load_shader = kLoadShaderIndexRGBA4ToRGBA8;
    host_format_rgba4.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_rgba4.format_unsigned.block_compressed = false;
    host_format_rgba4.unsigned_signed_compatible = false;
  }
  // Without filterable RGBA16 UNORM, 10_11_11 decodes to it and converts to float16 in place.
  bool rgba16_norm_filterable =
      (r16g16b16a16_unorm_properties.optimalTilingFeatures & kLinearFilterFeatures) ==
          kLinearFilterFeatures &&
      (r16g16b16a16_snorm_properties.optimalTilingFeatures & kLinearFilterFeatures) ==
          kLinearFilterFeatures;
  bool rgba16_float_filterable = (r16g16b16a16_sfloat_properties.optimalTilingFeatures &
                                  kLinearFilterFeatures) == kLinearFilterFeatures;
  if (!rgba16_norm_filterable) {
    if (!rgba16_float_filterable) {
      REXGPU_FAIL(false,
                  "VulkanTextureCache: Neither normalized nor float16 RGBA16 formats are linearly "
                  "filterable for 10_11_11/11_11_10 texture fallback");
    }
    REXGPU_WARN("VulkanTextureCache: Using RGBA16 float fallback for 10_11_11 / 11_11_10 textures");
    constexpr std::array<xenos::TextureFormat, 4> kR10G11B11Formats = {
        xenos::TextureFormat::k_10_11_11,
        xenos::TextureFormat::k_11_11_10,
        xenos::TextureFormat::k_10_11_11_AS_16_16_16_16,
        xenos::TextureFormat::k_11_11_10_AS_16_16_16_16,
    };
    for (xenos::TextureFormat format : kR10G11B11Formats) {
      HostFormatPair& host_format = host_formats_[static_cast<u32>(format)];
      REX_ASSERT(host_format.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM);
      REX_ASSERT(host_format.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM);
      host_format.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      host_format.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      // Different source signednesses need separate decoded data.
      host_format.unsigned_signed_compatible = false;
    }
  }
  // textureCompressionBC is not checked because devices may expose some BC formats without it.
  HostFormatPair& host_format_dxt1 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT1)];
  REX_ASSERT(host_format_dxt1.format_unsigned.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt1.format_unsigned.load_shader = kLoadShaderIndexDXT1ToRGBA8;
    host_format_dxt1.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt1.format_unsigned.block_compressed = false;
    host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT1_AS_16_16_16_16)] =
        host_format_dxt1;
  }
  HostFormatPair& host_format_dxt2_3 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT2_3)];
  REX_ASSERT(host_format_dxt2_3.format_unsigned.format == VK_FORMAT_BC2_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC2_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt2_3.format_unsigned.load_shader = kLoadShaderIndexDXT3ToRGBA8;
    host_format_dxt2_3.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt2_3.format_unsigned.block_compressed = false;
    host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16)] =
        host_format_dxt2_3;
  }
  HostFormatPair& host_format_dxt4_5 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT4_5)];
  REX_ASSERT(host_format_dxt4_5.format_unsigned.format == VK_FORMAT_BC3_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC3_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt4_5.format_unsigned.load_shader = kLoadShaderIndexDXT5ToRGBA8;
    host_format_dxt4_5.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt4_5.format_unsigned.block_compressed = false;
    host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16)] =
        host_format_dxt4_5;
  }
  HostFormatPair& host_format_dxn = host_formats_[std::to_underlying(xenos::TextureFormat::k_DXN)];
  REX_ASSERT(host_format_dxn.format_unsigned.format == VK_FORMAT_BC5_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC5_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxn.format_unsigned.load_shader = kLoadShaderIndexDXNToRG8;
    host_format_dxn.format_unsigned.format = VK_FORMAT_R8G8_UNORM;
    host_format_dxn.format_unsigned.block_compressed = false;
  }
  HostFormatPair& host_format_dxt5a =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_DXT5A)];
  REX_ASSERT(host_format_dxt5a.format_unsigned.format == VK_FORMAT_BC4_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC4_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt5a.format_unsigned.load_shader = kLoadShaderIndexDXT5AToR8;
    host_format_dxt5a.format_unsigned.format = VK_FORMAT_R8_UNORM;
    host_format_dxt5a.format_unsigned.block_compressed = false;
  }
  // These formats have no signed sampling path.
  constexpr std::array<xenos::TextureFormat, 19> kSignedUnsupportedFormats = {
      xenos::TextureFormat::k_1_5_5_5,
      xenos::TextureFormat::k_5_6_5,
      xenos::TextureFormat::k_6_5_5,
      xenos::TextureFormat::k_2_10_10_10,
      xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP,
      xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP,
      xenos::TextureFormat::k_4_4_4_4,
      xenos::TextureFormat::k_DXT1,
      xenos::TextureFormat::k_DXT2_3,
      xenos::TextureFormat::k_DXT4_5,
      xenos::TextureFormat::k_DXN,
      xenos::TextureFormat::k_DXT5A,
      xenos::TextureFormat::k_CTX1,
      xenos::TextureFormat::k_DXT1_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16,
      xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT3A,
      xenos::TextureFormat::k_DXT3A_AS_1_1_1_1,
  };
  for (xenos::TextureFormat format : kSignedUnsupportedFormats) {
    HostFormatPair& host_format = host_formats_[static_cast<u32>(format)];
    host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
    host_format.format_signed.format = VK_FORMAT_UNDEFINED;
    host_format.format_signed.linear_filterable = false;
    host_format.unsigned_signed_compatible = false;
  }
  // 16 bit UNORM and SNORM are optional, the mandatory filterable SFLOAT is the fallback.
  VkFormatFeatureFlags norm16_required_features = kLinearFilterFeatures;
  HostFormatPair& host_format_16 = host_formats_[std::to_underlying(xenos::TextureFormat::k_16)];
  REX_ASSERT(host_format_16.format_unsigned.format == VK_FORMAT_R16_UNORM);
  if ((r16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16.format_unsigned.load_shader = kLoadShaderIndexR16UNormToFloat;
    host_format_16.format_unsigned.format = VK_FORMAT_R16_SFLOAT;
  }
  REX_ASSERT(host_format_16.format_signed.format == VK_FORMAT_R16_SNORM);
  if ((r16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16.format_signed.load_shader = kLoadShaderIndexR16SNormToFloat;
    host_format_16.format_signed.format = VK_FORMAT_R16_SFLOAT;
  }
  host_format_16.unsigned_signed_compatible =
      (host_format_16.format_unsigned.format == VK_FORMAT_R16_UNORM &&
       host_format_16.format_signed.format == VK_FORMAT_R16_SNORM) ||
      (host_format_16.format_unsigned.format == VK_FORMAT_R16_SFLOAT &&
       host_format_16.format_signed.format == VK_FORMAT_R16_SFLOAT);
  HostFormatPair& host_format_16_16 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_16_16)];
  REX_ASSERT(host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_UNORM);
  if ((r16g16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16.format_unsigned.load_shader = kLoadShaderIndexRG16UNormToFloat;
    host_format_16_16.format_unsigned.format = VK_FORMAT_R16G16_SFLOAT;
  }
  REX_ASSERT(host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SNORM);
  if ((r16g16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16.format_signed.load_shader = kLoadShaderIndexRG16SNormToFloat;
    host_format_16_16.format_signed.format = VK_FORMAT_R16G16_SFLOAT;
  }
  host_format_16_16.unsigned_signed_compatible =
      (host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_UNORM &&
       host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SNORM) ||
      (host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_SFLOAT &&
       host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SFLOAT);
  HostFormatPair& host_format_16_16_16_16 =
      host_formats_[std::to_underlying(xenos::TextureFormat::k_16_16_16_16)];
  REX_ASSERT(host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM);
  if ((r16g16b16a16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16_16_16.format_unsigned.load_shader = kLoadShaderIndexRGBA16UNormToFloat;
    host_format_16_16_16_16.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  REX_ASSERT(host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM);
  if ((r16g16b16a16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16_16_16.format_signed.load_shader = kLoadShaderIndexRGBA16SNormToFloat;
    host_format_16_16_16_16.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  host_format_16_16_16_16.unsigned_signed_compatible =
      (host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM &&
       host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM) ||
      (host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
       host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SFLOAT);

  for (size_t i = 0; i < rex::CountOf(host_formats_); ++i) {
    HostFormatPair& host_format = host_formats_[i];
    // load_shader is uninitialized for tail formats and kLoadShaderIndexUnknown may be nonzero.
    if (host_format.format_unsigned.format == VK_FORMAT_UNDEFINED) {
      host_format.format_unsigned.load_shader = kLoadShaderIndexUnknown;
    }
    REX_ASSERT(!(host_format.format_unsigned.load_shader == kLoadShaderIndexUnknown &&
                 host_format.format_unsigned.format != VK_FORMAT_UNDEFINED));
    if (host_format.format_unsigned.load_shader == kLoadShaderIndexUnknown) {
      host_format.format_unsigned.format = VK_FORMAT_UNDEFINED;
      host_format.format_unsigned.linear_filterable = false;
    }
    if (host_format.format_signed.format == VK_FORMAT_UNDEFINED) {
      host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
    }
    REX_ASSERT(!(host_format.format_signed.load_shader == kLoadShaderIndexUnknown &&
                 host_format.format_signed.format != VK_FORMAT_UNDEFINED));
    if (host_format.format_signed.load_shader == kLoadShaderIndexUnknown) {
      host_format.format_signed.format = VK_FORMAT_UNDEFINED;
      host_format.format_signed.linear_filterable = false;
    }

    if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
      ifn.vkGetPhysicalDeviceFormatProperties(physical_device, host_format.format_unsigned.format,
                                              &format_properties);
      if (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        host_format.format_unsigned.linear_filterable =
            (format_properties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
      } else {
        host_format.format_unsigned.format = VK_FORMAT_UNDEFINED;
        host_format.format_unsigned.load_shader = kLoadShaderIndexUnknown;
        host_format.format_unsigned.linear_filterable = false;
      }
    }
    if (host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      ifn.vkGetPhysicalDeviceFormatProperties(physical_device, host_format.format_signed.format,
                                              &format_properties);
      if (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        host_format.format_signed.linear_filterable =
            (format_properties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
      } else {
        host_format.format_signed.format = VK_FORMAT_UNDEFINED;
        host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
        host_format.format_signed.linear_filterable = false;
      }
    }

    const HostFormatPair& best_host_format = kBestHostFormats[i];
    const char* guest_format_name =
        xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(i))->name;
    if (best_host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
      REX_ASSERT(guest_format_name != nullptr);
      if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
        if (host_format.format_unsigned.format != best_host_format.format_unsigned.format) {
          REXGPU_INFO(
              "VulkanTextureCache: Format {} (unsigned) is supported via a "
              "fallback format (using the Vulkan format {} instead of the "
              "preferred {})",
              guest_format_name, static_cast<u32>(host_format.format_unsigned.format),
              static_cast<u32>(best_host_format.format_unsigned.format));
        }
      } else {
        REXGPU_INFO(
            "VulkanTextureCache: Format {} (unsigned) is not supported by the "
            "device (preferred Vulkan format is {})",
            guest_format_name, static_cast<u32>(best_host_format.format_unsigned.format));
      }
    }
    if (best_host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      REX_ASSERT(guest_format_name != nullptr);
      if (host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
        if (host_format.format_signed.format != best_host_format.format_signed.format) {
          REXGPU_INFO(
              "VulkanTextureCache: Format {} (signed) is supported via a "
              "fallback format (using the Vulkan format {} instead of the "
              "preferred {})",
              guest_format_name, static_cast<u32>(host_format.format_signed.format),
              static_cast<u32>(best_host_format.format_signed.format));
        }
      } else {
        REXGPU_INFO(
            "VulkanTextureCache: Format {} (signed) is not supported by the "
            "device (preferred Vulkan format is {})",
            guest_format_name, static_cast<u32>(best_host_format.format_signed.format));
      }
    }

    // Different load shaders need different data, so signednesses cannot share the image.
    if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED &&
        host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      if (host_format.format_unsigned.load_shader == host_format.format_signed.load_shader) {
        if (host_format.format_unsigned.format == host_format.format_signed.format) {
          host_format.unsigned_signed_compatible = true;
        }
      } else {
        host_format.unsigned_signed_compatible = false;
      }
      // Formats in one compatibility class must have the same block size.
      REX_ASSERT(!(host_format.unsigned_signed_compatible &&
                   host_format.format_unsigned.block_compressed !=
                       host_format.format_signed.block_compressed));
      if (host_format.unsigned_signed_compatible &&
          host_format.format_unsigned.block_compressed !=
              host_format.format_signed.block_compressed) {
        host_format.unsigned_signed_compatible = false;
      }
    } else {
      host_format.unsigned_signed_compatible = false;
    }
  }

  VkDescriptorSetLayout load_descriptor_set_layouts[kLoadDescriptorSetCount] = {};
  VkDescriptorSetLayout load_descriptor_set_layout_storage_buffer =
      command_processor_.GetSingleTransientDescriptorLayout(
          VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
  REX_ASSERT(load_descriptor_set_layout_storage_buffer != VK_NULL_HANDLE);
  load_descriptor_set_layouts[kLoadDescriptorSetIndexDestination] =
      load_descriptor_set_layout_storage_buffer;
  load_descriptor_set_layouts[kLoadDescriptorSetIndexSource] =
      load_descriptor_set_layout_storage_buffer;
  VkPushConstantRange load_pipeline_layout_push_constant_range;
  load_pipeline_layout_push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  load_pipeline_layout_push_constant_range.offset = 0;
  load_pipeline_layout_push_constant_range.size = sizeof(LoadConstants);
  VkPipelineLayoutCreateInfo load_pipeline_layout_create_info;
  load_pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  load_pipeline_layout_create_info.pNext = nullptr;
  load_pipeline_layout_create_info.flags = 0;
  load_pipeline_layout_create_info.setLayoutCount = kLoadDescriptorSetCount;
  load_pipeline_layout_create_info.pSetLayouts = load_descriptor_set_layouts;
  load_pipeline_layout_create_info.pushConstantRangeCount = 1;
  load_pipeline_layout_create_info.pPushConstantRanges = &load_pipeline_layout_push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &load_pipeline_layout_create_info, nullptr,
                                 &load_pipeline_layout_)) {
    REXGPU_FAIL(false, "VulkanTextureCache: Failed to create the texture load pipeline layout");
  }

  // Unscaled loads and resolves address shared memory through one set, or through transient sets
  // without it.
  if (CanBindWholeSharedMemory(device_properties.maxStorageBufferRange,
                               SharedMemory::kBufferSize)) {
    VkDescriptorPoolSize shared_memory_descriptor_pool_size;
    shared_memory_descriptor_pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    shared_memory_descriptor_pool_size.descriptorCount = 1;
    VkDescriptorPoolCreateInfo shared_memory_descriptor_pool_create_info;
    shared_memory_descriptor_pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    shared_memory_descriptor_pool_create_info.pNext = nullptr;
    shared_memory_descriptor_pool_create_info.flags = 0;
    shared_memory_descriptor_pool_create_info.maxSets = 1;
    shared_memory_descriptor_pool_create_info.poolSizeCount = 1;
    shared_memory_descriptor_pool_create_info.pPoolSizes = &shared_memory_descriptor_pool_size;
    if (dfn.vkCreateDescriptorPool(device, &shared_memory_descriptor_pool_create_info, nullptr,
                                   &shared_memory_descriptor_pool_) == VK_SUCCESS) {
      VkDescriptorSetAllocateInfo shared_memory_descriptor_set_allocate_info;
      shared_memory_descriptor_set_allocate_info.sType =
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      shared_memory_descriptor_set_allocate_info.pNext = nullptr;
      shared_memory_descriptor_set_allocate_info.descriptorPool = shared_memory_descriptor_pool_;
      shared_memory_descriptor_set_allocate_info.descriptorSetCount = 1;
      shared_memory_descriptor_set_allocate_info.pSetLayouts =
          &load_descriptor_set_layout_storage_buffer;
      VkDescriptorSet shared_memory_descriptor_set;
      if (dfn.vkAllocateDescriptorSets(device, &shared_memory_descriptor_set_allocate_info,
                                       &shared_memory_descriptor_set) == VK_SUCCESS) {
        VkDescriptorBufferInfo shared_memory_descriptor_buffer_info;
        shared_memory_descriptor_buffer_info.buffer =
            static_cast<VulkanSharedMemory&>(GetSharedMemory()).GetBuffer();
        shared_memory_descriptor_buffer_info.offset = 0;
        shared_memory_descriptor_buffer_info.range = SharedMemory::kBufferSize;
        VkWriteDescriptorSet shared_memory_descriptor_write;
        shared_memory_descriptor_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        shared_memory_descriptor_write.pNext = nullptr;
        shared_memory_descriptor_write.dstSet = shared_memory_descriptor_set;
        shared_memory_descriptor_write.dstBinding = 0;
        shared_memory_descriptor_write.dstArrayElement = 0;
        shared_memory_descriptor_write.descriptorCount = 1;
        shared_memory_descriptor_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        shared_memory_descriptor_write.pImageInfo = nullptr;
        shared_memory_descriptor_write.pBufferInfo = &shared_memory_descriptor_buffer_info;
        shared_memory_descriptor_write.pTexelBufferView = nullptr;
        dfn.vkUpdateDescriptorSets(device, 1, &shared_memory_descriptor_write, 0, nullptr);
        shared_memory_descriptor_set_ = shared_memory_descriptor_set;
      }
    }
  }

  bool load_shaders_needed[kLoadShaderCount] = {};
  auto mark_host_format_pair_load_shaders_needed = [&](const HostFormatPair& host_format_pair) {
    if (host_format_pair.format_unsigned.load_shader != kLoadShaderIndexUnknown) {
      load_shaders_needed[host_format_pair.format_unsigned.load_shader] = true;
    }
    if (host_format_pair.format_signed.load_shader != kLoadShaderIndexUnknown) {
      load_shaders_needed[host_format_pair.format_signed.load_shader] = true;
    }
  };
  for (const auto& host_format : host_formats_) {
    mark_host_format_pair_load_shaders_needed(host_format);
  }
  mark_host_format_pair_load_shaders_needed(kHostFormatGBGRUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatBGRGUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT1Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT23Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT45Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXNUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT5AUnaligned);

  std::pair<const u32*, size_t> load_shader_code[kLoadShaderCount] = {};
  load_shader_code[kLoadShaderIndex8bpb] =
      std::make_pair(shaders::kTextureLoad8BPBCS, sizeof(shaders::kTextureLoad8BPBCS));
  load_shader_code[kLoadShaderIndex16bpb] =
      std::make_pair(shaders::kTextureLoad16BPBCS, sizeof(shaders::kTextureLoad16BPBCS));
  load_shader_code[kLoadShaderIndex32bpb] =
      std::make_pair(shaders::kTextureLoad32BPBCS, sizeof(shaders::kTextureLoad32BPBCS));
  load_shader_code[kLoadShaderIndex64bpb] =
      std::make_pair(shaders::kTextureLoad64BPBCS, sizeof(shaders::kTextureLoad64BPBCS));
  load_shader_code[kLoadShaderIndex128bpb] =
      std::make_pair(shaders::kTextureLoad128BPBCS, sizeof(shaders::kTextureLoad128BPBCS));
  load_shader_code[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] = std::make_pair(
      shaders::kTextureLoadR5G5B5A1B5G5R5A1CS, sizeof(shaders::kTextureLoadR5G5B5A1B5G5R5A1CS));
  load_shader_code[kLoadShaderIndexR5G6B5ToB5G6R5] = std::make_pair(
      shaders::kTextureLoadR5G6B5B5G6R5CS, sizeof(shaders::kTextureLoadR5G6B5B5G6R5CS));
  load_shader_code[kLoadShaderIndexR5G6B5ToRGBA8] = std::make_pair(
      shaders::kTextureLoadR5G6B5RGBA8CS, sizeof(shaders::kTextureLoadR5G6B5RGBA8CS));
  load_shader_code[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
      std::make_pair(shaders::kTextureLoadR5G5B6B5G6R5SwizzleRBGACS,
                     sizeof(shaders::kTextureLoadR5G5B6B5G6R5SwizzleRBGACS));
  load_shader_code[kLoadShaderIndexRGBA4ToARGB4] = std::make_pair(
      shaders::kTextureLoadR4G4B4A4A4R4G4B4CS, sizeof(shaders::kTextureLoadR4G4B4A4A4R4G4B4CS));
  load_shader_code[kLoadShaderIndexRGBA4ToRGBA8] = std::make_pair(
      shaders::kTextureLoadR4G4B4A4RGBA8CS, sizeof(shaders::kTextureLoadR4G4B4A4RGBA8CS));
  load_shader_code[kLoadShaderIndexGBGR8ToRGB8] =
      std::make_pair(shaders::kTextureLoadGBGR8RGB8CS, sizeof(shaders::kTextureLoadGBGR8RGB8CS));
  load_shader_code[kLoadShaderIndexBGRG8ToRGB8] =
      std::make_pair(shaders::kTextureLoadBGRG8RGB8CS, sizeof(shaders::kTextureLoadBGRG8RGB8CS));
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16] = std::make_pair(
      shaders::kTextureLoadR10G11B11RGBA16CS, sizeof(shaders::kTextureLoadR10G11B11RGBA16CS));
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
      std::make_pair(shaders::kTextureLoadR10G11B11RGBA16SNormCS,
                     sizeof(shaders::kTextureLoadR10G11B11RGBA16SNormCS));
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16] = std::make_pair(
      shaders::kTextureLoadR11G11B10RGBA16CS, sizeof(shaders::kTextureLoadR11G11B10RGBA16CS));
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
      std::make_pair(shaders::kTextureLoadR11G11B10RGBA16SNormCS,
                     sizeof(shaders::kTextureLoadR11G11B10RGBA16SNormCS));
  load_shader_code[kLoadShaderIndexR16UNormToFloat] = std::make_pair(
      shaders::kTextureLoadR16UNormFloatCS, sizeof(shaders::kTextureLoadR16UNormFloatCS));
  load_shader_code[kLoadShaderIndexR16SNormToFloat] = std::make_pair(
      shaders::kTextureLoadR16SNormFloatCS, sizeof(shaders::kTextureLoadR16SNormFloatCS));
  load_shader_code[kLoadShaderIndexRG16UNormToFloat] = std::make_pair(
      shaders::kTextureLoadRG16UNormFloatCS, sizeof(shaders::kTextureLoadRG16UNormFloatCS));
  load_shader_code[kLoadShaderIndexRG16SNormToFloat] = std::make_pair(
      shaders::kTextureLoadRG16SNormFloatCS, sizeof(shaders::kTextureLoadRG16SNormFloatCS));
  load_shader_code[kLoadShaderIndexRGBA16UNormToFloat] = std::make_pair(
      shaders::kTextureLoadRGBA16UNormFloatCS, sizeof(shaders::kTextureLoadRGBA16UNormFloatCS));
  load_shader_code[kLoadShaderIndexRGBA16SNormToFloat] = std::make_pair(
      shaders::kTextureLoadRGBA16SNormFloatCS, sizeof(shaders::kTextureLoadRGBA16SNormFloatCS));
  load_shader_code[kLoadShaderIndexDXT1ToRGBA8] =
      std::make_pair(shaders::kTextureLoadDXT1RGBA8CS, sizeof(shaders::kTextureLoadDXT1RGBA8CS));
  load_shader_code[kLoadShaderIndexDXT3ToRGBA8] =
      std::make_pair(shaders::kTextureLoadDXT3RGBA8CS, sizeof(shaders::kTextureLoadDXT3RGBA8CS));
  load_shader_code[kLoadShaderIndexDXT5ToRGBA8] =
      std::make_pair(shaders::kTextureLoadDXT5RGBA8CS, sizeof(shaders::kTextureLoadDXT5RGBA8CS));
  load_shader_code[kLoadShaderIndexDXNToRG8] =
      std::make_pair(shaders::kTextureLoadDXNRG8CS, sizeof(shaders::kTextureLoadDXNRG8CS));
  load_shader_code[kLoadShaderIndexDXT3A] =
      std::make_pair(shaders::kTextureLoadDXT3ACS, sizeof(shaders::kTextureLoadDXT3ACS));
  load_shader_code[kLoadShaderIndexDXT3AAs1111ToARGB4] = std::make_pair(
      shaders::kTextureLoadDXT3AAS1111ARGB4CS, sizeof(shaders::kTextureLoadDXT3AAS1111ARGB4CS));
  load_shader_code[kLoadShaderIndexDXT5AToR8] =
      std::make_pair(shaders::kTextureLoadDXT5AR8CS, sizeof(shaders::kTextureLoadDXT5AR8CS));
  load_shader_code[kLoadShaderIndexCTX1] =
      std::make_pair(shaders::kTextureLoadCTX1CS, sizeof(shaders::kTextureLoadCTX1CS));
  load_shader_code[kLoadShaderIndexDepthUnorm] =
      std::make_pair(shaders::kTextureLoadDepthUNormCS, sizeof(shaders::kTextureLoadDepthUNormCS));
  load_shader_code[kLoadShaderIndexDepthFloat] =
      std::make_pair(shaders::kTextureLoadDepthFloatCS, sizeof(shaders::kTextureLoadDepthFloatCS));
  std::pair<const u32*, size_t> load_shader_code_scaled[kLoadShaderCount] = {};
  if (IsDrawResolutionScaled()) {
    load_shader_code_scaled[kLoadShaderIndex8bpb] = std::make_pair(
        shaders::kTextureLoad8BPBScaledCS, sizeof(shaders::kTextureLoad8BPBScaledCS));
    load_shader_code_scaled[kLoadShaderIndex16bpb] = std::make_pair(
        shaders::kTextureLoad16BPBScaledCS, sizeof(shaders::kTextureLoad16BPBScaledCS));
    load_shader_code_scaled[kLoadShaderIndex32bpb] = std::make_pair(
        shaders::kTextureLoad32BPBScaledCS, sizeof(shaders::kTextureLoad32BPBScaledCS));
    load_shader_code_scaled[kLoadShaderIndex64bpb] = std::make_pair(
        shaders::kTextureLoad64BPBScaledCS, sizeof(shaders::kTextureLoad64BPBScaledCS));
    load_shader_code_scaled[kLoadShaderIndex128bpb] = std::make_pair(
        shaders::kTextureLoad128BPBScaledCS, sizeof(shaders::kTextureLoad128BPBScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] =
        std::make_pair(shaders::kTextureLoadR5G5B5A1B5G5R5A1ScaledCS,
                       sizeof(shaders::kTextureLoadR5G5B5A1B5G5R5A1ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR5G6B5ToB5G6R5] =
        std::make_pair(shaders::kTextureLoadR5G6B5B5G6R5ScaledCS,
                       sizeof(shaders::kTextureLoadR5G6B5B5G6R5ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR5G6B5ToRGBA8] = std::make_pair(
        shaders::kTextureLoadR5G6B5RGBA8ScaledCS, sizeof(shaders::kTextureLoadR5G6B5RGBA8ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
        std::make_pair(shaders::kTextureLoadR5G5B6B5G6R5SwizzleRBGAScaledCS,
                       sizeof(shaders::kTextureLoadR5G5B6B5G6R5SwizzleRBGAScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRGBA4ToARGB4] =
        std::make_pair(shaders::kTextureLoadR4G4B4A4A4R4G4B4ScaledCS,
                       sizeof(shaders::kTextureLoadR4G4B4A4A4R4G4B4ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRGBA4ToRGBA8] =
        std::make_pair(shaders::kTextureLoadR4G4B4A4RGBA8ScaledCS,
                       sizeof(shaders::kTextureLoadR4G4B4A4RGBA8ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16] =
        std::make_pair(shaders::kTextureLoadR10G11B11RGBA16ScaledCS,
                       sizeof(shaders::kTextureLoadR10G11B11RGBA16ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
        std::make_pair(shaders::kTextureLoadR10G11B11RGBA16SNormScaledCS,
                       sizeof(shaders::kTextureLoadR10G11B11RGBA16SNormScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16] =
        std::make_pair(shaders::kTextureLoadR11G11B10RGBA16ScaledCS,
                       sizeof(shaders::kTextureLoadR11G11B10RGBA16ScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
        std::make_pair(shaders::kTextureLoadR11G11B10RGBA16SNormScaledCS,
                       sizeof(shaders::kTextureLoadR11G11B10RGBA16SNormScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR16UNormToFloat] =
        std::make_pair(shaders::kTextureLoadR16UNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadR16UNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexR16SNormToFloat] =
        std::make_pair(shaders::kTextureLoadR16SNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadR16SNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRG16UNormToFloat] =
        std::make_pair(shaders::kTextureLoadRG16UNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadRG16UNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRG16SNormToFloat] =
        std::make_pair(shaders::kTextureLoadRG16SNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadRG16SNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRGBA16UNormToFloat] =
        std::make_pair(shaders::kTextureLoadRGBA16UNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadRGBA16UNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexRGBA16SNormToFloat] =
        std::make_pair(shaders::kTextureLoadRGBA16SNormFloatScaledCS,
                       sizeof(shaders::kTextureLoadRGBA16SNormFloatScaledCS));
    load_shader_code_scaled[kLoadShaderIndexDepthUnorm] = std::make_pair(
        shaders::kTextureLoadDepthUNormScaledCS, sizeof(shaders::kTextureLoadDepthUNormScaledCS));
    load_shader_code_scaled[kLoadShaderIndexDepthFloat] = std::make_pair(
        shaders::kTextureLoadDepthFloatScaledCS, sizeof(shaders::kTextureLoadDepthFloatScaledCS));
  }

  for (size_t i = 0; i < kLoadShaderCount; ++i) {
    if (!load_shaders_needed[i]) {
      continue;
    }
    const std::pair<const u32*, size_t>& current_load_shader_code = load_shader_code[i];
    REX_ASSERT(current_load_shader_code.first != nullptr);
    load_pipelines_[i] = gpu::vulkan::objects::CreateComputePipeline(
        vulkan_device, load_pipeline_layout_, current_load_shader_code.first,
        current_load_shader_code.second);
    if (load_pipelines_[i] == VK_NULL_HANDLE) {
      REXGPU_FAIL(false,
                  "VulkanTextureCache: Failed to create the texture loading pipeline "
                  "for shader {}",
                  i);
    }
    if (IsDrawResolutionScaled()) {
      const std::pair<const u32*, size_t>& current_load_shader_code_scaled =
          load_shader_code_scaled[i];
      if (current_load_shader_code_scaled.first) {
        load_pipelines_scaled_[i] = gpu::vulkan::objects::CreateComputePipeline(
            vulkan_device, load_pipeline_layout_, current_load_shader_code_scaled.first,
            current_load_shader_code_scaled.second);
        if (load_pipelines_scaled_[i] == VK_NULL_HANDLE) {
          REXGPU_FAIL(false,
                      "VulkanTextureCache: Failed to create the resolution scaled "
                      "texture loading pipeline for shader {}",
                      i);
        }
      }
    }
  }

  if (device_properties.nullDescriptor) {
    null_images_cleared_ = true;
  } else {
    VkImageCreateInfo null_image_create_info;
    null_image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    null_image_create_info.pNext = nullptr;
    null_image_create_info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    null_image_create_info.imageType = VK_IMAGE_TYPE_2D;
    null_image_create_info.format = kInvalidTextureFetchFallbackFormat;
    null_image_create_info.extent.width = 1;
    null_image_create_info.extent.height = 1;
    null_image_create_info.extent.depth = 1;
    null_image_create_info.mipLevels = 1;
    null_image_create_info.arrayLayers = 6;
    null_image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
    null_image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    null_image_create_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    null_image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    null_image_create_info.queueFamilyIndexCount = 0;
    null_image_create_info.pQueueFamilyIndices = nullptr;
    null_image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (dfn.vkCreateImage(device, &null_image_create_info, nullptr, &null_image_2d_array_cube_) !=
        VK_SUCCESS) {
      REXGPU_FAIL(false,
                  "VulkanTextureCache: Failed to create the null 2D array and cube "
                  "image");
    }

    null_image_create_info.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    null_image_create_info.imageType = VK_IMAGE_TYPE_3D;
    null_image_create_info.arrayLayers = 1;
    if (dfn.vkCreateImage(device, &null_image_create_info, nullptr, &null_image_3d_) !=
        VK_SUCCESS) {
      REXGPU_FAIL(false, "VulkanTextureCache: Failed to create the null 3D image");
    }

    VkMemoryRequirements null_image_memory_requirements_2d_array_cube;
    dfn.vkGetImageMemoryRequirements(device, null_image_2d_array_cube_,
                                     &null_image_memory_requirements_2d_array_cube);
    VkMemoryRequirements null_image_memory_requirements_3d;
    dfn.vkGetImageMemoryRequirements(device, null_image_3d_, &null_image_memory_requirements_3d);
    u32 null_image_memory_type_common = gpu::vulkan::objects::ChooseMemoryType(
        vulkan_device->GetMemoryTypes(),
        null_image_memory_requirements_2d_array_cube.memoryTypeBits &
            null_image_memory_requirements_3d.memoryTypeBits,
        gpu::vulkan::objects::MemoryPurpose::kDeviceLocal);
    if (null_image_memory_type_common != UINT32_MAX) {
      // One allocation for both null images because the total allocation count is limited.
      VkDeviceSize null_image_memory_offset_3d = rex::RoundUpPow2(
          null_image_memory_requirements_2d_array_cube.size,
          std::max(null_image_memory_requirements_3d.alignment, static_cast<VkDeviceSize>(1)));
      VkMemoryAllocateInfo null_image_memory_allocate_info;
      null_image_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      null_image_memory_allocate_info.pNext = nullptr;
      null_image_memory_allocate_info.allocationSize =
          null_image_memory_offset_3d + null_image_memory_requirements_3d.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_common;
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[0]) != VK_SUCCESS) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to allocate the memory for the null "
                    "images");
      }
      if (dfn.vkBindImageMemory(device, null_image_2d_array_cube_, null_images_memory_[0], 0) !=
          VK_SUCCESS) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to bind the memory to the null 2D array "
                    "and cube image");
      }
      if (dfn.vkBindImageMemory(device, null_image_3d_, null_images_memory_[0],
                                null_image_memory_offset_3d) != VK_SUCCESS) {
        REXGPU_FAIL(false, "VulkanTextureCache: Failed to bind the memory to the null 3D image");
      }
    } else {
      const u32 null_image_memory_type_2d_array_cube = gpu::vulkan::objects::ChooseMemoryType(
          vulkan_device->GetMemoryTypes(),
          null_image_memory_requirements_2d_array_cube.memoryTypeBits,
          gpu::vulkan::objects::MemoryPurpose::kDeviceLocal);
      const u32 null_image_memory_type_3d = gpu::vulkan::objects::ChooseMemoryType(
          vulkan_device->GetMemoryTypes(), null_image_memory_requirements_3d.memoryTypeBits,
          gpu::vulkan::objects::MemoryPurpose::kDeviceLocal);
      if (null_image_memory_type_2d_array_cube == UINT32_MAX ||
          null_image_memory_type_3d == UINT32_MAX) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to get the memory types for the null "
                    "images");
      }

      VkMemoryAllocateInfo null_image_memory_allocate_info;
      VkMemoryAllocateInfo* null_image_memory_allocate_info_last = &null_image_memory_allocate_info;
      null_image_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      null_image_memory_allocate_info.pNext = nullptr;
      null_image_memory_allocate_info.allocationSize =
          null_image_memory_requirements_2d_array_cube.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_2d_array_cube;
      VkMemoryDedicatedAllocateInfo null_image_memory_dedicated_allocate_info;
      if (vulkan_device->GetExtensions().ext_1_1_KHR_dedicated_allocation) {
        null_image_memory_allocate_info_last->pNext = &null_image_memory_dedicated_allocate_info;
        null_image_memory_allocate_info_last =
            reinterpret_cast<VkMemoryAllocateInfo*>(&null_image_memory_dedicated_allocate_info);
        null_image_memory_dedicated_allocate_info.sType =
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        null_image_memory_dedicated_allocate_info.pNext = nullptr;
        null_image_memory_dedicated_allocate_info.image = null_image_2d_array_cube_;
        null_image_memory_dedicated_allocate_info.buffer = VK_NULL_HANDLE;
      }
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[0]) != VK_SUCCESS) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to allocate the memory for the null 2D "
                    "array and cube image");
      }
      if (dfn.vkBindImageMemory(device, null_image_2d_array_cube_, null_images_memory_[0], 0) !=
          VK_SUCCESS) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to bind the memory to the null 2D array "
                    "and cube image");
      }

      null_image_memory_allocate_info.allocationSize = null_image_memory_requirements_3d.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_3d;
      null_image_memory_dedicated_allocate_info.image = null_image_3d_;
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[1]) != VK_SUCCESS) {
        REXGPU_FAIL(false,
                    "VulkanTextureCache: Failed to allocate the memory for the null 3D "
                    "image");
      }
      if (dfn.vkBindImageMemory(device, null_image_3d_, null_images_memory_[1], 0) != VK_SUCCESS) {
        REXGPU_FAIL(false, "VulkanTextureCache: Failed to bind the memory to the null 3D image");
      }
    }

    VkImageViewCreateInfo null_image_view_create_info;
    null_image_view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    null_image_view_create_info.pNext = nullptr;
    null_image_view_create_info.flags = 0;
    null_image_view_create_info.image = null_image_2d_array_cube_;
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    null_image_view_create_info.format = null_image_create_info.format;
    VkComponentSwizzle null_image_view_swizzle = device_properties.imageViewFormatSwizzle
                                                     ? VK_COMPONENT_SWIZZLE_ZERO
                                                     : VK_COMPONENT_SWIZZLE_IDENTITY;
    null_image_view_create_info.components.r = null_image_view_swizzle;
    null_image_view_create_info.components.g = null_image_view_swizzle;
    null_image_view_create_info.components.b = null_image_view_swizzle;
    null_image_view_create_info.components.a = null_image_view_swizzle;
    null_image_view_create_info.subresourceRange = gpu::vulkan::objects::BuildSubresourceRange(
        VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1);
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_2d_array_) != VK_SUCCESS) {
      REXGPU_FAIL(false, "VulkanTextureCache: Failed to create the null 2D array image view");
    }
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
    null_image_view_create_info.subresourceRange.layerCount = 6;
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_cube_) != VK_SUCCESS) {
      REXGPU_FAIL(false, "VulkanTextureCache: Failed to create the null cube image view");
    }
    null_image_view_create_info.image = null_image_3d_;
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
    null_image_view_create_info.subresourceRange.layerCount = 1;
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_3d_) != VK_SUCCESS) {
      REXGPU_FAIL(false, "VulkanTextureCache: Failed to create the null 3D image view");
    }

    null_images_cleared_ = false;
  }

  // Some MoltenVK devices allow only 96 to 2048 samplers, below the Vulkan minimum of 4000.
  sampler_max_count_ =
      device_properties.maxSamplerAllocationCount - gpu::vulkan::UISamplerSet::kSamplerCount - 16;

  if (device_properties.samplerAnisotropy) {
    max_anisotropy_ = static_cast<xenos::AnisoFilter>(
        std::to_underlying(xenos::AnisoFilter::kMax11) +
        (31 - rex::lzcnt(static_cast<u32>(
                  std::min(16.0f, std::max(1.0f, device_properties.maxSamplerAnisotropy))))));
  } else {
    max_anisotropy_ = xenos::AnisoFilter::kDisabled;
  }

  return true;
}

const VulkanTextureCache::HostFormatPair& VulkanTextureCache::GetHostFormatPair(
    TextureKey key) const {
  const HostFormatPair& host_format_pair = host_formats_[static_cast<u32>(key.format)];
  if (!host_format_pair.format_unsigned.block_compressed &&
      !host_format_pair.format_signed.block_compressed) {
    return host_format_pair;
  }

  // Unaligned fallback mappings apply only when the guest format block alignment is violated.
  const xenos::FormatInfo* format_info = xenos::FormatInfo::Get(key.format);
  if (!(key.GetWidth() & (format_info->block_width - 1)) &&
      !(key.GetHeight() & (format_info->block_height - 1))) {
    return host_format_pair;
  }

  switch (key.format) {
    case xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP:
      return kHostFormatGBGRUnaligned;
    case xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP:
      return kHostFormatBGRGUnaligned;
    case xenos::TextureFormat::k_DXT1:
    case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return kHostFormatDXT1Unaligned;
    case xenos::TextureFormat::k_DXT2_3:
    case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return kHostFormatDXT23Unaligned;
    case xenos::TextureFormat::k_DXT4_5:
    case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return kHostFormatDXT45Unaligned;
    case xenos::TextureFormat::k_DXN:
      return kHostFormatDXNUnaligned;
    case xenos::TextureFormat::k_DXT5A:
      return kHostFormatDXT5AUnaligned;
    default:
      return host_format_pair;
  }
}

void VulkanTextureCache::GetTextureUsageMasks(VulkanTexture::Usage usage,
                                              VkPipelineStageFlags& stage_mask,
                                              VkAccessFlags& access_mask,
                                              VkImageLayout& layout) const {
  stage_mask = 0;
  access_mask = 0;
  layout = VK_IMAGE_LAYOUT_UNDEFINED;
  switch (usage) {
    case VulkanTexture::Usage::kUndefined:
      break;
    case VulkanTexture::Usage::kTransferDestination:
      stage_mask = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask = VK_ACCESS_TRANSFER_WRITE_BIT;
      layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      break;
    case VulkanTexture::Usage::kGuestShaderSampled:
      stage_mask = guest_shader_pipeline_stages_;
      access_mask = VK_ACCESS_SHADER_READ_BIT;
      layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      break;
    case VulkanTexture::Usage::kSwapSampled:
      // The swap texture is used only by the presentation post processing passes.
      stage_mask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask = VK_ACCESS_SHADER_READ_BIT;
      layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      break;
  }
}

xenos::ClampMode VulkanTextureCache::NormalizeClampMode(xenos::ClampMode clamp_mode) const {
  if (clamp_mode == xenos::ClampMode::kClampToHalfway) {
    // Vulkan has no GL_CLAMP equivalent (clamp to half edge, half border), so clamp to edge.
    return xenos::ClampMode::kClampToEdge;
  }
  if (clamp_mode == xenos::ClampMode::kMirrorClampToEdge ||
      clamp_mode == xenos::ClampMode::kMirrorClampToHalfway ||
      clamp_mode == xenos::ClampMode::kMirrorClampToBorder) {
    // No equivalents for anything other than kMirrorClampToEdge in Vulkan.
    return command_processor_.GetVulkanDevice()->GetProperties().samplerMirrorClampToEdge
               ? xenos::ClampMode::kMirrorClampToEdge
               : xenos::ClampMode::kMirroredRepeat;
  }
  return clamp_mode;
}

}  // namespace rex::gpu::vulkan
