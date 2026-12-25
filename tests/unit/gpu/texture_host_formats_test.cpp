/**
 * @file        tests/unit/gpu/texture_host_formats_test.cpp
 * @brief       Host texture format tables of the Vulkan and Direct3D 12 texture caches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <iterator>

#include <rex/platform.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/vulkan/texture_host_formats.h"

#if REX_PLATFORM_WIN32
#include "gpu/xenos/d3d12/texture_host_formats.h"
#endif

namespace {

using rex::xenos::TextureFormat;

constexpr rex::u32 Index(TextureFormat format) {
  return rex::u32(format);
}

constexpr TextureFormat kAliases[] = {TextureFormat::k_8_A, TextureFormat::k_8_B,
                                      TextureFormat::k_8_8_8_8_A};

/** Formats only render targets can have. */
constexpr bool IsEdramOnly(TextureFormat format) {
  switch (format) {
    case TextureFormat::k_16_16_EDRAM:
    case TextureFormat::k_16_16_16_16_EDRAM:
    case TextureFormat::k_8_8_8_8_GAMMA_EDRAM:
    case TextureFormat::k_2_10_10_10_FLOAT_EDRAM:
      return true;
    default:
      return false;
  }
}

struct LoadInfo : rex::gpu::TextureCache {
  using TextureCache::CanLoadToFloat16;
  using TextureCache::GetLinearLoadShader;
  using TextureCache::GetLoadShaderInfo;
  using TextureCache::IsBlockLoadShader;
  using TextureCache::IsSampledBlockCompressed;
  using TextureCache::LoadShaderInfo;
};

/** Bytes of a host texel, or of a block of a block compressed format or a 4:2:2 one. */
rex::u32 HostBlockBytes(VkFormat format) {
  switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
      return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
      return 2;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK:
      return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_BC2_UNORM_BLOCK:
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK:
      return 16;
    default:
      return 4;
  }
}

constexpr TextureFormat kBlockCompressedFormats[] = {TextureFormat::k_DXT1,
                                                     TextureFormat::k_DXT2_3,
                                                     TextureFormat::k_DXT4_5,
                                                     TextureFormat::k_DXT1_AS_16_16_16_16,
                                                     TextureFormat::k_DXT2_3_AS_16_16_16_16,
                                                     TextureFormat::k_DXT4_5_AS_16_16_16_16,
                                                     TextureFormat::k_DXN,
                                                     TextureFormat::k_DXT5A};

constexpr bool HasBlockCompressedFormat(TextureFormat format) {
  return std::ranges::find(kBlockCompressedFormats, format) !=
         std::ranges::end(kBlockCompressedFormats);
}

}  // namespace

REX_TEST_CASE("Only fast texture fetch samples block compressed textures", "[gpu]") {
  using rex::gpu::MathAccuracy;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    const auto format = static_cast<TextureFormat>(i);
    CHECK(LoadInfo::IsSampledBlockCompressed(format, 64, 32, false, MathAccuracy::kFast) ==
          HasBlockCompressedFormat(format));
    CHECK_FALSE(LoadInfo::IsSampledBlockCompressed(format, 64, 32, false, MathAccuracy::kExact));
  }
}

REX_TEST_CASE("Gamma converted on load and partial blocks are decompressed", "[gpu]") {
  using rex::gpu::MathAccuracy;
  for (TextureFormat format : kBlockCompressedFormats) {
    CAPTURE(format);
    CHECK_FALSE(LoadInfo::IsSampledBlockCompressed(format, 64, 32, true, MathAccuracy::kFast));
    for (rex::u32 size : {1u, 2u, 3u, 5u, 62u}) {
      CAPTURE(size);
      CHECK_FALSE(LoadInfo::IsSampledBlockCompressed(format, size, 32, false, MathAccuracy::kFast));
      CHECK_FALSE(LoadInfo::IsSampledBlockCompressed(format, 64, size, false, MathAccuracy::kFast));
    }
    CHECK(LoadInfo::IsSampledBlockCompressed(format, 4, 4, false, MathAccuracy::kFast));
  }
}

REX_TEST_CASE("Vulkan block compressed formats decompress signed data", "[gpu]") {
  using rex::gpu::vulkan::texture_host_formats::GetBlockCompressedHostFormatPair;
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  // The signed format of a pair that decompresses.
  constexpr auto kDecompressed = kBestHostFormats[Index(TextureFormat::k_8_8_8_8)];
  for (TextureFormat format : kBlockCompressedFormats) {
    CAPTURE(format);
    const auto& checked = kBestHostFormats[Index(format)];
    const auto pair = GetBlockCompressedHostFormatPair(checked, kDecompressed);
    CHECK(pair.format_unsigned.block_compressed);
    CHECK(pair.format_unsigned == checked.format_unsigned);
    CHECK(pair.format_signed == kDecompressed.format_signed);
    CHECK(pair.swizzle == checked.swizzle);
    CHECK_FALSE(pair.unsigned_signed_compatible);
    CHECK(LoadInfo::GetLoadShaderInfo(pair.format_unsigned.load_shader).bytes_per_host_block ==
          HostBlockBytes(pair.format_unsigned.format));
  }
}

