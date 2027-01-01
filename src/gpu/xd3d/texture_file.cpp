/**
 * @file        gpu/xd3d/texture_file.cpp
 * @brief       Textures from image files and textures a title callback fills
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/gpu/xd3d.h>

#include <algorithm>
#include <cmath>
#include <bit>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/ppc/call.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/utility.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

static_assert(std::endian::native == std::endian::little);

constexpr i32 kSucceeded = 0;
constexpr u32 kDefaultLevels = 0xFFFFFFFF;
constexpr u32 kLevelsOfFile = 0xFFFFFFFD;
constexpr i32 kFailed = static_cast<i32>(0x80004005);

constexpr u32 kFormatLinDXT1 = 0x1A200052;
constexpr u32 kFormatLinDXT3 = 0x1A200053;
constexpr u32 kFormatLinDXT5 = 0x1A200054;
constexpr u32 kFormatLinA8R8G8B8 = 0x18280086;

constexpr u32 kTypeTexture = 3;
constexpr u32 kTypeCubeTexture = 0x12;
constexpr u32 kMaxExtent = 8192;

constexpr u32 FourCC(const char (&text)[5]) {
  return u32{static_cast<u8>(text[0])} | (u32{static_cast<u8>(text[1])} << 8) |
         (u32{static_cast<u8>(text[2])} << 16) | (u32{static_cast<u8>(text[3])} << 24);
}

struct DDSHeader {
  u32 magic;
  u32 size;
  u32 flags;
  u32 height;
  u32 width;
  u32 pitch;
  u32 depth;
  u32 mip_levels;
  u32 reserved[11];
  u32 format_size;
  u32 format_flags;
  u32 four_cc;
  u32 bit_count;
  u32 red_mask;
  u32 green_mask;
  u32 blue_mask;
  u32 alpha_mask;
  u32 caps[4];
  u32 reserved2;
};
static_assert(sizeof(DDSHeader) == 128);

constexpr u32 kDDSMagic = FourCC("DDS ");
constexpr u32 kDDSFormatFourCC = 0x4;
constexpr u32 kDDSCapsCube = 0x200;
constexpr u32 kDDSCapsVolume = 0x200000;

REX_PACKED_STRUCT(BMPHeader, {
  u16 magic;
  u32 file_size;
  u32 reserved;
  u32 data_offset;
  u32 size;
  i32 width;
  i32 height;
  u16 planes;
  u16 bit_count;
  u32 compression;
});
static_assert(sizeof(BMPHeader) == 34);

constexpr u16 kBMPMagic = 0x4D42;

struct FileSubresource {
  const u8* data = nullptr;
  u32 size = 0;
  u32 row_pitch = 0;
  u32 level = 0;
  u32 face = 0;
};

struct TextureFile {
  u32 width = 0;
  u32 height = 0;
  u32 level_count = 1;
  u32 faces = 1;
  u32 format = 0;
  std::vector<FileSubresource> levels;
  std::vector<u8> converted_data;
};

u32 GetDDSFormat(const DDSHeader& header) {
  if ((header.format_flags & kDDSFormatFourCC) != 0) {
    switch (header.four_cc) {
      case FourCC("DXT1"):
        return kFormatLinDXT1;
      case FourCC("DXT3"):
        return kFormatLinDXT3;
      case FourCC("DXT5"):
        return kFormatLinDXT5;
      default:
        return 0;
    }
  }
  const bool argb = header.bit_count == 32 && header.red_mask == 0x00FF0000 &&
                    header.green_mask == 0x0000FF00 && header.blue_mask == 0x000000FF &&
                    header.alpha_mask == 0xFF000000;
  return argb ? kFormatLinA8R8G8B8 : 0;
}

std::optional<TextureFile> ReadDDS(std::span<const u8> file) {
  DDSHeader header;
  std::memcpy(&header, file.data(), sizeof(header));

  TextureFile texture;
  texture.width = header.width;
  texture.height = header.height;
  texture.level_count = std::max(header.mip_levels, 1u);
  texture.faces = (header.caps[1] & kDDSCapsCube) != 0 ? kCubeFaces : 1;
  texture.format = GetDDSFormat(header);
  if (texture.format == 0 || (header.caps[1] & kDDSCapsVolume) != 0) {
    REXGPU_ERROR("DDS file, format {:08X} with {} bits is not supported", header.four_cc,
                 header.bit_count);
    return std::nullopt;
  }
  const u32 extent = std::max(texture.width, texture.height);
  if (texture.width == 0 || texture.height == 0 || extent > kMaxExtent ||
      texture.level_count > static_cast<u32>(std::bit_width(extent))) {
    REXGPU_ERROR("DDS file, bad size {} by {} with {} levels", texture.width, texture.height,
                 texture.level_count);
    return std::nullopt;
  }

  const rex::xenos::FormatInfo* info = rex::xenos::FormatInfo::Get(texture.format & kFormatMask);
  size_t offset = sizeof(header);
  for (u32 face = 0; face < texture.faces; ++face) {
    for (u32 level = 0; level < texture.level_count; ++level) {
      const u32 width = std::max(texture.width >> level, 1u);
      const u32 height = std::max(texture.height >> level, 1u);
      const u32 row_pitch =
          (width + info->block_width - 1) / info->block_width * info->GetBytesPerBlock();
      const u32 size = row_pitch * ((height + info->block_height - 1) / info->block_height);
      if (size > file.size() - offset) {
        REXGPU_ERROR("DDS file is too short, its {} bytes end in face {} level {}", file.size(),
                     face, level);
        return std::nullopt;
      }
      texture.levels.push_back({file.data() + offset, size, row_pitch, level, face});
      offset += size;
    }
  }
  return texture;
}

std::optional<TextureFile> ReadBMP(std::span<const u8> file, u32 color_key) {
  constexpr u32 kBytesPerSourceTexel = 3;
  BMPHeader header;
  std::memcpy(&header, file.data(), sizeof(header));
  const i32 file_width = header.width;
  const i32 file_height = header.height;
  const bool top_down = file_height < 0;
  const u32 width = static_cast<u32>(std::max(file_width, 0));
  const u32 height = top_down ? 0u - static_cast<u32>(file_height) : static_cast<u32>(file_height);
  if (header.bit_count != kBytesPerSourceTexel * 8 || header.compression != 0 || width == 0 ||
      height == 0 || width > kMaxExtent || height > kMaxExtent) {
    REXGPU_ERROR("BMP file, {} by {} with {} bits is not supported", file_width, file_height,
                 static_cast<u32>(header.bit_count));
    return std::nullopt;
  }
  const u32 source_pitch = (width * kBytesPerSourceTexel + 3) & ~3u;
  const u32 data_offset = header.data_offset;
  if (data_offset > file.size() ||
      static_cast<size_t>(source_pitch) * height > file.size() - data_offset) {
    REXGPU_ERROR("BMP file, {} bytes are too few for {} by {}", file.size(), width, height);
    return std::nullopt;
  }

  TextureFile texture;
  texture.width = width;
  texture.height = height;
  texture.format = kFormatLinA8R8G8B8;
  const u32 row_pitch = width * static_cast<u32>(sizeof(u32));
  texture.converted_data.resize(static_cast<size_t>(row_pitch) * height);
  for (u32 y = 0; y < height; ++y) {
    const u8* source = file.data() + data_offset +
                       static_cast<size_t>(source_pitch) * (top_down ? y : height - 1 - y);
    u8* row = texture.converted_data.data() + static_cast<size_t>(row_pitch) * y;
    for (u32 x = 0; x < width; ++x, source += kBytesPerSourceTexel) {
      u32 texel = 0xFF000000u | (u32{source[2]} << 16) | (u32{source[1]} << 8) | source[0];
      if (color_key != 0 && texel == color_key) {
        texel = 0;
      }
      std::memcpy(row + x * sizeof(texel), &texel, sizeof(texel));
    }
  }
  texture.levels.push_back({texture.converted_data.data(),
                            static_cast<u32>(texture.converted_data.size()), row_pitch, 0, 0});
  return texture;
}

std::optional<TextureFile> ReadTextureFile(std::span<const u8> file, u32 color_key) {
  u32 magic = 0;
  if (file.size() >= sizeof(magic)) {
    std::memcpy(&magic, file.data(), sizeof(magic));
  }
  if (magic == kDDSMagic && file.size() >= sizeof(DDSHeader)) {
    return ReadDDS(file);
  }
  if (static_cast<u16>(magic) == kBMPMagic && file.size() >= sizeof(BMPHeader)) {
    return ReadBMP(file, color_key);
  }
  REXGPU_ERROR("Texture file of unknown type {:08X}, {} bytes", magic, file.size());
  return std::nullopt;
}

struct FillArguments {
  be_f32 color[4];
  be_f32 texture_coordinate[2];
  be_f32 texel_size[2];
};
static_assert(sizeof(FillArguments) == 0x20);

u8 ToUNorm8(f32 value) {
  return static_cast<u8>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

// The title library writes the luminance of the color to L8 and the alpha to A8.
f32 GetSingleComponent(u32 title_format, const be_f32 (&color)[4]) {
  constexpr u32 kSwizzleMask = 0xFFF;
  constexpr u32 kLuminanceSwizzle = 0xA00;
  constexpr u32 kAlphaSwizzle = 0x124;
  switch ((title_format >> kSwizzleShift) & kSwizzleMask) {
    case kLuminanceSwizzle:
      return 0.2125f * color[0] + 0.7154f * color[1] + 0.0721f * color[2];
    case kAlphaSwizzle:
      return color[3];
    default:
      return color[0];
  }
}

bool WriteTexel(u8* out, HostFormat format, u32 title_format, const be_f32 (&color)[4]) {
  switch (format) {
    case HostFormat::kR8:
      out[0] = ToUNorm8(GetSingleComponent(title_format, color));
      return true;
    case HostFormat::kRGBA8:
    case HostFormat::kBGRA8: {
      const bool bgra = format == HostFormat::kBGRA8;
      out[0] = ToUNorm8(color[bgra ? 2 : 0]);
      out[1] = ToUNorm8(color[1]);
      out[2] = ToUNorm8(color[bgra ? 0 : 2]);
      out[3] = ToUNorm8(color[3]);
      return true;
    }
    case HostFormat::kR32F: {
      const f32 value = color[0];
      std::memcpy(out, &value, sizeof(value));
      return true;
    }
    default:
      return false;
  }
}

u32 GetTexelSize(HostFormat format) {
  switch (format) {
    case HostFormat::kR8:
      return 1;
    case HostFormat::kRGBA8:
    case HostFormat::kBGRA8:
    case HostFormat::kR32F:
      return 4;
    default:
      return 0;
  }
}

// The size, format, levels and color key that the title requests for a file. 0 and the negative
// values of the size and the format select a default or the value of the file.
struct TextureFileRequest {
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;
  u32 levels = 0;
  u32 color_key = 0;
};

void LogIgnoredRequest(const TextureFileRequest& request, const TextureFile& file) {
  const auto differs = [](u32 requested, u32 value) {
    return static_cast<i32>(requested) > 0 && requested != value;
  };
  if (differs(request.width, file.width) || differs(request.height, file.height)) {
    REXGPU_WARN_FIRST(4, "A texture file of {}x{} is not scaled to the requested {}x{}", file.width,
                      file.height, request.width, request.height);
  }
  if (static_cast<i32>(request.format) > 0 &&
      GetTitleFormat(request.format) != GetTitleFormat(file.format)) {
    REXGPU_WARN_FIRST(4, "A texture file of format {:08X} is not converted to the format {:08X}",
                      file.format, request.format);
  }
  const u32 full_chain = static_cast<u32>(std::bit_width(std::max(file.width, file.height)));
  const u32 levels = request.levels == 0 || request.levels == kDefaultLevels
                         ? full_chain
                         : std::min(request.levels, full_chain);
  if (request.levels != kLevelsOfFile && levels > file.level_count) {
    REXGPU_WARN_FIRST(4, "A texture file has {} of the {} requested levels", file.level_count,
                      levels);
  }
  if (request.color_key != 0 && file.converted_data.empty()) {
    REXGPU_WARN_FIRST(4, "The color key {:08X} does not apply to a DDS file", request.color_key);
  }
}

i32 LoadTextureFile(TextureManager& textures, const kernel::GuestMemory& memory, u32 data, u32 size,
                    const TextureFileRequest& request, bool cube, MappedPtr<be_u32> out) {
  if (!out) {
    return kFailed;
  }
  *out = 0;
  const auto bytes = memory.GetReadOnlySpan(data, size);
  if (!bytes) {
    return kFailed;
  }
  std::optional<TextureFile> file = ReadTextureFile(
      {reinterpret_cast<const u8*>(bytes->data()), bytes->size()}, request.color_key);
  if (!file) {
    return kFailed;
  }
  if (cube != (file->faces > 1)) {
    REXGPU_ERROR("The title loads a texture file with {} faces as a {} texture", file->faces,
                 cube ? "cube" : "2D");
    return kFailed;
  }
  LogIgnoredRequest(request, *file);
  const u32 levels = request.levels;
  if (levels != 0 && levels < file->level_count) {
    file->level_count = levels;
    std::erase_if(file->levels,
                  [levels](const FileSubresource& level) { return level.level >= levels; });
  }
  const u32 address =
      textures.CreateTexture(file->width, file->height, 1, file->level_count, 0, file->format, 0,
                             cube ? kTypeCubeTexture : kTypeTexture);
  HostTexture* texture = address != 0 ? textures.GetHostTexture(address) : nullptr;
  if (texture == nullptr) {
    return kFailed;
  }
  for (const FileSubresource& level : file->levels) {
    textures.WriteHostTexture(*texture, level.level, level.face,
                              std::as_bytes(std::span(level.data, level.size)), level.row_pitch);
  }
  *out = address;
  return kSucceeded;
}

}  // namespace

i32 TextureManager::CreateTextureFromFile(u32 data, u32 size, u32 width, u32 height, u32 levels,
                                          [[maybe_unused]] u32 usage, u32 format,
                                          [[maybe_unused]] u32 pool, [[maybe_unused]] u32 filter,
                                          [[maybe_unused]] u32 mip_filter, u32 color_key,
                                          [[maybe_unused]] u32 source_info,
                                          [[maybe_unused]] u32 palette, MappedPtr<be_u32> texture) {
  return LoadTextureFile(*this, GetDevice().GetMemory(), data, size,
                         {.width = width,
                          .height = height,
                          .format = format,
                          .levels = levels,
                          .color_key = color_key},
                         false, texture);
}

i32 TextureManager::CreateCubeTextureFromFile(
    u32 data, u32 size, u32 edge, u32 levels, [[maybe_unused]] u32 usage, u32 format,
    [[maybe_unused]] u32 pool, [[maybe_unused]] u32 filter, [[maybe_unused]] u32 mip_filter,
    u32 color_key, [[maybe_unused]] u32 source_info, [[maybe_unused]] u32 palette,
    MappedPtr<be_u32> texture) {
  return LoadTextureFile(
      *this, GetDevice().GetMemory(), data, size,
      {.width = edge, .height = edge, .format = format, .levels = levels, .color_key = color_key},
      true, texture);
}

i32 TextureManager::FillTexture(u32 texture, u32 callback, u32 data) {
  auto& render = GetRenderDevice().GetImpl();
  HostTextureInfo info;
  u32 title_format = 0;
  u32 arguments = 0;
  {
    std::lock_guard lock(render.mutex);
    render.AllocateOrReclaim(
        [&] { arguments = render.AllocateGuestMemory(sizeof(FillArguments), 16); });
    HostTexture* host = GetHostTexture(texture);
    if (host == nullptr) {
      render.FreeGuestMemory(arguments);
      return kFailed;
    }
    if (callback != 0 && host->from_title_header) {
      GetImpl().PrepareForCPUWrite(*host);
    }
    info = host->info;
    info.width = host->title_width;
    info.height = host->title_height;
    title_format = host->title_format;
  }
  const auto release = [&render](u32 address) {
    std::lock_guard lock(render.mutex);
    render.FreeGuestMemory(address);
  };
  const u32 texel = GetTexelSize(info.format);
  const ppc::BoundContext bound = ppc::GetBoundContext();
  if (arguments == 0 || callback == 0 || texel == 0 || bound.ctx == nullptr ||
      info.dimension != TextureDimension::k2D) {
    REXGPU_ERROR("Filling the texture at {:08X} is not supported", texture);
    release(arguments);
    return kFailed;
  }

  auto* block = GetDevice().GetMemory().GetView().TranslateVirtual<FillArguments*>(arguments);
  PPCFunc* function = ppc::ResolveFunction(callback);
  PPCContext& ctx = *bound.ctx;
  const PPCContext saved = ctx;
  ppc::OpenCallFrame(ctx, bound.base, 0);
  std::vector<std::vector<u8>> levels(info.levels);
  for (u32 level = 0; level < info.levels; ++level) {
    const u32 width = std::max(info.width >> level, 1u);
    const u32 height = std::max(info.height >> level, 1u);
    levels[level].resize(static_cast<size_t>(width) * height * texel);
    u8* out = levels[level].data();
    for (u32 y = 0; y < height; ++y) {
      for (u32 x = 0; x < width; ++x, out += texel) {
        block->texture_coordinate[0] = (static_cast<f32>(x) + 0.5f) / static_cast<f32>(width);
        block->texture_coordinate[1] = (static_cast<f32>(y) + 0.5f) / static_cast<f32>(height);
        block->texel_size[0] = 1.0f / static_cast<f32>(width);
        block->texel_size[1] = 1.0f / static_cast<f32>(height);
        ctx.r3.u64 = arguments + offsetof(FillArguments, color);
        ctx.r4.u64 = arguments + offsetof(FillArguments, texture_coordinate);
        ctx.r5.u64 = arguments + offsetof(FillArguments, texel_size);
        ctx.r6.u64 = data;
        function(ctx, bound.base);
        WriteTexel(out, info.format, title_format, block->color);
      }
    }
  }
  ppc::detail::RestoreContext(ctx, saved);
  release(arguments);

  std::lock_guard lock(render.mutex);
  HostTexture* host = GetHostTexture(texture);
  if (host == nullptr) {
    return kFailed;
  }
  for (u32 level = 0; level < std::min<u32>(info.levels, host->info.levels); ++level) {
    WriteHostTexture(*host, level, 0, std::as_bytes(std::span(levels[level])),
                     std::max(info.width >> level, 1u) * texel);
  }
  return kSucceeded;
}

}  // namespace rex::gpu::xd3d