REX_TEST_CASE("Vulkan has no block compressed formats without device support", "[gpu]") {
  using rex::gpu::vulkan::texture_host_formats::GetBlockCompressedHostFormatPair;
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  // A format without blocks, as a device without BC1 leaves DXT1.
  constexpr auto kNoBlocks = kBestHostFormats[Index(TextureFormat::k_8_8_8_8)];
  const auto pair = GetBlockCompressedHostFormatPair(kNoBlocks, kNoBlocks);
  CHECK(pair.format_unsigned.format == VK_FORMAT_UNDEFINED);
  CHECK(pair.format_signed.format == VK_FORMAT_UNDEFINED);
}

REX_TEST_CASE("Vulkan samples the 8-bit alias formats like the formats they alias", "[gpu]") {
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  static_assert(kBestHostFormats[Index(TextureFormat::k_8_B)] ==
                kBestHostFormats[Index(TextureFormat::k_8)]);
  for (TextureFormat alias : kAliases) {
    CAPTURE(alias);
    const auto& row = kBestHostFormats[Index(alias)];
    CHECK(row == kBestHostFormats[Index(rex::xenos::GetAliasBaseFormat(alias))]);
    CHECK(row.format_unsigned.format != VK_FORMAT_UNDEFINED);
    CHECK(row.format_signed.format != VK_FORMAT_UNDEFINED);
  }
}

REX_TEST_CASE("Every Vulkan host format has a load shader", "[gpu]") {
  using rex::gpu::TextureCache;
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    for (const auto& format :
         {kBestHostFormats[i].format_unsigned, kBestHostFormats[i].format_signed}) {
      CHECK((format.format == VK_FORMAT_UNDEFINED) ==
            (format.load_shader == TextureCache::kLoadShaderIndexUnknown));
    }
  }
}

REX_TEST_CASE("Vulkan has unsigned and signed host formats for every texture format", "[gpu]") {
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    const bool is_usable = !IsEdramOnly(TextureFormat(i));
    CHECK((kBestHostFormats[i].format_unsigned.format != VK_FORMAT_UNDEFINED) == is_usable);
    CHECK((kBestHostFormats[i].format_signed.format != VK_FORMAT_UNDEFINED) == is_usable);
  }
}

REX_TEST_CASE("Load shaders write texels of the size of the Vulkan host format", "[gpu]") {
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    for (const auto& format :
         {kBestHostFormats[i].format_unsigned, kBestHostFormats[i].format_signed}) {
      if (format.format != VK_FORMAT_UNDEFINED) {
        // The decompressed 4:2:2 formats write two texels per guest block.
        const bool is_422 = format.load_shader == LoadInfo::kLoadShaderIndexGBGR8ToRGB8 ||
                            format.load_shader == LoadInfo::kLoadShaderIndexBGRG8ToRGB8;
        CHECK(LoadInfo::GetLoadShaderInfo(format.load_shader).bytes_per_host_block ==
              HostBlockBytes(format.format) * (is_422 ? 2 : 1));
      }
    }
  }
  CHECK(LoadInfo::GetLoadShaderInfo(LoadInfo::kLoadShaderIndexGBGR8ToRGB8).bytes_per_host_block ==
        8);
  CHECK(LoadInfo::GetLoadShaderInfo(LoadInfo::kLoadShaderIndexBGRG8ToRGB8).bytes_per_host_block ==
        8);
}

REX_TEST_CASE("The blocks of every texture format are whole bytes", "[gpu]") {
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    const rex::xenos::FormatInfo* info = rex::xenos::FormatInfo::Get(i);
    CHECK(info->block_width * info->block_height * info->bits_per_pixel % 8 == 0);
    CHECK(info->GetBytesPerBlock() != 0);
  }
  for (TextureFormat format : {TextureFormat::k_1, TextureFormat::k_1_REVERSE}) {
    CHECK(rex::xenos::FormatInfo::Get(format)->block_width == 32);
    CHECK(rex::xenos::FormatInfo::Get(format)->GetBytesPerBlock() == 4);
  }
}

REX_TEST_CASE("Every format with gamma has a load shader converting it", "[gpu]") {
  using rex::gpu::TextureCache;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    const auto format = static_cast<TextureFormat>(i);
    const TextureCache::LoadShaderIndex load_shader = LoadInfo::GetLinearLoadShader(format);
    if (load_shader == TextureCache::kLoadShaderIndexUnknown) {
      continue;
    }
    // Only the block compressed formats are decoded.
    CHECK(LoadInfo::IsBlockLoadShader(load_shader) ==
          (rex::xenos::FormatInfo::Get(format)->block_width == 4));
    if (rex::xenos::IsExpandedTo16Format(format)) {
      CHECK(LoadInfo::GetLoadShaderInfo(load_shader).bytes_per_host_block == 8);
      CHECK(LoadInfo::CanLoadToFloat16(load_shader));
    }
  }
  for (TextureFormat format :
       {TextureFormat::k_8_8_8_8, TextureFormat::k_2_10_10_10, TextureFormat::k_16_16_16_16,
        TextureFormat::k_DXT1, TextureFormat::k_DXT4_5, TextureFormat::k_5_6_5}) {
    CHECK(LoadInfo::GetLinearLoadShader(format) != TextureCache::kLoadShaderIndexUnknown);
  }
  CHECK(LoadInfo::GetLinearLoadShader(TextureFormat::k_Cr_Y1_Cb_Y0_REP) ==
        TextureCache::kLoadShaderIndexUnknown);
}

REX_TEST_CASE("Vulkan creates each image of a texture with the formats of its views", "[gpu]") {
  using rex::gpu::vulkan::VulkanTextureHostFormatPair;
  using rex::gpu::vulkan::texture_host_formats::GetImageFormats;
  using Formats = std::array<VkFormat, 2>;
  VulkanTextureHostFormatPair pair = {};
  pair.format_unsigned.format = VK_FORMAT_BC3_UNORM_BLOCK;
  pair.format_signed.format = VK_FORMAT_R8G8B8A8_SNORM;
  CHECK(GetImageFormats(pair, true, false) ==
        Formats{VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_UNDEFINED});
  CHECK(GetImageFormats(pair, true, true) ==
        Formats{VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_UNDEFINED});
  pair.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
  CHECK(GetImageFormats(pair, false, false) ==
        Formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM});
  pair.format_signed.format = VK_FORMAT_UNDEFINED;
  CHECK(GetImageFormats(pair, false, false) ==
        Formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED});
}

#if REX_PLATFORM_WIN32
REX_TEST_CASE("Direct3D 12 samples the 8-bit alias formats like the formats they alias", "[gpu]") {
  using rex::gpu::d3d12::texture_host_formats::kHostFormats;
  static_assert(kHostFormats[Index(TextureFormat::k_8_8_8_8_A)] ==
                kHostFormats[Index(TextureFormat::k_8_8_8_8)]);
  for (TextureFormat alias : kAliases) {
    CAPTURE(alias);
    const auto& row = kHostFormats[Index(alias)];
    CHECK(row == kHostFormats[Index(rex::xenos::GetAliasBaseFormat(alias))]);
    CHECK(row.dxgi_format_unsigned != DXGI_FORMAT_UNKNOWN);
    CHECK(row.dxgi_format_signed != DXGI_FORMAT_UNKNOWN);
  }
}

REX_TEST_CASE("Every Direct3D 12 host format has a load shader", "[gpu]") {
  using rex::gpu::TextureCache;
  using rex::gpu::d3d12::texture_host_formats::kHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    CHECK((kHostFormats[i].dxgi_format_unsigned == DXGI_FORMAT_UNKNOWN) ==
          (kHostFormats[i].load_shader == TextureCache::kLoadShaderIndexUnknown));
    // A separate signed version is written by its own shader.
    if (kHostFormats[i].load_shader_signed != TextureCache::kLoadShaderIndexUnknown) {
      CHECK(kHostFormats[i].dxgi_format_signed != DXGI_FORMAT_UNKNOWN);
    }
  }
}

REX_TEST_CASE("Both drivers sample the same block compressed formats", "[gpu]") {
  using rex::gpu::d3d12::texture_host_formats::GetBlockCompressedHostFormat;
  using rex::gpu::d3d12::texture_host_formats::kHostFormats;
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    const auto format = static_cast<TextureFormat>(i);
    const auto* host_format = GetBlockCompressedHostFormat(format);
    REQUIRE((host_format != nullptr) == HasBlockCompressedFormat(format));
    if (!host_format) {
      continue;
    }
    CHECK(host_format->is_block_compressed);
    CHECK(host_format->load_shader == kBestHostFormats[i].format_unsigned.load_shader);
    CHECK(host_format->load_shader_signed == kBestHostFormats[i].format_signed.load_shader);
    CHECK(host_format->swizzle == kBestHostFormats[i].swizzle);
    CHECK(host_format->swizzle == kHostFormats[i].swizzle);
    CHECK_FALSE(kHostFormats[i].is_block_compressed);
  }
}

REX_TEST_CASE("Both drivers have host formats for the same texture formats and signs", "[gpu]") {
  using rex::gpu::d3d12::texture_host_formats::kHostFormats;
  using rex::gpu::vulkan::texture_host_formats::kBestHostFormats;
  for (rex::u32 i = 0; i < 64; ++i) {
    CAPTURE(i);
    CHECK((kHostFormats[i].dxgi_format_unsigned == DXGI_FORMAT_UNKNOWN) ==
          (kBestHostFormats[i].format_unsigned.format == VK_FORMAT_UNDEFINED));
    CHECK((kHostFormats[i].dxgi_format_signed == DXGI_FORMAT_UNKNOWN) ==
          (kBestHostFormats[i].format_signed.format == VK_FORMAT_UNDEFINED));
  }
}
#endif
