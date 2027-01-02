/**
 * @file        gpu/xd3d/texture.cpp
 * @brief       Textures, surfaces, locks, uploads and samplers
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/gpu/xd3d.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <xxhash.h>

#include <rex/assert.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xd3d/device_state.h"
#include "gpu/xd3d/format.h"
#include "xenos/shader/texture_border_code.h"

namespace rex::gpu::xd3d {

struct TexelLayoutHash {
  size_t operator()(const std::array<u32, 6>& layout) const {
    return static_cast<size_t>(XXH3_64bits(layout.data(), sizeof(layout)));
  }
};

// The texels of a title header that a thread reads without the renderer mutex.
struct TitleLoad {
  struct Level {
    u32 level = 0;
    u32 layer = 0;
    u32 row_pitch = 0;
    u32 slice_pitch = 0;
    std::vector<u8> texels;  // in the host format
  };
  HostTexture texture;  // the fields of the header, without host objects
  std::array<u32, 6> layout{};
  std::vector<Level> levels;
  bool complete = false;              // written before ready
  bool outdated = false;              // the title unlocked these texels after the start
  std::atomic<bool> canceled{false};  // written with the renderer mutex
  std::atomic<bool> ready{false};     // the thread no longer reads the memory of the title
};

constexpr u32 kRecentSamplerBits = 7;

struct RecentSampler {
  // No sampler state has the clamp mode that the initial key holds.
  std::array<u64, 3> key{~u64{0}};
  u32 slot = 0;
};

struct TextureManagerData {
  struct PooledTexture {
    std::unique_ptr<HostTexture> texture;
    u32 idle_swap_count = 0;
  };
  std::vector<std::unique_ptr<HostTexture>> project_textures;
  std::vector<PooledTexture> pool;
  std::vector<HostTexture*> surfaces;  // every surface that the title created, pooled or not
  u32 title_surface_count = 0;         // the surfaces with title_surface
  u64 last_write_serial = 0;
  u64 last_cleanup = 0;  // the submit value of the last DestroyIdleTextures
  std::unordered_map<u64, u32> sampler_slots;
  std::vector<NRIPtr<nri::Descriptor>> samplers;
  // The slots of sampler_slots by the whole sampler state.
  std::array<RecentSampler, 1u << kRecentSamplerBits> recent_samplers{};
  rex::log::OncePerKey<64> unsupported_formats;
  // The textures of title headers by the memory and the layout of their texels.
  std::unordered_multimap<std::array<u32, 6>, HostTexture*, TexelLayoutHash> textures_by_layout;
  std::vector<std::shared_ptr<TitleLoad>> loads;  // one for each header and each layout
  std::atomic<u32> reading_loads{0};
  std::atomic<u32> loading_threads{0};  // in a load, without the renderer mutex

  template <typename Predicate>
  std::shared_ptr<TitleLoad> FindLoad(const Predicate& predicate) const {
    const auto found =
        std::ranges::find_if(loads, [&predicate](const auto& load) { return predicate(*load); });
    return found != loads.end() ? *found : nullptr;
  }

  void ResetTitleSurface(HostTexture& surface) {
    if (surface.title_surface) {
      surface.title_surface.reset();
      --title_surface_count;
    }
  }

  void RemoveSurface(HostTexture& surface) {
    ResetTitleSurface(surface);
    std::erase(surfaces, &surface);
    for (HostTexture* other : surfaces) {
      if (other->content_source == &surface) {
        other->content_source = nullptr;
      }
    }
  }
};

void DataDeleter::operator()(TextureManagerData* manager_data) const {
  delete manager_data;
}

DataPtr<TextureManagerData> CreateTextureManagerData() {
  return DataPtr<TextureManagerData>(std::make_unique<TextureManagerData>().release());
}

namespace {

// Counts a thread that released the renderer mutex for a load.
class LoadingThread : public NonCopyable {
 public:
  explicit LoadingThread(std::atomic<u32>& count) : count_(count) { count_.fetch_add(1); }
  ~LoadingThread() { count_.fetch_sub(1); }

 private:
  std::atomic<u32>& count_;
};

// Makes a load ready when it ends.
class LoadReader : public NonCopyable {
 public:
  LoadReader(TitleLoad& load, std::atomic<u32>& count) : load_(load), count_(count) {
    count_.fetch_add(1);
  }
  ~LoadReader() {
    load_.ready.store(true, std::memory_order_release);
    load_.ready.notify_all();
    count_.fetch_sub(1);
    count_.notify_all();
  }

 private:
  TitleLoad& load_;
  std::atomic<u32>& count_;
};

constexpr u32 kResourceTypeMask = 0xF;
constexpr u32 kTypeTexture = 3;
constexpr u32 kTypeSurface = 4;
constexpr u32 kLevelSurfaceFlag = 0x40000000;
constexpr u32 kTypeVolumeTexture = 0x11;
constexpr u32 kTypeCubeTexture = 0x12;
constexpr u32 kTypeArrayTexture = 0x13;
constexpr u32 kDefaultMipPacking = 2;

constexpr u32 kSizeWidthShift = 18;
constexpr u32 kSizeHeightShift = 3;
constexpr u32 kSizeHeightMask = 0x7FFF;
constexpr u32 kLevelShift = 28;
constexpr u32 kLayerShift = 22;
constexpr u32 kLayerMask = 0x3F;
constexpr u32 kMultisampleShift = 16;
constexpr u32 kEdramBaseMask = 0xFFF;
constexpr u32 kExponentBiasShift = 20;
constexpr u32 kExponentBiasBits = 6;
constexpr u32 kExponentBiasMask = ((1u << kExponentBiasBits) - 1) << kExponentBiasShift;

constexpr u32 kEndianShift = 6;
constexpr u32 kTiledShift = 8;
constexpr u32 kSwizzleMask = 0xFFF;
// The bits of a title format that GetSwizzle reads.
constexpr u32 kSwizzleFields = kFormatMask | (kSwizzleMask << kSwizzleShift);
constexpr u32 kViewFields =
    (0xFFu << kSignShift) | (1u << kNumFormatShift) | (kSwizzleMask << kSwizzleShift);

constexpr u32 kUploadRowAlignment = 256;
constexpr u32 kUploadPlacementAlignment = 512;
constexpr u32 kLockAlignment = 16;
constexpr u32 kLockReadOnly = 0x10;
constexpr u32 kMaxIdleSwaps = 900;
// Above this count, idle title textures without host content are destroyed even when their header
// has not changed.
constexpr size_t kMaxTitleTextures = 4096;
// Above this count, the title surfaces that were idle the longest are destroyed even when their
// header has not changed.
constexpr size_t kMaxTitleSurfaces = 256;

constexpr u32 kEdramTileWidth = 80;
constexpr u32 kEdramTileHeight = 16;
constexpr u32 kEdramTileBytes = 5120;

constexpr u32 kViewCount = 4;
constexpr u32 kMaxScaleChanges = 8;

struct TextureBlockInfo {
  u32 width = 1;
  u32 height = 1;
  u32 bytes = 0;
};

struct LevelLayout {
  u32 row_pitch = 0;
  u32 slice_pitch = 0;
  u32 offset = 0;       // of the first block of the level
  u32 tile_offset = 0;  // of the tiles that hold the level
  u32 packed_x = 0;     // of the level inside its tiles, in blocks
  u32 packed_y = 0;
  u32 packed_z = 0;
};

xenos::Endian GetTitleEndian(u32 word) {
  return static_cast<xenos::Endian>((word >> kEndianShift) & 3);
}

bool IsTitleTiled(u32 word) {
  return ((word >> kTiledShift) & 1) != 0;
}

TextureBlockInfo GetBlockInfo(u32 word) {
  const rex::xenos::FormatInfo* info = rex::xenos::FormatInfo::Get(GetTitleFormat(word));
  return {info->block_width, info->block_height, info->GetBytesPerBlock()};
}

// Fixed point with the range of a render target, which the host format holds as floating point.
bool IsEDRAMFixedPoint(u32 word) {
  const xenos::TextureFormat format = GetTitleFormat(word);
  return format == xenos::TextureFormat::k_16_16_EDRAM ||
         format == xenos::TextureFormat::k_16_16_16_16_EDRAM;
}

// Expands a component of 4 to 11 bits to a host component of 8 or 16 bits.
u32 ExpandComponent(u32 value, u32 bits, u32 host_bits) {
  value &= (1u << bits) - 1;
  return (value << (host_bits - bits)) | (value >> (2 * bits - host_bits));
}

// Expands texels of a packed format, in the byte order of the host, to RGBA8 or RGBA16.
void ExpandTexels(xenos::TextureFormat format, const u8* source, u8* output, u32 count) {
  // The bits of each component, from the lowest one. A format of three components repeats the last.
  std::array<u8, 4> bits{};
  switch (rex::xenos::GetBaseFormat(format)) {
    case xenos::TextureFormat::k_1_5_5_5:
      bits = {5, 5, 5, 1};
      break;
    case xenos::TextureFormat::k_5_6_5:
      bits = {5, 6, 5, 0};
      break;
    case xenos::TextureFormat::k_6_5_5:
      bits = {5, 5, 6, 0};
      break;
    case xenos::TextureFormat::k_4_4_4_4:
      bits = {4, 4, 4, 4};
      break;
    case xenos::TextureFormat::k_10_11_11:
      bits = {11, 11, 10, 0};
      break;
    default:
      bits = {10, 11, 11, 0};
      break;
  }
  const bool words = bits[0] > 8;
  const size_t texel_size = words ? sizeof(u32) : sizeof(u16);
  for (u32 i = 0; i < count; ++i) {
    u32 texel = 0;
    std::memcpy(&texel, source + i * texel_size, texel_size);
    std::array<u16, 4> components{};
    for (size_t component = 0; component < bits.size(); ++component) {
      components[component] =
          bits[component] == 0 ? components[component - 1]
          : bits[component] == 1
              ? static_cast<u16>((texel & 1) * 0xFF)
              : static_cast<u16>(ExpandComponent(texel, bits[component], words ? 16 : 8));
      texel >>= bits[component];
    }
    if (words) {
      std::memcpy(output + i * sizeof(components), components.data(), sizeof(components));
    } else {
      const std::array<u8, 4> bytes{static_cast<u8>(components[0]), static_cast<u8>(components[1]),
                                    static_cast<u8>(components[2]), static_cast<u8>(components[3])};
      std::memcpy(output + i * sizeof(bytes), bytes.data(), sizeof(bytes));
    }
  }
}

// True when the memory of the title can be written to a texture of the host format.
bool CanUploadTitleData(u32 word, nri::Format format) {
  return IsPackedFormat(word) ||
         (GetBlockInfo(word).bytes == nri::nriGetFormatProps(format)->stride &&
          !IsEDRAMFixedPoint(word));
}

bool IsVolume(const HostTextureInfo& info) {
  return info.dimension == TextureDimension::k3D;
}

u32 FullLevelCount(u32 width, u32 height, u32 depth) {
  return static_cast<u32>(std::bit_width(std::max({width, height, depth})));
}

bool IsLevelSurface(const HostTexture& texture) {
  return texture.surface && texture.texture == nullptr;
}

rex::xenos::GuestTextureLayout GetTiledLayout(const HostTexture& texture) {
  const TextureBlockInfo blocks = GetBlockInfo(texture.title_format);
  const HostTextureInfo& info = texture.info;
  const bool volume = IsVolume(info);
  const bool cube = info.dimension == TextureDimension::kCube;
  return rex::xenos::GetGuestTextureLayout(
      volume ? xenos::DataDimension::k3D
      : cube ? xenos::DataDimension::kCube
             : xenos::DataDimension::k2DOrStacked,
      rex::AlignUp(texture.title_width, 32 * blocks.width) >> 5, texture.title_width,
      texture.title_height, volume ? info.depth : GetLayerCount(info),
      info.dimension == TextureDimension::k2DArray, true, GetTitleFormat(texture.title_format),
      texture.packed_mips, true, std::max(info.levels, 1u) - 1);
}

// The levels of the tail share its tiles. The title library returns the address of a packed level
// as the offset of its first block in linear rows, for a tiled texture too.
LevelLayout GetTiledLevelLayout(const HostTexture& texture, u32 level, u32 layer) {
  const rex::xenos::GuestTextureLayout layout = GetTiledLayout(texture);
  const u32 stored = std::min(level, layout.packed_level);
  const auto& source = stored == 0 ? layout.base : layout.mips[stored];
  LevelLayout result;
  result.row_pitch = source.row_pitch_bytes;
  result.slice_pitch = source.row_pitch_bytes * source.z_layer_stride_block_rows;
  result.tile_offset = layer * source.array_layer_stride_bytes;
  if (stored != 0) {
    result.tile_offset +=
        layout.base.array_layer_stride_bytes * layout.array_size + layout.mip_offsets_bytes[stored];
  }
  if (level >= layout.packed_level) {
    rex::xenos::GetPackedMipOffset(texture.title_width, texture.title_height,
                                   IsVolume(texture.info) ? texture.info.depth : 1,
                                   GetTitleFormat(texture.title_format), level, result.packed_x,
                                   result.packed_y, result.packed_z);
  }
  result.offset = result.tile_offset + result.packed_z * result.slice_pitch +
                  result.packed_y * result.row_pitch +
                  result.packed_x * GetBlockInfo(texture.title_format).bytes;
  return result;
}

LevelLayout GetLevelLayout(const HostTexture& texture, u32 level, u32 layer) {
  if (IsTitleTiled(texture.title_format)) {
    return GetTiledLevelLayout(texture, level, layer);
  }
  const TextureBlockInfo blocks = GetBlockInfo(texture.title_format);
  const u32 layers = GetLayerCount(texture.info);
  LevelLayout result;
  for (u32 i = 0; i <= level; ++i) {
    const u32 columns = (GetLevelSize(texture.title_width, i) + blocks.width - 1) / blocks.width;
    const u32 rows = (GetLevelSize(texture.title_height, i) + blocks.height - 1) / blocks.height;
    result.row_pitch = rex::AlignUp(columns * blocks.bytes, kUploadRowAlignment);
    result.slice_pitch = result.row_pitch * rex::AlignUp(rows, 32u);
    const u32 slices = IsVolume(texture.info) ? GetLevelSize(texture.info.depth, i) : 1;
    result.offset += result.slice_pitch * slices * (i < level ? layers : layer);
  }
  result.tile_offset = result.offset;
  return result;
}

u32 GetLockSize(const HostTexture& texture) {
  const u32 last_level = std::max(texture.info.levels, 1u) - 1;
  return GetLevelLayout(texture, last_level, GetLayerCount(texture.info)).tile_offset;
}

bool IsHalfFloatFormat(u32 title_format) {
  using Format = xenos::TextureFormat;
  switch (rex::xenos::GetBaseFormat(GetTitleFormat(title_format))) {
    case Format::k_16_FLOAT:
    case Format::k_16_16_FLOAT:
    case Format::k_16_16_16_16_FLOAT:
    case Format::k_16_EXPAND:
    case Format::k_16_16_EXPAND:
    case Format::k_16_16_16_16_EXPAND:
      return true;
    default:
      return false;
  }
}

// The exponent 31 of a title is a number and not an infinity or a NaN. The largest number of the
// host format is the closest one.
void ClampHalfFloats(std::span<u8> row) {
  constexpr u16 kSignBit = 0x8000;
  constexpr u16 kExponentMask = 0x7C00;
  constexpr u16 kLargest = 0x7BFF;
  for (size_t i = 0; i + sizeof(u16) <= row.size(); i += sizeof(u16)) {
    u16 value = 0;
    std::memcpy(&value, &row[i], sizeof(value));
    if ((value & kExponentMask) == kExponentMask) {
      value = static_cast<u16>((value & kSignBit) | kLargest);
      std::memcpy(&row[i], &value, sizeof(value));
    }
  }
}

// Exchanges the first and the third component of each texel of a format with four components.
void ExchangeRedAndBlue(std::span<u8> row, const nri::FormatProps& props) {
  if (props.redBits == 10) {
    for (size_t i = 0; i + sizeof(u32) <= row.size(); i += sizeof(u32)) {
      u32 texel = 0;
      std::memcpy(&texel, &row[i], sizeof(texel));
      texel = (texel & 0xC00FFC00) | ((texel & 0x3FF) << 20) | ((texel >> 20) & 0x3FF);
      std::memcpy(&row[i], &texel, sizeof(texel));
    }
    return;
  }
  const size_t component = props.stride / 4;
  for (size_t i = 0; i + props.stride <= row.size(); i += props.stride) {
    const auto first = row.subspan(i, component);
    std::ranges::swap_ranges(first, row.subspan(i + 2 * component, component));
  }
}

enum class TexelSource : u8 { kTitle, kProject, kConverted };

constexpr nri::Format kLinearCopyFormat = nri::Format::R8_UNORM;

// The linear value of each 8 bit code with the gamma sign mode.
constexpr std::array<u8, 256> kGammaToLinear = [] {
  std::array<u8, 256> values{};
  for (u32 code = 0; code < values.size(); ++code) {
    values[code] = GetLinearByte(code);
  }
  return values;
}();

// Converts rows of texels to the format of a host texture.
class TexelRowConverter {
 public:
  TexelRowConverter(const HostTexture& texture, u32 columns, xenos::Endian endian,
                    TexelSource source)
      : props_(nri::nriGetFormatProps(texture.format)),
        title_format_(texture.title_format),
        columns_(columns),
        endian_(endian),
        packed_(source == TexelSource::kTitle && IsPackedFormat(texture.title_format)),
        // BGRA8 has the component order of the title.
        reversed_(source == TexelSource::kTitle && texture.bgra &&
                  texture.info.format != HostFormat::kBGRA8),
        // The project can select another host format for a texture of the title.
        half_floats_(source != TexelSource::kConverted && props_->isFloat &&
                     props_->redBits == 16 && IsHalfFloatFormat(texture.title_format)) {
    const size_t row_bytes = size_t{columns} * props_->stride;
    if (packed_) {
      title_row_.resize(size_t{columns} * GetBlockInfo(title_format_).bytes);
    } else if (half_floats_) {
      title_row_.resize(row_bytes);
    }
    if (reversed_) {
      host_row_.resize(row_bytes);
    }
  }

  bool IsCopy() const {
    return endian_ == xenos::Endian::kNone && !packed_ && !reversed_ && !half_floats_;
  }

  void Convert(const u8* source, u8* output) {
    u8* converted = reversed_ ? host_row_.data() : output;
    if (packed_) {
      rex::xenos::CopySwapBlock(endian_, title_row_.data(), source, title_row_.size());
      ExpandTexels(GetTitleFormat(title_format_), title_row_.data(), converted, columns_);
    } else if (half_floats_) {
      rex::xenos::CopySwapBlock(endian_, title_row_.data(), source, title_row_.size());
      ClampHalfFloats(title_row_);
      std::memcpy(converted, title_row_.data(), title_row_.size());
    } else {
      rex::xenos::CopySwapBlock(endian_, converted, source, size_t{columns_} * props_->stride);
    }
    if (reversed_) {
      ExchangeRedAndBlue(host_row_, *props_);
      std::memcpy(output, host_row_.data(), host_row_.size());
    }
  }

 private:
  const nri::FormatProps* props_;
  u32 title_format_;
  u32 columns_;
  xenos::Endian endian_;
  bool packed_;
  bool reversed_;
  bool half_floats_;
  std::vector<u8> title_row_;
  std::vector<u8> host_row_;
};

bool UploadSubresource(CommandList& list, FrameRing& frames, HostTexture& texture, u32 level,
                       u32 layer, const u8* data, u32 row_pitch, u32 slice_pitch,
                       xenos::Endian endian, TexelSource source) {
  const nri::FormatProps* props = nri::nriGetFormatProps(texture.format);
  const u32 width = GetLevelSize(texture.info.width, level);
  const u32 height = GetLevelSize(texture.info.height, level);
  const u32 slices = IsVolume(texture.info) ? GetLevelSize(texture.info.depth, level) : 1;
  const u32 columns = (width + props->blockWidth - 1) / props->blockWidth;
  const u32 rows = (height + props->blockHeight - 1) / props->blockHeight;
  const u32 staged_row = rex::AlignUp(columns * props->stride, kUploadRowAlignment);
  const u32 staged_slice = rex::AlignUp(staged_row * rows, kUploadPlacementAlignment);
  // The linear copy has texels of one byte, as the texture has.
  const bool has_linear_copy = texture.linear_copy != nullptr;
  const UploadAllocation linear =
      has_linear_copy ? frames.Allocate(staged_slice * slices, kUploadPlacementAlignment)
                      : UploadAllocation{};
  const UploadAllocation upload = frames.Allocate(staged_slice * slices, kUploadPlacementAlignment);
  if (upload.memory == nullptr || (has_linear_copy && linear.memory == nullptr)) {
    REXGPU_WARN_FIRST(8, "No upload memory for a texture of {} by {}", width, height);
    return false;
  }
  TexelRowConverter converter(texture, columns, endian, source);
  for (u32 z = 0; z < slices; ++z) {
    for (u32 y = 0; y < rows; ++y) {
      converter.Convert(data + size_t{z} * slice_pitch + size_t{y} * row_pitch,
                        upload.memory + size_t{z} * staged_slice + size_t{y} * staged_row);
    }
  }
  if (has_linear_copy) {
    REX_ASSERT(converter.IsCopy() && props->stride == 1);
    for (u32 z = 0; z < slices; ++z) {
      for (u32 y = 0; y < rows; ++y) {
        const u8* const row = data + size_t{z} * slice_pitch + size_t{y} * row_pitch;
        u8* const output = linear.memory + size_t{z} * staged_slice + size_t{y} * staged_row;
        std::transform(row, row + columns, output, [](u8 code) { return kGammaToLinear[code]; });
      }
    }
  }
  const auto upload_slices = [&](nri::Texture* destination, const UploadAllocation& staged) {
    for (u32 z = 0; z < slices; ++z) {
      nri::TextureRegionDesc region{};
      region.z = static_cast<nri::Dim_t>(z);
      region.width = nri::WHOLE_SIZE;
      region.height = nri::WHOLE_SIZE;
      region.depth = 1;
      region.mipOffset = static_cast<nri::Dim_t>(level);
      region.layerOffset = static_cast<nri::Dim_t>(layer);
      const nri::TextureDataLayoutDesc layout{
          .offset = staged.buffer.offset + u64{z} * staged_slice,
          .rowPitch = staged_row,
          .slicePitch = staged_slice};
      list.UploadTexture(destination, region, staged.buffer.buffer, layout);
    }
  };
  list.Transition(texture, kStateCopyDestination);
  if (has_linear_copy) {
    list.Transition(texture.linear_copy.get(), texture.linear_copy_state, kStateCopyDestination);
  }
  upload_slices(texture.texture.get(), upload);
  if (has_linear_copy) {
    upload_slices(texture.linear_copy.get(), linear);
    list.Transition(texture.linear_copy.get(), texture.linear_copy_state, kStateShaderRead);
  }
  HostTexture* slice = texture.first_slice.get();
  if (slice != nullptr && slice->texture != nullptr && level < slice->info.levels) {
    nri::TextureRegionDesc region{};
    region.width = nri::WHOLE_SIZE;
    region.height = nri::WHOLE_SIZE;
    region.depth = 1;
    region.mipOffset = static_cast<nri::Dim_t>(level);
    const nri::TextureDataLayoutDesc layout{
        .offset = upload.buffer.offset, .rowPitch = staged_row, .slicePitch = staged_slice};
    list.Transition(*slice, kStateCopyDestination);
    list.UploadTexture(slice->texture.get(), region, upload.buffer.buffer, layout);
    list.Transition(*slice, kStateShaderRead);
  }
  return true;
}

// The bits of the address of a byte that the swap inverts inside each 32 bit word.
u32 GetSwapMask(xenos::Endian endian) {
  constexpr std::array<u32, 4> kMasks{0, 1, 3, 2};
  return kMasks[static_cast<u32>(endian) & 3];
}

// True when the swap moves bytes from one texel to another.
bool SwapsAcrossTexels(u32 texel_bytes, xenos::Endian endian) {
  return GetSwapMask(endian) >= texel_bytes;
}

// Where the title stores the blocks of one level.
struct TexelLayout {
  u32 row_pitch = 0;
  u32 slice_rows = 0;
  bool tiled = false;
  bool volume = false;
  u32 packed_x = 0;
  u32 packed_y = 0;
  u32 packed_z = 0;
};

// Copies rows of blocks of one slice to rows without padding. Bytes that a swap moves from one
// texel to another are swapped here, and the caller swaps all others. A block outside of the memory
// leaves its output unchanged.
void CopyTexelRows(std::span<const std::byte> memory, const TexelLayout& layout, u32 columns,
                   u32 first_row, u32 rows, u32 slice, u32 texel_bytes, xenos::Endian endian,
                   u8* out) {
  const u32 log2 = rex::log2_floor(texel_bytes);
  const u32 pitch = layout.row_pitch / texel_bytes;
  const bool swaps = SwapsAcrossTexels(texel_bytes, endian);
  const u32 swap_mask = GetSwapMask(endian);
  const i32 bz = static_cast<i32>(slice + layout.packed_z);
  for (u32 y = first_row; y < first_row + rows; ++y) {
    const i32 by = static_cast<i32>(y + layout.packed_y);
    const auto get_offset = [&](u32 bx) -> i64 {
      if (!layout.tiled) {
        return (i64{bz} * layout.slice_rows + by) * layout.row_pitch + i64{bx} * texel_bytes;
      }
      if (layout.volume) {
        return rex::xenos::GetTiledOffset3D(static_cast<i32>(bx), by, bz, pitch, layout.slice_rows,
                                            log2);
      }
      return rex::xenos::GetTiledOffset2D(static_cast<i32>(bx), by, pitch, log2);
    };
    if (layout.tiled && !swaps && std::has_single_bit(texel_bytes)) {
      rex::xenos::CopyTiledRow(memory, layout.packed_x, columns, log2, out, get_offset);
      out += size_t{columns} * texel_bytes;
      continue;
    }
    for (u32 x = 0; x < columns; ++x, out += texel_bytes) {
      const i64 offset = get_offset(x + layout.packed_x);
      if (offset < 0 || static_cast<u64>(offset) + texel_bytes > memory.size()) {
        continue;
      }
      if (!swaps) {
        std::memcpy(out, memory.data() + offset, texel_bytes);
        continue;
      }
      for (u32 i = 0; i < texel_bytes; ++i) {
        const size_t source = (static_cast<size_t>(offset) + i) ^ swap_mask;
        out[i] = source < memory.size() ? std::to_integer<u8>(memory[source]) : u8{0};
      }
    }
  }
}

void CopyTexels(std::span<const std::byte> memory, const TexelLayout& layout, u32 columns, u32 rows,
                u32 slices, u32 texel_bytes, xenos::Endian endian, std::vector<u8>& output) {
  const size_t slice_bytes = size_t{columns} * rows * texel_bytes;
  output.assign(slice_bytes * slices, 0);
  for (u32 z = 0; z < slices; ++z) {
    CopyTexelRows(memory, layout, columns, 0, rows, z, texel_bytes, endian,
                  output.data() + z * slice_bytes);
  }
}

// True when a fast fetch of the title format reads the linear copy of the texture.
bool TakesLinearCopy(const HostTexture& texture, u32 title_format) {
  return texture.info.format == HostFormat::kR8 && texture.format == nri::Format::R8_UNORM &&
         RequiresLinearCopy(title_format);
}

nri::TextureViewDesc GetSampledViewDesc(const HostTexture& texture, u32 title_format) {
  const HostTextureInfo& info = texture.info;
  nri::TextureViewDesc view{};
  view.texture = texture.texture.get();
  view.type = info.dimension == TextureDimension::k2DArray ? nri::TextureView::TEXTURE_ARRAY
              : info.dimension == TextureDimension::kCube  ? nri::TextureView::TEXTURE_CUBE
                                                           : nri::TextureView::TEXTURE;
  view.format = texture.surface ? texture.format : GetSampledFormat(title_format, texture.format);
  view.mipNum = nri::REMAINING;
  view.layerNum = static_cast<nri::Dim_t>(GetLayerCount(info));
  view.sliceNum = nri::REMAINING;
  view.planes = IsDepth(info.format) ? nri::PlaneBits::DEPTH : nri::PlaneBits::ALL;
  view.components = GetSwizzle(title_format, info.format, texture.bgra);
  return view;
}

NRIPtr<nri::Descriptor> CreateLinearCopyView(HostDevice& host, const HostTexture& texture,
                                             u32 title_format) {
  nri::TextureViewDesc view = GetSampledViewDesc(texture, title_format);
  view.texture = texture.linear_copy.get();
  view.format = kLinearCopyFormat;
  return host.CreateTextureView(view, "linear texture copy");
}

bool CreateSampledView(HostDevice& host, const HostTexture& texture, u32 title_format,
                       const std::string& name, SampledView& sampled) {
  const HostTextureInfo& info = texture.info;
  nri::TextureViewDesc view = GetSampledViewDesc(texture, title_format);
  sampled.title_format = title_format;
  sampled.view = host.CreateTextureView(view, name.c_str());
  if (sampled.view == nullptr) {
    return false;
  }
  const nri::Format linear_format =
      texture.surface ? texture.format : GetLinearFormat(title_format, texture.format);
  if (linear_format != texture.format) {
    view.format = linear_format;
    sampled.linear_view = host.CreateTextureView(view, name.c_str());
    if (sampled.linear_view == nullptr) {
      return false;
    }
  } else if (texture.linear_copy != nullptr && TakesLinearCopy(texture, title_format)) {
    sampled.linear_view = CreateLinearCopyView(host, texture, title_format);
  }

  const bool is_array = info.dimension == TextureDimension::k2DArray;
  sampled.slot = host.AllocateTextureSlot(*sampled.view, is_array);
  if (sampled.linear_view != nullptr) {
    sampled.linear_slot = host.AllocateTextureSlot(*sampled.linear_view, is_array);
  }
  return true;
}

void ExchangeView(HostTexture& texture, SampledView& sampled) {
  std::swap(texture.title_format, sampled.title_format);
  std::swap(texture.view, sampled.view);
  std::swap(texture.linear_view, sampled.linear_view);
  std::swap(texture.slot, sampled.slot);
  std::swap(texture.linear_slot, sampled.linear_slot);
}

bool CreateSampledViews(HostDevice& host, HostTexture& texture, const std::string& name) {
  SampledView sampled;
  if (!CreateSampledView(host, texture, texture.title_format, name, sampled)) {
    return false;
  }
  ExchangeView(texture, sampled);
  return true;
}

// Null when the view cannot be created. The pointer is valid until the next call. With title format
// 0, the view has no swizzle.
SampledView* GetCachedView(HostDevice& host, HostTexture& texture, u32 title_format) {
  if (texture.texture == nullptr) {
    return nullptr;
  }
  const auto found =
      std::ranges::find(texture.other_views, title_format, &SampledView::title_format);
  if (found != texture.other_views.end()) {
    return &*found;
  }
  SampledView sampled;
  if (!CreateSampledView(host, texture, title_format, "texture", sampled)) {
    REXGPU_ERROR("Creating a view of a texture of {} by {} failed", texture.info.width,
                 texture.info.height);
    return nullptr;
  }
  return &texture.other_views.emplace_back(std::move(sampled));
}

// As GetCachedView, for the view fields of a title format.
SampledView* FindOtherView(HostDevice& host, HostTexture& texture, u32 title_format) {
  return GetCachedView(host, texture,
                       (texture.title_format & ~kViewFields) | (title_format & kViewFields));
}

// True when the view of the texture exchanges or replaces its components.
bool HasSwizzle(const HostTexture& texture) {
  using Swizzle = nri::ComponentSwizzle;
  const nri::ComponentMapping mapping =
      GetSwizzle(texture.title_format, texture.info.format, texture.bgra);
  return texture.title_format != 0 && (mapping.r != Swizzle::R || mapping.g != Swizzle::G ||
                                       mapping.b != Swizzle::B || mapping.a != Swizzle::A);
}

void DestroySampledViews(FrameRing& frames, HostTexture& texture) {
  const auto destroy = [&frames](u32& slot, NRIPtr<nri::Descriptor>& view) {
    if (slot != 0) {
      frames.FreeTextureSlotDeferred(slot);
      slot = 0;
    }
    frames.DestroyDeferred(std::move(view));
  };
  destroy(texture.slot, texture.view);
  destroy(texture.linear_slot, texture.linear_view);
  for (SampledView& sampled : texture.other_views) {
    destroy(sampled.slot, sampled.view);
    destroy(sampled.linear_slot, sampled.linear_view);
  }
  texture.other_views.clear();
}

bool CreateHostResources(HostDevice& host, HostTexture& texture, const std::string& name,
                         std::atomic<u64>& texture_generation) {
  const HostTextureInfo& info = texture.info;
  const bool depth = IsDepth(info.format);
  const bool volume = IsVolume(info);
  const bool attachment =
      !volume && !IsBlockCompressed(info.format) && (depth || info.render_target);

  nri::TextureDesc desc{};
  desc.type = volume ? nri::TextureType::TEXTURE_3D : nri::TextureType::TEXTURE_2D;
  desc.usage = nri::TextureUsageBits::SHADER_RESOURCE;
  if (attachment) {
    desc.usage |= depth ? nri::TextureUsageBits::DEPTH_STENCIL_ATTACHMENT
                        : nri::TextureUsageBits::COLOR_ATTACHMENT;
  }
  desc.format = texture.format;
  desc.width = static_cast<nri::Dim_t>(info.width);
  desc.height = static_cast<nri::Dim_t>(info.height);
  desc.depth = static_cast<nri::Dim_t>(volume ? info.depth : 1);
  desc.mipNum = static_cast<nri::Dim_t>(std::max(info.levels, 1u));
  desc.layerNum = static_cast<nri::Dim_t>(GetLayerCount(info));
  desc.sampleNum = static_cast<nri::Sample_t>(std::max(info.sample_count, 1u));
  texture.texture = host.CreateTexture(desc, name);
  if (texture.texture == nullptr) {
    return false;
  }

  if (!CreateSampledViews(host, texture, name)) {
    return false;
  }

  if (attachment) {
    nri::TextureViewDesc target{};
    target.texture = texture.texture.get();
    target.type =
        depth ? nri::TextureView::DEPTH_STENCIL_ATTACHMENT : nri::TextureView::COLOR_ATTACHMENT;
    target.format = texture.format;
    target.mipNum = 1;
    target.layerNum = 1;
    texture.attachment = host.CreateTextureView(target, name.c_str());
    if (texture.attachment == nullptr) {
      return false;
    }
  }

  texture.state = kStateUndefined;
  texture.content_undefined = true;

  if (volume && !depth) {
    texture.first_slice = std::make_unique<HostTexture>();
    HostTexture& slice = *texture.first_slice;
    slice.info = info;
    slice.info.dimension = TextureDimension::k2D;
    slice.info.depth = 1;
    slice.info.levels =
        std::min(std::max(info.levels, 1u), FullLevelCount(info.width, info.height, 1));
    slice.info.render_target = false;
    slice.format = texture.format;
    slice.title_width = texture.title_width;
    slice.title_height = texture.title_height;
    slice.title_format = texture.title_format;
    slice.bgra = texture.bgra;
    if (!CreateHostResources(host, slice, name, texture_generation)) {
      return false;
    }
    HostTexture*& view_2d = texture.dimension_textures[static_cast<size_t>(TextureDimension::k2D)];
    if (view_2d == nullptr) {
      view_2d = &slice;
    }
  }
  texture_generation.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void DestroyHostResources(FrameRing& frames, HostTexture& texture,
                          std::atomic<u64>& texture_generation) {
  const bool had_texture = texture.texture != nullptr;
  if (frames.IsOpen() && had_texture) {
    if (CommandList* list = frames.GetList()) {
      list->UnbindTarget(texture.texture.get());
    }
  }
  DestroySampledViews(frames, texture);
  frames.DestroyDeferred(std::move(texture.attachment));
  frames.DestroyDeferred(std::move(texture.texture));
  frames.DestroyDeferred(std::move(texture.linear_copy));
  texture.linear_copy_state = kStateUndefined;
  texture.linear_copy_refused = false;
  texture.state = kStateUndefined;
  texture.content_undefined = true;
  if (texture.first_slice != nullptr) {
    HostTexture*& view_2d = texture.dimension_textures[static_cast<size_t>(TextureDimension::k2D)];
    if (view_2d == texture.first_slice.get()) {
      view_2d = nullptr;
    }
    DestroyHostResources(frames, *texture.first_slice, texture_generation);
    texture.first_slice.reset();
  }
  if (had_texture) {
    texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

std::unique_ptr<HostTexture> ExtractTexture(std::vector<std::unique_ptr<HostTexture>>& list,
                                            const HostTexture& texture) {
  const auto found =
      std::ranges::find_if(list, [&texture](const auto& entry) { return entry.get() == &texture; });
  if (found == list.end()) {
    return nullptr;
  }
  std::unique_ptr<HostTexture> result = std::move(*found);
  list.erase(found);
  return result;
}

void CancelPendingResolve(HostTexture& texture, std::atomic<u64>& texture_generation) {
  if (texture.resolve_source != nullptr) {
    std::erase(texture.resolve_source->resolve_destinations, &texture);
    texture.resolve_source = nullptr;
    if (texture.write_serial == 0) {
      texture.memory_hash.reset();
    }
    texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

u32 TitleFormatOfFetch(const xenos::TextureFetch& fetch) {
  return static_cast<u32>(fetch.format) | (static_cast<u32>(fetch.endianness) << kEndianShift) |
         (static_cast<u32>(fetch.tiled) << kTiledShift) |
         (((fetch.dword_0 >> 2) & 0xFF) << kSignShift) |
         (static_cast<u32>(fetch.num_format) << kNumFormatShift) |
         (static_cast<u32>(fetch.swizzle) << kSwizzleShift);
}

// BGRA8 has no signed view.
bool RequiresSignedView(u32 title_format) {
  constexpr nri::Format kColor = nri::Format::RGBA8_UNORM;
  return rex::xenos::GetBaseFormat(GetTitleFormat(title_format)) ==
             xenos::TextureFormat::k_8_8_8_8 &&
         GetSampledFormat(title_format, kColor) != kColor;
}

bool LacksSignedView(const HostTexture& texture, u32 title_format) {
  return texture.info.format == HostFormat::kBGRA8 && RequiresSignedView(title_format);
}

// Sets `bgra` as GetHostFormat does.
HostFormat GetTextureFormat(u32 title_format, bool& bgra) {
  const HostFormat format = GetHostFormat(title_format, bgra);
  return bgra && RequiresSignedView(title_format) ? HostFormat::kRGBA8 : format;
}

template <typename Predicate>
bool AnyTitleHeader(const HostTexture& texture, const Predicate& predicate) {
  return predicate(texture) ||
         std::ranges::any_of(texture.sharing_headers, [&predicate](const HostTexture* header) {
           return predicate(*header);
         });
}

// True for a texture without a linear copy when a view or a header of it reads one.
bool LacksLinearCopy(const HostTexture& texture) {
  if (texture.texture == nullptr || texture.linear_copy != nullptr || texture.surface ||
      texture.info.sample_count > 1 || texture.scale_x != 1.0f || texture.scale_y != 1.0f) {
    return false;
  }
  const auto takes_copy = [&texture](u32 title_format) {
    return TakesLinearCopy(texture, title_format);
  };
  return takes_copy(texture.title_format) ||
         std::ranges::any_of(texture.other_views, takes_copy, &SampledView::title_format) ||
         AnyTitleHeader(texture, [&takes_copy](const HostTexture& header) {
           return takes_copy(TitleFormatOfFetch(std::bit_cast<xenos::TextureFetch>(header.fetch)));
         });
}

}  // namespace

HostFormat GetDefaultHostFormat(const HostTexture& texture) {
  bool bgra = false;
  const HostFormat format = GetHostFormat(texture.title_format, bgra);
  if (format != HostFormat::kRGBA8 && format != HostFormat::kBGRA8) {
    return format;
  }
  const auto requires_signed_view = [](const HostTexture& header) {
    return RequiresSignedView(TitleFormatOfFetch(std::bit_cast<xenos::TextureFetch>(header.fetch)));
  };
  const bool is_signed = !texture.surface && (RequiresSignedView(texture.title_format) ||
                                              AnyTitleHeader(texture, requires_signed_view));
  return texture.bgra && !is_signed ? HostFormat::kBGRA8 : HostFormat::kRGBA8;
}

namespace {

HostFormat GetAllowedHostFormat(HostFormat requested, HostFormat base) {
  if (requested == base) {
    return base;
  }
  if (requested == HostFormat::kUnknown || IsDepth(requested) || IsDepth(base) ||
      IsBlockCompressed(requested) || IsBlockCompressed(base)) {
    REXGPU_WARN_FIRST(1, "host format {} cannot replace host format {} of a surface",
                      static_cast<u32>(requested), static_cast<u32>(base));
    return base;
  }
  return requested;
}

bool IsFloatFormat(HostFormat format) {
  return format >= HostFormat::kR16F && format <= HostFormat::kRGBA32F;
}

// True for a surface whose host values are the signed numbers that a signed texture reads.
bool HasSignedNumbers(const HostTexture& surface) {
  const xenos::TextureFormat format =
      rex::xenos::GetBaseFormat(GetTitleFormat(surface.title_format));
  return IsEDRAMFixedPoint(surface.title_format) || format == xenos::TextureFormat::k_16_FLOAT ||
         format == xenos::TextureFormat::k_16_16_FLOAT ||
         format == xenos::TextureFormat::k_16_16_16_16_FLOAT ||
         format == xenos::TextureFormat::k_32_FLOAT ||
         format == xenos::TextureFormat::k_32_32_FLOAT ||
         format == xenos::TextureFormat::k_32_32_32_32_FLOAT;
}

// Keeps the base when only the base has the signed or linear view that the title reads. A texture
// that holds signed or linear values needs no such view. The source is the surface of a resolve, or
// null to keep the current content.
HostFormat GetAllowedTextureFormat(const HostTexture& texture, HostFormat requested,
                                   HostFormat base, const HostTexture* source) {
  const HostFormat allowed = GetAllowedHostFormat(requested, base);
  if (allowed == base || texture.surface) {
    return allowed;
  }
  const nri::Format allowed_format = GetNRIFormat(allowed);
  const nri::Format base_format = GetNRIFormat(base);
  const bool has_linear_values =
      !texture.keeps_base_format &&
      (source != nullptr ? HasLinearValues(*source) : texture.linear_content);
  const bool has_signed_values =
      IsFloatFormat(allowed) &&
      (source != nullptr ? HasSignedNumbers(*source) : IsFloatFormat(texture.info.format));
  const auto loses_view = [&](u32 title_format) {
    return (!has_signed_values && GetSampledFormat(title_format, base_format) != base_format &&
            GetSampledFormat(title_format, allowed_format) == allowed_format) ||
           (!has_linear_values && GetLinearFormat(title_format, base_format) != base_format &&
            GetLinearFormat(title_format, allowed_format) == allowed_format);
  };
  const bool keeps_base =
      loses_view(texture.title_format) ||
      AnyTitleHeader(texture, [&loses_view](const HostTexture& header) {
        return loses_view(TitleFormatOfFetch(std::bit_cast<xenos::TextureFetch>(header.fetch)));
      });
  if (keeps_base) {
    REXGPU_WARN_FIRST(1,
                      "host format {} cannot replace host format {} of a texture with signed or "
                      "gamma components",
                      static_cast<u32>(requested), static_cast<u32>(base));
    return base;
  }
  return allowed;
}

u32 GetScaledSize(u32 size, f32 scale) {
  return std::max(static_cast<u32>(std::lround(static_cast<f32>(size) * scale)), 1u);
}

// Reduces both axes by one factor until the scaled size fits the largest texture of the host.
void LimitScale(u32 width, u32 height, u32 max_size, f32& scale_x, f32& scale_y) {
  const f32 largest =
      std::max(static_cast<f32>(width) * scale_x, static_cast<f32>(height) * scale_y);
  if (largest > static_cast<f32>(max_size)) {
    const f32 factor = static_cast<f32>(max_size) / largest;
    scale_x *= factor;
    scale_y *= factor;
  }
}

// True for a texture of the title that can have another size than the title reads.
bool IsScalableTexture(const HostTexture& texture) {
  const HostTextureInfo& info = texture.info;
  return !texture.surface && !texture.from_title_header && texture.title_address != 0 &&
         (info.dimension == TextureDimension::k2DArray ||
          (info.dimension == TextureDimension::k2D && info.depth <= 1)) &&
         info.levels <= 1 && info.sample_count == 1 && !texture.cpu_written &&
         texture.attachment != nullptr;
}

void RecreateHostResources(HostDevice& host, FrameRing& frames, HostTexture& texture, f32 scale_x,
                           f32 scale_y, HostFormat format, u32 sample_count,
                           std::atomic<u64>& texture_generation) {
  if ((scale_x != texture.scale_x || scale_y != texture.scale_y) &&
      ++texture.scale_changes > kMaxScaleChanges) {
    REXGPU_WARN_FIRST(1, "The scale of a texture of {} by {} changed more than {} times",
                      texture.title_width, texture.title_height, kMaxScaleChanges);
  }
  texture.scale_x = scale_x;
  texture.scale_y = scale_y;
  texture.info.width = GetScaledSize(texture.title_width, scale_x);
  texture.info.height = GetScaledSize(texture.title_height, scale_y);
  texture.info.sample_count = sample_count;
  texture.info.format = format;
  texture.format = GetNRIFormat(format);
  DestroyHostResources(frames, texture, texture_generation);
  if (!CreateHostResources(host, texture, "scaled texture", texture_generation)) {
    REXGPU_ERROR("Creating a texture of {} by {} failed", texture.info.width, texture.info.height);
  }
  texture_generation.fetch_add(1, std::memory_order_relaxed);
}

void ResetOptionsForCPUWrite(HostDevice& host, FrameRing& frames, HostTexture& texture,
                             std::atomic<u64>& texture_generation) {
  texture.cpu_written = true;
  SetLinearContent(texture, false, texture_generation);
  const HostFormat format = GetDefaultHostFormat(texture);
  if (texture.scale_x == 1.0f && texture.scale_y == 1.0f && texture.info.format == format) {
    return;
  }
  RecreateHostResources(host, frames, texture, 1.0f, 1.0f, format, texture.info.sample_count,
                        texture_generation);
}

xenos::TextureFetch ReadFetch(const kernel::xd3d::TextureHeader& header) {
  std::array<u32, 6> words{};
  for (size_t i = 0; i < words.size(); ++i) {
    words[i] = header.fetch[i];
  }
  return std::bit_cast<xenos::TextureFetch>(words);
}

bool GetTextureInfoFromFetch(const xenos::TextureFetch& fetch, HostTextureInfo& info,
                             u32& title_format, bool& bgra) {
  u32 width = 0;
  u32 height = 0;
  u32 depth = 0;
  u32 base_page = 0;
  u32 mip_page = 0;
  u32 min_level = 0;
  u32 max_level = 0;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, &width, &height, &depth, &base_page,
                                               &mip_page, &min_level, &max_level, false);
  if (base_page == 0 && mip_page == 0) {
    return false;
  }
  title_format = TitleFormatOfFetch(fetch);
  info = {};
  info.format = GetTextureFormat(title_format, bgra);
  if (info.format == HostFormat::kUnknown) {
    return false;
  }
  info.width = width + 1;
  info.height = fetch.dimension == xenos::DataDimension::k1D ? 1 : height + 1;
  switch (fetch.dimension) {
    case xenos::DataDimension::k3D:
      info.dimension = TextureDimension::k3D;
      info.depth = depth + 1;
      break;
    case xenos::DataDimension::kCube:
      info.dimension = TextureDimension::kCube;
      info.depth = kCubeFaces;
      break;
    default:
      info.dimension = fetch.stacked ? TextureDimension::k2DArray : TextureDimension::k2D;
      info.depth = fetch.stacked ? depth + 1 : 1;
      break;
  }
  info.levels = std::min(max_level + 1,
                         FullLevelCount(info.width, info.height, IsVolume(info) ? info.depth : 1));
  info.title_width = info.width;
  info.title_height = info.height;
  return true;
}

// The first page of the title with the same physical memory. The other pages do not change.
u32 GetPhysicalPage(u32 page) {
  constexpr u32 kFirstPhysicalPage = 0xA0000;
  constexpr u32 kFirstOffsetPage = 0xE0000;
  constexpr u32 kPhysicalPageMask = 0x1FFFF;
  return page < kFirstPhysicalPage
             ? page
             : kFirstPhysicalPage + (page & kPhysicalPageMask) + (page >= kFirstOffsetPage ? 1 : 0);
}

// The fields of a fetch constant that select the memory and the layout of the texels. All others
// are 0.
std::array<u32, 6> GetTexelLayout(const xenos::TextureFetch& fetch, u32 levels) {
  xenos::TextureFetch layout{};
  layout.pitch = fetch.pitch;
  layout.tiled = fetch.tiled;
  layout.format = rex::xenos::GetBaseFormat(fetch.format);
  layout.endianness = fetch.endianness;
  layout.base_address = GetPhysicalPage(fetch.base_address);
  layout.dimension = fetch.dimension;
  layout.packed_mips = fetch.packed_mips;
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      layout.size_1d.width = fetch.size_1d.width;
      break;
    case xenos::DataDimension::k3D:
      layout.dword_2 = fetch.dword_2;
      break;
    default:
      layout.size_2d.width = fetch.size_2d.width;
      layout.size_2d.height = fetch.size_2d.height;
      if (fetch.dimension == xenos::DataDimension::k2DOrStacked && fetch.stacked) {
        layout.stacked = 1;
        layout.size_2d.stack_depth = fetch.size_2d.stack_depth;
      }
      break;
  }
  if (levels > 1) {
    layout.mip_max_level = levels - 1;
    layout.mip_address = GetPhysicalPage(fetch.mip_address);
  }
  return std::bit_cast<std::array<u32, 6>>(layout);
}

u32 GetFirstLevel(const xenos::TextureFetch& fetch) {
  u32 min_level = 0;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr,
                                               &min_level, nullptr, true);
  return min_level;
}

std::array<u32, 6> GetTexelLayout(const HostTexture& texture) {
  return GetTexelLayout(std::bit_cast<xenos::TextureFetch>(texture.fetch), texture.info.levels);
}

HostTexture& GetSharedTexture(HostTexture& header) {
  return header.shared != nullptr ? *header.shared : header;
}

// True when a load of the title memory would replace a resolve, a draw or a host write.
bool HasHostContent(const HostTexture& texture) {
  return texture.write_serial != 0 || texture.resolve_source != nullptr;
}

// The title can free a header and its texels without a call.
bool IsTitleHeaderLive(const kernel::GuestMemory& memory, const HostTexture& header, u32 levels,
                       const std::array<u32, 6>& layout) {
  const auto title_header = memory.Load<kernel::xd3d::TextureHeader>(header.title_address);
  return !header.released && title_header &&
         GetTexelLayout(ReadFetch(*title_header), levels) == layout;
}

void WarnOfNoLinearCopy(u32 address, u32 title_format, const char* reason) {
  REXGPU_WARN_FIRST(8,
                    "The texture 0x{:08X} of format {:08X} has the gamma sign mode and no linear "
                    "copy because {}, and a fast texture fetch reads it without the gamma curve",
                    address, title_format, reason);
}

// RecreateWithContents copies one level of a 2D texture.
bool CanAddSignedView(const HostTexture& texture) {
  return texture.info.dimension == TextureDimension::k2D && texture.info.levels <= 1 &&
         texture.info.depth <= 1;
}

// Where the title stores the levels of a texture.
struct TitleMemoryLayout {
  rex::xenos::GuestTextureLayout levels{};
  u32 base_address = 0;  // 0 for none
  u32 mip_address = 0;   // 0 for none
};

TitleMemoryLayout GetTitleMemoryLayout(const HostTexture& texture) {
  auto fetch = std::bit_cast<xenos::TextureFetch>(texture.fetch);
  // Level 0 is left out for any other filter with a first level above 0.
  fetch.mip_filter = xenos::TextureFilter::kBaseMap;
  u32 base_page = 0;
  u32 mip_page = 0;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &base_page,
                                               &mip_page, nullptr, nullptr, false);
  const u32 title_base_page = fetch.base_address;
  const u32 title_mip_page = mip_page == base_page ? title_base_page : u32{fetch.mip_address};
  const HostTextureInfo& info = texture.info;
  return {
      .levels = rex::xenos::GetGuestTextureLayout(
          fetch.dimension, fetch.pitch, texture.title_width, texture.title_height,
          IsVolume(info) ? info.depth : GetLayerCount(info), fetch.stacked != 0, fetch.tiled != 0,
          fetch.format, fetch.packed_mips != 0, base_page != 0, info.levels - 1),
      .base_address = base_page != 0 ? title_base_page << 12 : 0,
      .mip_address = mip_page != 0 ? title_mip_page << 12 : 0};
}

// Hashes words at fixed places in all levels. 0 when the title cannot read one of them.
u64 GetTitleMemoryHash(const kernel::GuestMemory& memory, const HostTexture& texture) {
  constexpr u32 kWordBytes = sizeof(u32);
  constexpr u32 kPlaceFactor = 0x9E3779B1;
  const TitleMemoryLayout layout = GetTitleMemoryLayout(texture);
  const u32 base_words = layout.levels.base.level_data_extent_bytes / kWordBytes;
  const u32 word_count = base_words + layout.levels.mips_total_extent_bytes / kWordBytes;
  if (word_count == 0) {
    return 0;
  }
  std::array<u32, 64> words{};
  const u32 part_size = std::max(word_count / static_cast<u32>(words.size()), 1u);
  for (u32 i = 0; i < words.size(); ++i) {
    // The place changes from part to part, to prevent words from only one column of the texture.
    const u32 part = static_cast<u32>(u64{word_count} * i / words.size());
    const u32 word = part + (i * kPlaceFactor) % part_size;
    const u32 address = word < base_words ? layout.base_address + word * kWordBytes
                                          : layout.mip_address + (word - base_words) * kWordBytes;
    const auto value = memory.Load<u32>(address);
    if (!value) {
      return 0;
    }
    words[i] = *value;
  }
  return XXH3_64bits(words.data(), sizeof(words));
}

// One layer of a level in the memory of the title.
struct TitleLevel {
  u32 level = 0;
  u32 layer = 0;
  u32 columns = 0;
  u32 rows = 0;
  u32 slices = 0;
  u32 texel_bytes = 0;
  xenos::Endian endian = xenos::Endian::kNone;
  xenos::Endian row_endian = xenos::Endian::kNone;  // the swap that CopyTexelRows leaves
  TexelLayout layout;
  std::span<const std::byte> memory;
};

// Visits the levels from `first` to the one before `end` until the visitor returns false. True when
// it visited all of them.
template <typename Visitor>
bool VisitTitleLevels(const kernel::GuestMemory& memory, const HostTexture& texture, u32 first,
                      u32 end, const Visitor& visitor) {
  const auto fetch = std::bit_cast<xenos::TextureFetch>(texture.fetch);
  const TextureBlockInfo blocks = GetBlockInfo(texture.title_format);
  const HostTextureInfo& info = texture.info;
  const bool volume = IsVolume(info);
  const u32 layers = GetLayerCount(info);
  const TitleMemoryLayout title = GetTitleMemoryLayout(texture);
  const rex::xenos::GuestTextureLayout& layout = title.levels;
  for (u32 level = first; level < std::min(end, info.levels); ++level) {
    const u32 stored = std::min(level, layout.packed_level);
    const auto& source = level == 0 ? layout.base : layout.mips[stored];
    const u32 start = level == 0 ? title.base_address : title.mip_address;
    if (start == 0 || source.row_pitch_bytes == 0) {
      continue;
    }
    const u32 address = start + (level == 0 ? 0 : layout.mip_offsets_bytes[stored]);
    TitleLevel visited{
        .level = level,
        .columns = (GetLevelSize(info.width, level) + blocks.width - 1) / blocks.width,
        .rows = (GetLevelSize(info.height, level) + blocks.height - 1) / blocks.height,
        .slices = volume ? GetLevelSize(info.depth, level) : 1,
        .texel_bytes = blocks.bytes,
        .endian = fetch.endianness,
        .row_endian = SwapsAcrossTexels(blocks.bytes, fetch.endianness) ? xenos::Endian::kNone
                                                                        : fetch.endianness,
        .layout = {.row_pitch = source.row_pitch_bytes,
                   .slice_rows = source.z_layer_stride_block_rows,
                   .tiled = fetch.tiled != 0,
                   .volume = volume},
        .memory = {}};
    if (level >= layout.packed_level) {
      rex::xenos::GetPackedMipOffset(info.width, info.height, volume ? info.depth : 1, fetch.format,
                                     level, visited.layout.packed_x, visited.layout.packed_y,
                                     visited.layout.packed_z);
    }
    for (u32 layer = 0; layer < layers; ++layer) {
      const auto span = memory.GetReadOnlySpan(
          address + layer * source.array_layer_stride_bytes,
          rex::AlignUp(source.array_layer_data_extent_bytes, static_cast<u32>(sizeof(u32))));
      if (!span) {
        REXGPU_WARN_FIRST(8, "The memory of a texture at {:08X} is not readable", address);
        continue;
      }
      visited.layer = layer;
      visited.memory = *span;
      if (!visitor(visited)) {
        return false;
      }
    }
  }
  return true;
}

// Reads the levels from `first` to the one before `end`. True when it uploaded every one of them.
bool LoadTitleTexture(CommandList& list, FrameRing& frames, const kernel::GuestMemory& memory,
                      HostTexture& texture, u32 first, u32 end,
                      std::atomic<u64>& texture_generation) {
  if (IsDepth(texture.info.format)) {
    REXGPU_WARN_FIRST(1, "Reading a depth texture from memory is not supported");
    return false;
  }
  if (!CanUploadTitleData(texture.title_format, texture.format)) {
    REXGPU_WARN_FIRST(4, "Reading texture format {} from memory is not supported",
                      static_cast<u32>(GetTitleFormat(texture.title_format)));
    return false;
  }
  SetLinearContent(texture, false, texture_generation);
  std::vector<u8> linear;
  u32 uploaded = 0;
  std::ignore = VisitTitleLevels(memory, texture, first, end, [&](const TitleLevel& source) {
    CopyTexels(source.memory, source.layout, source.columns, source.rows, source.slices,
               source.texel_bytes, source.endian, linear);
    const u32 row_pitch = source.columns * source.texel_bytes;
    uploaded += UploadSubresource(list, frames, texture, source.level, source.layer, linear.data(),
                                  row_pitch, row_pitch * source.rows, source.row_endian,
                                  TexelSource::kTitle)
                    ? 1
                    : 0;
    return true;
  });
  if (!texture.content_undefined) {
    list.Transition(texture, kStateShaderRead);
  }
  const u32 last = std::min(end, texture.info.levels);
  return first >= last || uploaded == (last - first) * GetLayerCount(texture.info);
}

// Reads the levels of a load into its own memory. False when it was canceled.
template <typename IsCanceled>
bool ReadTitleLevels(const kernel::GuestMemory& memory, TitleLoad& load,
                     const IsCanceled& is_canceled) {
  if (is_canceled()) {
    return false;
  }
  const HostTexture& texture = load.texture;
  const u32 host_bytes = nri::nriGetFormatProps(texture.format)->stride;
  std::vector<u8> batch;
  return VisitTitleLevels(
      memory, texture, texture.first_level, texture.info.levels, [&](const TitleLevel& source) {
        TexelRowConverter converter(texture, source.columns, source.row_endian,
                                    TexelSource::kTitle);
        const u32 title_pitch = source.columns * source.texel_bytes;
        const u32 row_pitch = source.columns * host_bytes;
        TitleLoad::Level& level = load.levels.emplace_back(TitleLoad::Level{
            .level = source.level,
            .layer = source.layer,
            .row_pitch = row_pitch,
            .slice_pitch = row_pitch * source.rows,
            .texels = std::vector<u8>(size_t{row_pitch} * source.rows * source.slices)});
        u8* output = level.texels.data();
        for (u32 z = 0; z < source.slices; ++z) {
          for (u32 first = 0; first < source.rows; first += xenos::kTextureTileWidthHeight) {
            if (is_canceled()) {
              return false;
            }
            const u32 rows = std::min(source.rows - first, xenos::kTextureTileWidthHeight);
            if (converter.IsCopy()) {
              CopyTexelRows(source.memory, source.layout, source.columns, first, rows, z,
                            source.texel_bytes, source.endian, output);
              output += size_t{rows} * row_pitch;
              continue;
            }
            batch.assign(size_t{rows} * title_pitch, 0);
            CopyTexelRows(source.memory, source.layout, source.columns, first, rows, z,
                          source.texel_bytes, source.endian, batch.data());
            for (u32 row = 0; row < rows; ++row, output += row_pitch) {
              converter.Convert(batch.data() + size_t{row} * title_pitch, output);
            }
          }
        }
        return true;
      });
}

// Uploads the levels of a load and frees their memory. True when it uploaded every level of the
// texture from its first one.
bool UploadLoadedLevels(CommandList& list, FrameRing& frames, HostTexture& texture,
                        TitleLoad& load) {
  u32 uploaded = 0;
  for (TitleLoad::Level& level : load.levels) {
    uploaded += UploadSubresource(list, frames, texture, level.level, level.layer,
                                  level.texels.data(), level.row_pitch, level.slice_pitch,
                                  xenos::Endian::kNone, TexelSource::kConverted)
                    ? 1
                    : 0;
    level.texels = std::vector<u8>();
  }
  if (!texture.content_undefined) {
    list.Transition(texture, kStateShaderRead);
  }
  const u32 first = std::min(texture.first_level, texture.info.levels);
  return uploaded == (texture.info.levels - first) * GetLayerCount(texture.info);
}

// None for an address without the header of a texture.
std::optional<xenos::TextureFetch> LoadTitleFetch(const kernel::GuestMemory& memory, u32 address) {
  const auto header = memory.Load<kernel::xd3d::TextureHeader>(address);
  if (!header || (header->resource.common & kResourceTypeMask) != kTypeTexture) {
    return std::nullopt;
  }
  return ReadFetch(*header);
}

void SetTitleHeader(HostTexture& texture, u32 address, const xenos::TextureFetch& fetch,
                    const HostTextureInfo& info, u32 title_format, bool bgra) {
  texture.info = info;
  texture.format = GetNRIFormat(info.format);
  texture.title_address = address;
  texture.title_width = info.width;
  texture.title_height = info.height;
  texture.title_format = title_format;
  texture.bgra = bgra;
  texture.volume = IsVolume(info);
  texture.from_title_header = true;
  texture.fetch = std::bit_cast<std::array<u32, 6>>(fetch);
  texture.first_level = GetFirstLevel(fetch);
}

template <typename Render>
u32 GetLockAddress(Render& render, HostTexture& texture, u32 level, u32 layer, u32 flags,
                   LevelLayout& layout) {
  if (level >= std::max(texture.info.levels, 1u) || layer >= GetLayerCount(texture.info)) {
    return 0;
  }
  // The memory has the texels that the title wrote, and none that the host wrote.
  if (texture.resolve_source != nullptr ||
      (!texture.content_undefined && (!texture.cpu_written || texture.locked_address == 0))) {
    REXGPU_WARN_FIRST(1,
                      "The lock of a {}x{} texture of format {:08X} does not return the content of "
                      "a resolve, a draw or a file",
                      texture.title_width, texture.title_height, texture.title_format);
  }
  if (texture.locked_address == 0) {
    const u32 size = GetLockSize(texture);
    texture.locked_address = render.AllocateGuestMemory(size, kLockAlignment);
    if (texture.locked_address == 0) {
      return 0;
    }
    std::memset(
        render.owner.GetMemory().GetView().template TranslateVirtual<u8*>(texture.locked_address),
        0, size);
  }
  ++texture.lock_count;
  texture.locked_for_write |= (flags & kLockReadOnly) == 0;
  layout = GetLevelLayout(texture, level, layer);
  return texture.locked_address + layout.offset;
}

// The offset from the start of a level, by the formula of the title library. For a block format,
// the pitch is that of a row of blocks, `top` counts these rows and `left` counts texels.
u32 GetLockOffset(u32 title_format, const LevelLayout& layout, u32 left, u32 top, u32 front) {
  const TextureBlockInfo blocks = GetBlockInfo(title_format);
  const u32 texel_bits = blocks.bytes * 8 / (blocks.width * blocks.height);
  return front * layout.slice_pitch + top * layout.row_pitch + ((left * texel_bits) >> 3);
}

// None for an address without the header of a render target.
std::optional<std::array<u32, 4>> LoadTitleSurface(const kernel::GuestMemory& memory, u32 address) {
  const auto header = memory.Load<kernel::xd3d::SurfaceHeader>(address);
  if (!header ||
      (header->resource.common & (kResourceTypeMask | kLevelSurfaceFlag)) != kTypeSurface) {
    return std::nullopt;
  }
  return std::array<u32, 4>{header->surface_info, header->depth_info, header->size_bits,
                            header->format};
}

void FillSurfaceHeader(kernel::xd3d::SurfaceHeader& header, u32 width, u32 height, u32 format) {
  header.size_bits = ((width - 1) << kSizeWidthShift) | ((height - 1) << kSizeHeightShift);
  header.format = format;
}

// True for the title formats that take two EDRAM tiles where the others take one.
bool Has64BitSamples(u32 title_format) {
  const xenos::TextureFormat format = GetTitleFormat(title_format);
  return format == xenos::TextureFormat::k_16_16_16_16_EDRAM ||
         format == xenos::TextureFormat::k_16_16_16_16_FLOAT ||
         format == xenos::TextureFormat::k_32_32_FLOAT;
}

u32 GetSampleCount(u32 multisample) {
  return multisample == 0 ? 1u : multisample == 1 ? 2u : 4u;
}

// True when the pixels of the source are the samples of the target.
bool HasPixelsAsSamples(const HostTexture& source, const HostTexture& target) {
  const u32 columns = target.title_sample_count >= 4 ? 2 : 1;
  const u32 rows = target.title_sample_count >= 2 ? 2 : 1;
  return source.title_sample_count == 1 && target.title_sample_count > 1 &&
         source.title_width == target.title_width * columns &&
         source.title_height == target.title_height * rows;
}

// True when a surface can start with the pixels of the source. Depth surfaces share their pixels
// only for a header of the title, and only between equal host textures.
bool HasSamePixels(const HostTexture& source, const HostTexture& target) {
  if (IsDepth(source.info.format) && IsDepth(target.info.format)) {
    return (source.title_surface || target.title_surface) &&
           GetTitleFormat(source.title_format) == GetTitleFormat(target.title_format) &&
           source.title_width == target.title_width && source.title_height == target.title_height &&
           source.title_sample_count == target.title_sample_count &&
           source.info.width == target.info.width && source.info.height == target.info.height &&
           source.info.sample_count == target.info.sample_count;
  }
  return !IsDepth(source.info.format) && !IsDepth(target.info.format) &&
         ((source.title_width == target.title_width &&
           source.title_height == target.title_height) ||
          HasPixelsAsSamples(source, target)) &&
         source.bgra == target.bgra &&
         rex::xenos::GetBaseFormat(GetTitleFormat(source.title_format)) ==
             rex::xenos::GetBaseFormat(GetTitleFormat(target.title_format)) &&
         IsGammaSurface(source) == IsGammaSurface(target);
}

bool HasSamePlace(const HostTexture& a, const HostTexture& b) {
  return a.edram_base == b.edram_base;
}

u32 SupportedSampleCount(u32 wanted, u32 mask) {
  u32 count = std::max(wanted, 1u);
  while (count > 1 && (mask & count) == 0) {
    count >>= 1;
  }
  return count;
}

}  // namespace

void SetViewFields(HostDevice& host, HostTexture& texture, u32 title_format,
                   std::atomic<u64>& texture_generation) {
  for (HostTexture* changed : {&texture, texture.first_slice.get()}) {
    if (changed == nullptr || ((changed->title_format ^ title_format) & kViewFields) == 0) {
      continue;
    }
    if (SampledView* other = FindOtherView(host, *changed, title_format)) {
      ExchangeView(*changed, *other);
      texture_generation.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

void SetLinearContent(HostTexture& texture, bool linear_content,
                      std::atomic<u64>& texture_generation) {
  if (texture.linear_content != linear_content) {
    texture.linear_content = linear_content;
    texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

bool HasTitleAddress(const HostTexture& texture, u32 address) {
  return AnyTitleHeader(
      texture, [address](const HostTexture& header) { return header.title_address == address; });
}

std::optional<u32> GetCurrentViewFormat(const HostTexture& texture,
                                        const xenos::TextureFetch& fetch) {
  const u32 format = TitleFormatOfFetch(fetch);
  const bool is_current = ((format ^ texture.title_format) & (kFormatMask | kViewFields)) == 0 &&
                          texture.first_slice == nullptr && !LacksSignedView(texture, format);
  return is_current ? std::optional(format) : std::nullopt;
}

TextureManager::Impl::Impl(TextureManager& owner)
    : owner(owner), textures(CreateTextureManagerData()) {}

HostTexture* TextureManager::Impl::CreateTexture(std::string_view name, const HostTextureInfo& info,
                                                 nri::Format format) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  auto texture = std::make_unique<HostTexture>();
  texture->info = info;
  texture->info.levels = std::max(info.levels, 1u);
  texture->info.sample_count = std::max(info.sample_count, 1u);
  texture->format = format;
  texture->title_width = info.title_width != 0 ? info.title_width : info.width;
  texture->title_height = info.title_height != 0 ? info.title_height : info.height;
  texture->scale_x = static_cast<f32>(info.width) / static_cast<f32>(texture->title_width);
  texture->scale_y = static_cast<f32>(info.height) / static_cast<f32>(texture->title_height);
  texture->volume = IsVolume(info);
  if (!CreateHostResources(render.host, *texture, std::string(name), render.texture_generation)) {
    DestroyHostResources(render.frames, *texture, render.texture_generation);
    return nullptr;
  }
  HostTexture* result = texture.get();
  textures->project_textures.push_back(std::move(texture));
  return result;
}

bool TextureManager::Impl::RemoveSharingHeader(HostTexture& header) const {
  if (header.shared == nullptr && header.sharing_headers.empty()) {
    return false;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  std::unique_ptr<HostTexture> holder = render.RemoveTexture(header.title_address);
  if (header.shared != nullptr) {
    std::erase(header.shared->sharing_headers, &header);
  } else {
    const HostTexture* next = header.sharing_headers.back();
    header.sharing_headers.pop_back();
    header.title_address = next->title_address;
    header.fetch = next->fetch;
    header.released = next->released;
    header.header_last_use = next->header_last_use;
    render.AddTexture(header.title_address, std::move(holder));
  }
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void TextureManager::Impl::Destroy(HostTexture& texture) {
  CancelLoad(texture.title_address);
  if (RemoveSharingHeader(texture)) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  if (texture.from_title_header) {
    const auto [first, last] = textures->textures_by_layout.equal_range(GetTexelLayout(texture));
    const auto found = std::ranges::find_if(
        first, last, [&texture](const auto& entry) { return entry.second == &texture; });
    if (found != last) {
      textures->textures_by_layout.erase(found);
    }
  }

  if (IsLevelSurface(texture)) {
    auto* header =
        render.owner.GetMemory().GetView().TranslateVirtual<kernel::xd3d::SurfaceHeader*>(
            texture.title_address);
    const u32 parent = header->surface_info;
    if (render.FindTexture(parent) != nullptr) {
      auto* resource =
          render.owner.GetMemory().GetView().TranslateVirtual<kernel::xd3d::ResourceHeader*>(
              parent);
      const u32 count = resource->reference_count;
      if (count != 0) {
        resource->reference_count = count - 1;
        if (count == 1) {
          render.QueueDestroy(parent);
        }
      }
    }
  }

  ReleaseSurface(texture);
  const bool pooled = texture.surface && texture.texture != nullptr && render.IsRunning();
  if (!pooled) {
    CopyPendingResolvesFrom(texture);
  }
  CancelPendingResolve(texture, render.texture_generation);

  const auto unview = [&texture](HostTexture& other) {
    for (HostTexture*& view : other.dimension_textures) {
      if (view == &texture) {
        view = nullptr;
      }
    }
  };
  for (const auto& [address, other] : render.textures) {
    unview(*other);
  }
  for (const auto& other : textures->project_textures) {
    unview(*other);
  }
  for (HostTexture*& view : texture.dimension_textures) {
    view = nullptr;
  }
  if (texture.locked_address != 0) {
    render.FreeGuestMemory(texture.locked_address);
    texture.locked_address = 0;
  }
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);

  std::unique_ptr<HostTexture> holder;
  if (render.FindTexture(texture.title_address) == &texture) {
    holder = render.RemoveTexture(texture.title_address);
  }
  if (holder == nullptr) {
    holder = ExtractTexture(textures->project_textures, texture);
  }
  if (holder == nullptr) {
    return;
  }
  if (pooled) {
    holder->title_address = 0;
    holder->resolve_exponent_scale = 1.0f;
    textures->pool.push_back({std::move(holder), 0});
    return;
  }
  textures->RemoveSurface(*holder);
  DestroyHostResources(render.frames, *holder, render.texture_generation);
}

void TextureManager::Impl::ReleaseSurface(HostTexture& surface) const {
  if (!surface.surface || IsLevelSurface(surface) || std::exchange(surface.released, true) ||
      surface.title_surface) {
    return;
  }
  owner.GetRenderDevice()
      .GetMemory()
      .GetView()
      .TranslateVirtual<kernel::xd3d::ResourceHeader*>(surface.title_address)
      ->reference_count = 0;
}

bool TextureManager::Impl::IsReleased(const HostTexture& surface) const {
  // The title can add a reference to a surface after it released the last one.
  return surface.released &&
         (surface.title_address == 0 ||
          owner.GetRenderDevice()
                  .GetMemory()
                  .GetView()
                  .TranslateVirtual<const kernel::xd3d::ResourceHeader*>(surface.title_address)
                  ->reference_count == 0);
}

HostTexture* TextureManager::Impl::FindReleasedSurface(const HostTexture& wanted) const {
  // At a base of the title, a surface takes what is at the base when it is used.
  const auto has_waiting_copy = [this](const HostTexture& surface) {
    return !surface.edram_base &&
           std::ranges::any_of(textures->surfaces, [&surface](const HostTexture* other) {
             return other->content_source == &surface && !other->released;
           });
  };
  HostTexture* result = nullptr;
  for (HostTexture* surface : textures->surfaces) {
    // A surface in the pool has no header, and the title owns the header of its own surface.
    if ((surface->title_surface || wanted.title_surface) && surface->title_address != 0) {
      continue;
    }
    if (surface->texture != nullptr && HasSamePlace(*surface, wanted) &&
        surface->title_width == wanted.title_width &&
        surface->title_height == wanted.title_height &&
        surface->title_format == wanted.title_format &&
        surface->info.format == wanted.info.format &&
        surface->info.sample_count == wanted.info.sample_count &&
        surface->scale_x == wanted.scale_x && surface->scale_y == wanted.scale_y &&
        (result == nullptr || surface->write_serial > result->write_serial) &&
        IsReleased(*surface) && !has_waiting_copy(*surface)) {
      result = surface;
    }
  }
  return result;
}

HostTexture* TextureManager::Impl::FindContentSource(const HostTexture& target) const {
  HostTexture* result = nullptr;
  u64 newest = target.write_serial;
  for (HostTexture* surface : textures->surfaces) {
    if (surface != &target && surface->texture != nullptr && !surface->content_undefined &&
        surface->write_serial > newest && HasSamePlace(*surface, target) &&
        HasSamePixels(*surface, target) && (target.edram_base || IsReleased(*surface))) {
      result = surface;
      newest = surface->write_serial;
    }
  }
  return result;
}

void TextureManager::Impl::ShareTitleContent(u32 address) const {
  if (textures->title_surface_count == 0) {
    return;
  }
  HostTexture* const target = address != 0 ? owner.GetHostTexture(address) : nullptr;
  if (target == nullptr || !target->edram_base || target->takes_content) {
    return;
  }
  const HostTexture* const source = FindContentSource(*target);
  if (source != nullptr && (source->title_surface || target->title_surface)) {
    target->takes_content = true;
    owner.GetRenderDevice().GetImpl().texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

void TextureManager::Impl::CancelSurfaceDestroy(u32 address) const {
  if (textures->title_surface_count == 0) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  HostTexture* const surface = address != 0 ? render.FindTexture(address) : nullptr;
  if (surface != nullptr && surface->title_surface && std::exchange(surface->released, false)) {
    render.CancelDestroy(address);
  }
}

void TextureManager::Impl::CopyPendingResolvesFrom(HostTexture& source) {
  const std::vector<HostTexture*> destinations = source.resolve_destinations;
  for (HostTexture* destination : destinations) {
    CopyPendingResolve(*destination);
  }
}

bool TextureManager::Impl::CanExchangeImages(const HostTexture& first, const HostTexture& second) {
  // The views of a surface have no signed or sRGB format, and those of a texture can have one.
  const auto has_same_view_format = [](const HostTexture& texture) {
    return GetSampledFormat(texture.title_format, texture.format) == texture.format &&
           GetLinearFormat(texture.title_format, texture.format) == texture.format;
  };
  const auto is_plain = [&has_same_view_format](const HostTexture& texture) {
    return texture.texture != nullptr && texture.attachment != nullptr &&
           texture.info.dimension == TextureDimension::k2D && texture.info.levels == 1 &&
           texture.linear_copy == nullptr && (!texture.surface || has_same_view_format(texture));
  };
  return is_plain(first) && is_plain(second) && first.format == second.format &&
         first.info.format == second.info.format && first.info.width == second.info.width &&
         first.info.height == second.info.height &&
         first.info.sample_count == second.info.sample_count && first.bgra == second.bgra;
}

void TextureManager::Impl::ExchangeImages(HostTexture& first, HostTexture& second) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (CommandList* list = render.GetCommandList()) {
    list->UnbindTarget(first.texture.get());
    list->UnbindTarget(second.texture.get());
  }
  // Each view stays with its host texture, for the next exchange.
  for (HostTexture* texture : {&first, &second}) {
    SampledView current;
    ExchangeView(*texture, current);
    texture->title_format = current.title_format;
    texture->other_views.push_back(std::move(current));
  }
  std::swap(first.texture, second.texture);
  std::swap(first.attachment, second.attachment);
  std::swap(first.other_views, second.other_views);
  std::swap(first.state, second.state);
  std::swap(first.content_undefined, second.content_undefined);
  for (HostTexture* texture : {&first, &second}) {
    if (SampledView* view = GetCachedView(render.host, *texture, texture->title_format)) {
      ExchangeView(*texture, *view);
      texture->other_views.erase(texture->other_views.begin() +
                                 (view - texture->other_views.data()));
    }
  }
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
}

void TextureManager::Impl::DestroyReleasedSurface(HostTexture& surface) {
  auto& render = owner.GetRenderDevice().GetImpl();
  // A surface of the title can have passed its picture on to this one.
  for (HostTexture* other : std::vector(textures->surfaces)) {
    if (other->title_surface && other->takes_content && !other->released &&
        FindContentSource(*other) == &surface) {
      CopyStartContent(*other);
    }
  }
  CopyPendingResolvesFrom(surface);
  textures->RemoveSurface(surface);
  DestroyHostResources(render.frames, surface, render.texture_generation);
}

void TextureManager::Impl::Unlock(HostTexture& texture, u32 base_address, u32 mips) {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (IsLevelSurface(texture)) {
    const auto* header =
        render.owner.GetMemory().GetView().TranslateVirtual<const kernel::xd3d::SurfaceHeader*>(
            texture.title_address);
    if (HostTexture* parent = render.FindTexture(header->surface_info)) {
      Unlock(*parent, base_address, mips);
    } else {
      ReloadSharedTextures(header->surface_info);
    }
    return;
  }
  if (!texture.from_title_header) {
    const bool write = texture.locked_for_write;
    bool last_unlock = false;
    if (texture.lock_count > 0) {
      --texture.lock_count;
      texture.locked_for_write = write && texture.lock_count != 0;
      last_unlock = texture.lock_count == 0;
    }
    if (write) {
      UploadLockedTexels(texture);
    } else if (last_unlock && !texture.linear_copy_refused && !texture.content_undefined &&
               LacksLinearCopy(texture)) {
      // The next draw creates the linear copy that a lock prevented.
      render.texture_generation.fetch_add(1, std::memory_order_relaxed);
    }
    return;
  }
  if (render.GetCommandList() == nullptr) {
    return;
  }
  const auto* header =
      render.owner.GetMemory().GetView().TranslateVirtual<const kernel::xd3d::TextureHeader*>(
          texture.title_address);
  if (ChangeTitleHeader(texture, ReadFetch(*header))) {
    LoadTitleMemory(GetSharedTexture(texture));
  } else {
    ReloadSharedTextures(texture.title_address);
  }
}

void TextureManager::Impl::UploadLockedTexels(HostTexture& texture) {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (texture.locked_address == 0 || render.GetCommandList() == nullptr) {
    return;
  }
  CopyPendingResolvesFrom(texture);
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return;
  }
  if (IsDepth(texture.info.format) || !CanUploadTitleData(texture.title_format, texture.format)) {
    REXGPU_WARN_FIRST(4, "Writing a locked texture of format {:08X} is not supported",
                      texture.title_format);
    return;
  }
  CancelPendingResolve(texture, render.texture_generation);
  ResetOptionsForCPUWrite(render.host, render.frames, texture, render.texture_generation);
  if (texture.texture == nullptr) {
    return;
  }
  if (LacksLinearCopy(texture)) {
    std::ignore = CreateLinearCopy(texture);
  }
  const kernel::MemoryView view = render.owner.GetMemory().GetView();
  const u8* memory = view.TranslateVirtual<const u8*>(texture.locked_address);
  const xenos::Endian endian = GetTitleEndian(texture.title_format);
  const TextureBlockInfo blocks = GetBlockInfo(texture.title_format);
  const bool tiled = IsTitleTiled(texture.title_format);
  const bool copies_texels = tiled || SwapsAcrossTexels(blocks.bytes, endian);
  const xenos::Endian copied_endian =
      SwapsAcrossTexels(blocks.bytes, endian) ? xenos::Endian::kNone : endian;
  const HostTextureInfo& info = texture.info;
  const bool volume = IsVolume(info);
  const u32 lock_size = GetLockSize(texture);
  std::vector<u8> texels;
  bool uploaded = true;
  REX_PROFILE_GPU_SCOPE(render.profile_zones, "Texture upload");
  for (u32 level = 0; level < texture.info.levels; ++level) {
    for (u32 layer = 0; layer < GetLayerCount(texture.info); ++layer) {
      const LevelLayout layout = GetLevelLayout(texture, level, layer);
      if (copies_texels) {
        const TexelLayout source{.row_pitch = layout.row_pitch,
                                 .slice_rows = layout.slice_pitch / layout.row_pitch,
                                 .tiled = tiled,
                                 .volume = volume,
                                 .packed_x = layout.packed_x,
                                 .packed_y = layout.packed_y,
                                 .packed_z = layout.packed_z};
        const u32 columns = (GetLevelSize(info.width, level) + blocks.width - 1) / blocks.width;
        const u32 rows = (GetLevelSize(info.height, level) + blocks.height - 1) / blocks.height;
        const u32 slices = volume ? GetLevelSize(info.depth, level) : 1;
        CopyTexels(
            std::as_bytes(std::span(memory + layout.tile_offset, lock_size - layout.tile_offset)),
            source, columns, rows, slices, blocks.bytes, endian, texels);
        uploaded &= UploadSubresource(*list, render.frames, texture, level, layer, texels.data(),
                                      columns * blocks.bytes, columns * blocks.bytes * rows,
                                      copied_endian, TexelSource::kTitle);
        continue;
      }
      uploaded &=
          UploadSubresource(*list, render.frames, texture, level, layer, memory + layout.offset,
                            layout.row_pitch, layout.slice_pitch, endian, TexelSource::kTitle);
    }
  }
  list->Transition(texture, kStateShaderRead);
  if (uploaded) {
    texture.linear_copy_serial = texture.write_serial;
  }
  texture.linear_copy_refused = false;
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
}

void TextureManager::Impl::PrepareForCPUWrite(HostTexture& texture) {
  auto& render = owner.GetRenderDevice().GetImpl();
  CopyPendingResolvesFrom(texture);
  CancelPendingResolve(texture, render.texture_generation);
  ResetOptionsForCPUWrite(render.host, render.frames, texture, render.texture_generation);
}

HostTexture* TextureManager::Impl::GetSampleSource(HostTexture& texture,
                                                   std::optional<u32> title_format) {
  HostTexture* source = texture.resolve_source;
  if (source == nullptr) {
    return &texture;
  }
  const u32 sampled_format = title_format.value_or(texture.title_format);
  const bool has_equal_swizzle_fields =
      ((source->title_format ^ sampled_format) & kSwizzleFields) == 0 &&
      (sampled_format & kSwizzleFields) != 0 && source->bgra == texture.bgra;
  const auto get_swizzle = [](const HostTexture& used, u32 format) {
    const nri::ComponentMapping mapping = GetSwizzle(format, used.info.format, used.bgra);
    return std::array{mapping.r, mapping.g, mapping.b, mapping.a};
  };
  // With one host sample in the source, a resolve has no selection of samples.
  const bool same =
      source->texture != nullptr && source->slot != 0 && !source->content_undefined &&
      texture.resolve_level == 0 && texture.resolve_layer == 0 && texture.info.levels == 1 &&
      texture.info.dimension == TextureDimension::k2D &&
      source->info.dimension == TextureDimension::k2D && source->info.levels == 1 &&
      source->info.width == texture.info.width && source->info.height == texture.info.height &&
      source->info.sample_count == 1 && source->title_width == texture.title_width &&
      source->title_height == texture.title_height && source->info.format == texture.info.format &&
      GetSampledFormat(sampled_format, texture.format) == texture.format &&
      GetLinearFormat(sampled_format, texture.format) == texture.format &&
      texture.resolve_exponent_scale == 1.0f && !texture.resolve_swaps_red_blue &&
      !ClampsResolvedColor(*source, texture) &&
      texture.linear_content == HasLinearValues(*source) &&
      (has_equal_swizzle_fields ||
       get_swizzle(*source, source->title_format) == get_swizzle(texture, sampled_format));
  if (same) {
    return source;
  }
  CopyPendingResolve(texture);
  return &texture;
}

bool TextureManager::Impl::CreateLinearCopy(HostTexture& texture) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  nri::TextureDesc desc = GetNRI().GetTextureDesc(*texture.texture);
  desc.format = kLinearCopyFormat;
  desc.usage = nri::TextureUsageBits::SHADER_RESOURCE;
  texture.linear_copy = render.host.CreateTexture(desc, "linear texture copy");
  if (texture.linear_copy == nullptr) {
    return false;
  }
  texture.linear_copy_serial = kNoWriteSerial;

  const bool is_array = texture.info.dimension == TextureDimension::k2DArray;
  const auto add_view = [&](u32 format, NRIPtr<nri::Descriptor>& view, u32& slot) {
    if (view != nullptr || !TakesLinearCopy(texture, format)) {
      return;
    }
    view = CreateLinearCopyView(render.host, texture, format);
    if (view != nullptr) {
      slot = render.host.AllocateTextureSlot(*view, is_array);
    }
  };
  add_view(texture.title_format, texture.linear_view, texture.linear_slot);
  for (SampledView& other : texture.other_views) {
    add_view(other.title_format, other.linear_view, other.linear_slot);
  }
  return true;
}

void TextureManager::Impl::EnsureLinearCopy(HostTexture& texture, u32 title_format,
                                            u32 title_address, bool is_slice) {
  if (texture.linear_copy != nullptr || texture.linear_copy_refused) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  if (texture.texture == nullptr || texture.content_undefined || texture.lock_count > 0 ||
      render.GetCommandList() == nullptr) {
    return;
  }
  const auto refuse = [&](const char* reason) {
    texture.linear_copy_refused = true;
    WarnOfNoLinearCopy(title_address, title_format, reason);
  };
  if (is_slice) {
    refuse("it is the first slice of a volume");
    return;
  }
  // An unlock replaces every texel of a texture of a Direct3D function.
  const bool host_written =
      texture.from_title_header
          ? HasHostContent(texture)
          : texture.resolve_source != nullptr || texture.linear_copy_serial != texture.write_serial;
  if (texture.surface || texture.info.sample_count > 1 || host_written || texture.scale_x != 1.0f ||
      texture.scale_y != 1.0f) {
    refuse("it holds a resolve, a draw or a host write");
    return;
  }
  const auto is_live = [&](const HostTexture& header) {
    return IsTitleHeaderLive(render.owner.GetMemory(), header, texture.info.levels,
                             GetTexelLayout(texture));
  };
  if (texture.from_title_header ? !AnyTitleHeader(texture, is_live)
                                : texture.locked_address == 0 || !texture.cpu_written) {
    refuse("the title memory has no texels of it");
    return;
  }

  if (!CreateLinearCopy(texture)) {
    refuse("the copy cannot be created");
    return;
  }
  if (texture.from_title_header) {
    bool complete = false;
    std::ignore = LoadTitleLevels(texture, texture.first_level, texture.info.levels, &complete);
    if (complete) {
      texture.linear_copy_serial = texture.write_serial;
    }
  } else {
    UploadLockedTexels(texture);
  }
  if (texture.linear_copy == nullptr || texture.linear_copy_serial != texture.write_serial) {
    refuse("its texels cannot be read again");
  }
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
}

u32 TextureManager::Impl::GetTextureSlot(HostTexture& texture, TextureDimension dimension,
                                         bool linear, std::optional<u32> title_format,
                                         HostTexture** sampled) {
  HostTexture* used = &texture;
  if (HostTexture* other =
          texture.dimension_textures[static_cast<size_t>(dimension) % kViewCount]) {
    used = other;
  }
  if (used != &texture && used != texture.first_slice.get()) {
    title_format.reset();
  }
  const bool is_slice = used == texture.first_slice.get();
  used = GetSampleSource(*used, title_format);
  // The format of a fast fetch that requires a linear copy.
  std::optional<u32> gamma_format;
  if (linear && !used->linear_content) {
    const u32 sampled_format =
        title_format ? (used->title_format & ~kViewFields) | (*title_format & kViewFields)
                     : used->title_format;
    if (TakesLinearCopy(*used, sampled_format)) {
      gamma_format = sampled_format;
      EnsureLinearCopy(*used, sampled_format,
                       is_slice ? texture.title_address : used->title_address, is_slice);
    }
  }
  PrepareForSampling(*used);
  if (sampled != nullptr) {
    *sampled = used;
  }
  if (used->slot != 0 &&
      (used->info.dimension == dimension || (dimension == TextureDimension::k3D &&
                                             used->info.dimension == TextureDimension::k2DArray))) {
    u32 slot = used->slot;
    u32 linear_slot = used->linear_slot;
    if (title_format && !used->surface &&
        ((*title_format ^ used->title_format) & kViewFields) != 0) {
      if (const SampledView* other =
              FindOtherView(owner.GetRenderDevice().GetImpl().host, *used, *title_format)) {
        slot = other->slot;
        linear_slot = other->linear_slot;
      }
    }
    const bool outdated =
        used->linear_copy != nullptr && used->linear_copy_serial != used->write_serial;
    if (outdated) {
      linear_slot = 0;
    }
    if (gamma_format && linear_slot == 0 && !used->linear_copy_refused &&
        !used->content_undefined) {
      const char* const reason = !outdated ? "no linear copy"
                                 : used->linear_copy_serial == kNoWriteSerial
                                     ? "a linear copy without all of its texels"
                                     : "a write of the renderer after its linear copy";
      REXGPU_WARN_FIRST(2,
                        "The texture 0x{:08X} of format {:08X} has the gamma sign mode and {}, and "
                        "a fast texture fetch reads it without the gamma curve",
                        used->title_address, *gamma_format, reason);
    }
    return linear && linear_slot != 0 && !used->linear_content ? linear_slot : slot;
  }
  switch (dimension) {
    case TextureDimension::k2D:
      return kNull2DSlot;
    case TextureDimension::k3D:
      return kNull3DSlot;
    case TextureDimension::kCube:
      return kNullCubeSlot;
    case TextureDimension::k2DArray:
      return kNullArraySlot;
  }
  return 0;
}

u32 TextureManager::Impl::GetStoredSlot(HostTexture& texture) const {
  if (texture.surface && !HasSwizzle(texture)) {
    return texture.slot;
  }
  const SampledView* view = GetCachedView(owner.GetRenderDevice().GetImpl().host, texture, 0);
  return view != nullptr && view->slot != 0 ? view->slot : texture.slot;
}

u32 TextureManager::Impl::GetPassTextureSlot(HostTexture& texture, TextureDimension dimension,
                                             HostTexture** sampled) {
  const u32 slot = GetTextureSlot(texture, dimension, false, std::nullopt, sampled);
  return texture.surface && slot == texture.slot && !IsDepth(texture.info.format)
             ? GetStoredSlot(texture)
             : slot;
}

u32 TextureManager::Impl::GetSamplerSlot(const SamplerState& sampler) const {
  const auto pair_words = [](u32 low, u32 high) { return u64{low} | (u64{high} << 32); };
  const std::array<u64, 3> state{
      u64{static_cast<u8>(sampler.clamp_x)} | (u64{static_cast<u8>(sampler.clamp_y)} << 8) |
          (u64{static_cast<u8>(sampler.clamp_z)} << 16) |
          (u64{static_cast<u8>(sampler.mag_filter)} << 24) |
          (u64{static_cast<u8>(sampler.min_filter)} << 32) |
          (u64{static_cast<u8>(sampler.mip_filter)} << 40) |
          (u64{static_cast<u8>(sampler.border_color)} << 48) |
          (u64{sampler.force_border_alpha} << 56),
      pair_words(sampler.max_anisotropy, std::bit_cast<u32>(sampler.lod_bias)),
      pair_words(std::bit_cast<u32>(sampler.min_lod), std::bit_cast<u32>(sampler.max_lod))};
  constexpr u64 kMix = 0x9E3779B97F4A7C15;
  const u64 mixed = (((state[0] * kMix) ^ state[1]) * kMix ^ state[2]) * kMix;
  RecentSampler& recent = textures->recent_samplers[mixed >> (64 - kRecentSamplerBits)];
  if (recent.key == state) {
    return recent.slot;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  const auto address_mode = [](xenos::ClampMode mode) {
    switch (mode) {
      case xenos::ClampMode::kRepeat:
        return nri::AddressMode::REPEAT;
      case xenos::ClampMode::kMirroredRepeat:
        return nri::AddressMode::MIRRORED_REPEAT;
      case xenos::ClampMode::kClampToEdge:
      case xenos::ClampMode::kClampToHalfway:
        return nri::AddressMode::CLAMP_TO_EDGE;
      case xenos::ClampMode::kMirrorClampToEdge:
      case xenos::ClampMode::kMirrorClampToHalfway:
        return nri::AddressMode::MIRROR_CLAMP_TO_EDGE;
      default:
        return nri::AddressMode::CLAMP_TO_BORDER;
    }
  };
  const auto filter = [](xenos::TextureFilter value) {
    return value == xenos::TextureFilter::kPoint ? nri::Filter::NEAREST : nri::Filter::LINEAR;
  };

  nri::SamplerDesc desc{};
  desc.addressModes = {address_mode(sampler.clamp_x), address_mode(sampler.clamp_y),
                       address_mode(sampler.clamp_z)};
  const bool base_map = sampler.mip_filter == xenos::TextureFilter::kBaseMap;
  desc.filters.min = filter(sampler.min_filter);
  desc.filters.mag = filter(sampler.mag_filter);
  desc.filters.mip = base_map ? nri::Filter::NEAREST : filter(sampler.mip_filter);
  const bool linear =
      desc.filters.min == nri::Filter::LINEAR && desc.filters.mag == nri::Filter::LINEAR;
  desc.anisotropy = static_cast<u8>(
      linear ? std::clamp(sampler.max_anisotropy, 1u, render.host.GetMaxAnisotropy()) : 1u);
  const bool anisotropic = desc.anisotropy > 1;
  if (anisotropic && !render.host.HasAnisotropicPointMip()) {
    desc.filters.mip = nri::Filter::LINEAR;
  }
  desc.mipBias = sampler.lod_bias;
  desc.mipMin = sampler.min_lod;
  desc.mipMax = base_map ? sampler.min_lod + (anisotropic ? 0.0f : 0.25f) : sampler.max_lod;
  const bool border = desc.addressModes.u == nri::AddressMode::CLAMP_TO_BORDER ||
                      desc.addressModes.v == nri::AddressMode::CLAMP_TO_BORDER ||
                      desc.addressModes.w == nri::AddressMode::CLAMP_TO_BORDER;
  const u32 border_index = border ? static_cast<u32>(sampler.border_color) & 3 : 0;
  if (border) {
    const std::array<u32, 4>& color = rex::gpu::fetch::kBorderColors8[border_index];
    desc.borderColor.f = {static_cast<f32>(color[0]) / 255.0f, static_cast<f32>(color[1]) / 255.0f,
                          static_cast<f32>(color[2]) / 255.0f,
                          sampler.force_border_alpha ? 1.0f : static_cast<f32>(color[3]) / 255.0f};
  }

  const std::array<u32, 8> key_words{
      static_cast<u32>(desc.addressModes.u) | (static_cast<u32>(desc.addressModes.v) << 8) |
          (static_cast<u32>(desc.addressModes.w) << 16),
      static_cast<u32>(desc.filters.min) | (static_cast<u32>(desc.filters.mag) << 8) |
          (static_cast<u32>(desc.filters.mip) << 16),
      desc.anisotropy,
      std::bit_cast<u32>(desc.mipBias),
      std::bit_cast<u32>(desc.mipMin),
      std::bit_cast<u32>(desc.mipMax),
      border ? (sampler.force_border_alpha ? 2u : 1u) : 0u,
      border_index};
  const u64 key = XXH3_64bits(key_words.data(), sizeof(key_words));
  if (const auto found = textures->sampler_slots.find(key);
      found != textures->sampler_slots.end()) {
    recent = {state, found->second};
    return found->second;
  }
  NRIPtr<nri::Descriptor> object = render.host.CreateSampler(desc);
  const u32 slot = object != nullptr ? render.host.AllocateSamplerSlot(*object) : 0;
  if (slot == 0) {
    REXGPU_WARN_FIRST(4, "No sampler slot is left, the linear sampler is used");
    return kLinearSamplerSlot;
  }
  textures->samplers.push_back(std::move(object));
  textures->sampler_slots.emplace(key, slot);
  recent = {state, slot};
  return slot;
}

Attachment TextureManager::Impl::GetAttachment(HostTexture& texture, const HostTexture* source) {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (IsLevelSurface(texture)) {
    const auto* header =
        render.owner.GetMemory().GetView().TranslateVirtual<const kernel::xd3d::SurfaceHeader*>(
            texture.title_address);
    HostTexture* parent = render.FindTexture(header->surface_info);
    if (parent == nullptr || (header->depth_info >> kLevelShift) != 0) {
      REXGPU_WARN_FIRST(4, "Drawing to a texture level other than 0 is not supported");
      return {};
    }
    return GetAttachment(*parent, source);
  }

  if (!texture.scale_decided && !texture.surface && !texture.from_title_header) {
    texture.scale_decided = true;
    const HostTextureInfo& info = texture.info;
    if (IsScalableTexture(texture) && texture.scale_x == 1.0f && texture.scale_y == 1.0f) {
      const TitleSurfaceInfo surface{.is_texture = true,
                                     .address = texture.title_address,
                                     .width = texture.title_width,
                                     .height = texture.title_height,
                                     .format = GetTitleFormat(texture.title_format),
                                     .sample_count = 1,
                                     .host_format = info.format,
                                     .edram_base = std::nullopt,
                                     .exponent_bias = 0,
                                     .resolve_source = source};
      texture.scale_source_address = source != nullptr ? source->title_address : 0;
      render.owner.GetPresentManager().GetImpl().EnsureFrameSize();
      Vec2 scale = owner.GetSurfaceScale(surface);
      const HostFormat requested = owner.GetSurfaceFormat(surface);
      LimitScale(texture.title_width, texture.title_height, render.host.GetMaxTextureSize(),
                 scale.x, scale.y);
      const HostFormat format = GetAllowedTextureFormat(texture, requested, info.format, source);
      if (scale.x != 1.0f || scale.y != 1.0f || format != info.format) {
        RecreateHostResources(render.host, render.frames, texture, scale.x, scale.y, format,
                              info.sample_count, render.texture_generation);
      }
    }
  }

  return GetExistingAttachment(texture);
}

bool TextureManager::Impl::FollowSourceScale(HostTexture& destination,
                                             const HostTexture& source) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const HostTextureInfo& info = destination.info;
  const bool covers =
      !destination.surface && destination.title_address != 0 &&
      (info.dimension == TextureDimension::k2D || info.dimension == TextureDimension::k2DArray) &&
      GetLayerCount(info) == 1 && info.levels <= 1 && info.sample_count == 1 &&
      destination.attachment != nullptr && IsDepth(info.format) == IsDepth(source.info.format) &&
      source.title_width >= destination.title_width &&
      source.title_height >= destination.title_height;
  if (!covers) {
    return false;
  }
  destination.scale_decided = true;
  destination.follows_source = true;
  destination.cpu_written = false;
  f32 scale_x = source.scale_x;
  f32 scale_y = source.scale_y;
  LimitScale(destination.title_width, destination.title_height, render.host.GetMaxTextureSize(),
             scale_x, scale_y);
  const HostFormat base_format = GetDefaultHostFormat(destination);
  const HostFormat requested =
      owner.GetSurfaceFormat({.is_texture = true,
                              .address = destination.title_address,
                              .width = destination.title_width,
                              .height = destination.title_height,
                              .format = GetTitleFormat(destination.title_format),
                              .sample_count = 1,
                              .host_format = base_format,
                              .edram_base = std::nullopt,
                              .exponent_bias = 0,
                              .resolve_source = &source});
  const HostFormat format = GetAllowedTextureFormat(destination, requested, base_format, &source);
  destination.keeps_base_format =
      format == base_format && GetAllowedHostFormat(requested, base_format) != base_format;
  if (format == info.format && scale_x == destination.scale_x && scale_y == destination.scale_y &&
      GetScaledSize(destination.title_width, scale_x) == info.width &&
      GetScaledSize(destination.title_height, scale_y) == info.height) {
    return true;
  }
  CancelPendingResolve(destination, render.texture_generation);
  if (destination.from_title_header) {
    RecreateWithContents(destination, scale_x, scale_y, format, info.sample_count);
  } else {
    // The resolve writes every pixel, so nothing of the old texture is kept.
    RecreateHostResources(render.host, render.frames, destination, scale_x, scale_y, format,
                          info.sample_count, render.texture_generation);
  }
  StateManager::Impl& states = owner.GetRenderDevice().GetStateManager().GetImpl();
  states.targets_dirty = true;
  states.viewport_dirty = true;
  return true;
}

void TextureManager::Impl::RecreateWithContents(HostTexture& texture, f32 scale_x, f32 scale_y,
                                                HostFormat format, u32 sample_count,
                                                bool swap_red_blue) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  CommandList* list = render.GetCommandList();
  if (list != nullptr) {
    list->UnbindTargets();
  }
  HostTexture previous;
  previous.info = texture.info;
  previous.title_width = texture.title_width;
  previous.title_height = texture.title_height;
  previous.title_format = texture.title_format;
  previous.format = texture.format;
  previous.texture = std::move(texture.texture);
  previous.view = std::move(texture.view);
  previous.attachment = std::move(texture.attachment);
  previous.slot = std::exchange(texture.slot, 0);
  previous.state = texture.state;
  previous.content_undefined = texture.content_undefined;
  // The exact ratio of the sizes, for a copy that covers the whole new texture.
  previous.scale_x = static_cast<f32>(previous.info.width) / static_cast<f32>(previous.title_width);
  previous.scale_y =
      static_cast<f32>(previous.info.height) / static_cast<f32>(previous.title_height);
  RecreateHostResources(render.host, render.frames, texture, scale_x, scale_y, format, sample_count,
                        render.texture_generation);

  const bool same_layout = !swap_red_blue && previous.format == texture.format &&
                           previous.info.width == texture.info.width &&
                           previous.info.height == texture.info.height &&
                           previous.info.sample_count == texture.info.sample_count;
  if (list != nullptr && !previous.content_undefined && previous.texture != nullptr &&
      texture.texture != nullptr && same_layout) {
    list->Transition(previous, kStateCopySource);
    list->Transition(texture, kStateCopyDestination);
    list->CopyTexture(texture.texture.get(), previous.texture.get());
    list->Transition(texture, kStateShaderRead);
    DestroyHostResources(render.frames, previous, render.texture_generation);
    return;
  }

  const bool depth = IsDepth(previous.info.format);
  // The copy pass reads one 2D texture and writes only the depth plane of a depth texture.
  bool copies = list != nullptr && !previous.content_undefined && previous.texture != nullptr &&
                texture.attachment != nullptr && previous.info.dimension == TextureDimension::k2D &&
                (!depth || (previous.info.sample_count == 1 && texture.info.sample_count == 1));
  if (copies && !depth) {
    // The copy reads the stored channels, without the swizzle of the title format.
    render.frames.FreeTextureSlotDeferred(std::exchange(previous.slot, 0));
    render.frames.DestroyDeferred(std::move(previous.view));
    nri::TextureViewDesc view{};
    view.texture = previous.texture.get();
    view.type = nri::TextureView::TEXTURE;
    view.format = previous.format;
    view.mipNum = nri::REMAINING;
    view.layerNum = 1;
    view.sliceNum = nri::REMAINING;
    view.planes = nri::PlaneBits::ALL;
    previous.view = render.host.CreateTextureView(view, "copied texture");
    if (previous.view != nullptr) {
      previous.slot = render.host.AllocateTextureSlot(*previous.view, false);
    }
    copies = previous.slot != 0;
  }
  if (copies) {
    if (depth) {
      list->SetTargets(Attachment{}, GetExistingAttachment(texture));
      list->ClearDepthStencil(0.0f, u8{0});
      list->UnbindTargets();
    }
    owner.GetRenderDevice().GetDrawManager().GetImpl().RunCopyPass(
        *list,
        {.destination = &texture,
         .level = 0,
         .layer = 0,
         .destination_x = 0,
         .destination_y = 0,
         .source = &previous,
         .source_x = 0,
         .source_y = 0,
         .source_width = previous.info.width,
         .source_height = previous.info.height,
         .color_scale = 1.0f},
        {.swap_red_blue = swap_red_blue});
    owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  }
  DestroyHostResources(render.frames, previous, render.texture_generation);
}

void TextureManager::Impl::CopyPixelsToVolume(const ResolveCopy& copy,
                                              const ColorConversion& conversion) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  HostTexture& volume = *copy.destination;
  const u32 width = GetLevelSize(volume.info.width, copy.level);
  const u32 height = GetLevelSize(volume.info.height, copy.level);
  if (copy.destination_x >= width || copy.destination_y >= height) {
    return;
  }
  const u32 copied_width =
      std::max(GetScaledSize(copy.source_width, volume.scale_x / copy.source->scale_x), 1u);
  const u32 copied_height =
      std::max(GetScaledSize(copy.source_height, volume.scale_y / copy.source->scale_y), 1u);
  HostTexture slice;
  slice.info = {.width = width,
                .height = height,
                .format = volume.info.format,
                .render_target = true,
                .title_width = width,
                .title_height = height};
  slice.format = volume.format;
  slice.title_width = width;
  slice.title_height = height;
  slice.title_format = volume.title_format;
  slice.bgra = volume.bgra;
  slice.scale_x = volume.scale_x;
  slice.scale_y = volume.scale_y;
  if (CreateHostResources(render.host, slice, "volume slice", render.texture_generation)) {
    ResolveCopy to_slice = copy;
    to_slice.destination = &slice;
    to_slice.level = 0;
    to_slice.layer = 0;
    CopyPixels(to_slice, conversion);
    if (!slice.content_undefined) {
      CopyPixels({.destination = &volume,
                  .level = copy.level,
                  .layer = copy.layer,
                  .destination_x = copy.destination_x,
                  .destination_y = copy.destination_y,
                  .source = &slice,
                  .source_x = copy.destination_x,
                  .source_y = copy.destination_y,
                  .source_width = std::min(copied_width, width - copy.destination_x),
                  .source_height = std::min(copied_height, height - copy.destination_y),
                  .color_scale = 1.0f},
                 {});
    }
  }
  DestroyHostResources(render.frames, slice, render.texture_generation);
}

void TextureManager::Impl::ClearUndefinedVolume(HostTexture& volume) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return;
  }
  const nri::FormatProps* props = nri::nriGetFormatProps(volume.format);
  const std::vector<u8> zeros(size_t{volume.info.width} * props->stride);
  for (u32 level = 0; level < volume.info.levels; ++level) {
    UploadSubresource(*list, render.frames, volume, level, 0, zeros.data(), 0, 0,
                      xenos::Endian::kNone, TexelSource::kProject);
  }
}

bool TextureManager::Impl::MovesContent(const HostTexture& source,
                                        const HostTexture& target) const {
  const StateManager::Impl& states = owner.GetRenderDevice().GetStateManager().GetImpl();
  const bool bound =
      source.title_address != 0 && (std::ranges::contains(states.targets, source.title_address) ||
                                    states.depth == source.title_address);
  return target.edram_base && (source.title_surface || target.title_surface) && !bound &&
         !source.takes_content && source.resolve_destinations.empty() &&
         CanExchangeImages(source, target);
}

bool TextureManager::Impl::CopyStartContent(HostTexture& target) const {
  if (!target.takes_content || target.texture == nullptr) {
    return false;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  if (!render.IsRunning()) {
    return false;
  }
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return false;
  }
  target.takes_content = false;
  HostTexture* source = std::exchange(target.content_source, nullptr);
  if (target.edram_base) {
    // The title can draw to another surface at the base after it created this one.
    source = FindContentSource(target);
  } else if (source != nullptr && source->write_serial != target.content_serial) {
    source = nullptr;
  }
  if (source == nullptr || source->texture == nullptr) {
    return false;
  }
  if (MovesContent(*source, target)) {
    ExchangeImages(*source, target);
    target.write_serial = std::exchange(source->write_serial, 0);
    source->takes_content = true;
    owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
    return true;
  }
  list->UnbindTargets();
  // The source can have a start content of its own that is not copied yet.
  const bool source_takes_content = std::exchange(source->takes_content, false);
  bool copied = true;
  if (source->format == target.format && source->info.width == target.info.width &&
      source->info.height == target.info.height &&
      source->info.sample_count == target.info.sample_count) {
    list->Transition(*source, kStateCopySource);
    list->Transition(target, kStateCopyDestination);
    list->CopyTexture(target.texture.get(), source->texture.get());
  } else {
    copied = owner.GetRenderDevice().GetDrawManager().GetImpl().RunCopyPass(
        *list,
        {.destination = &target,
         .level = 0,
         .layer = 0,
         .destination_x = 0,
         .destination_y = 0,
         .source = source,
         .source_x = 0,
         .source_y = 0,
         .source_width = source->info.width,
         .source_height = source->info.height,
         .color_scale = 1.0f},
        {}, HasPixelsAsSamples(*source, target));
  }
  source->takes_content = source_takes_content;
  if (!copied) {
    return false;
  }
  SetLastWritten(target);
  owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  return true;
}

std::optional<u32> TextureManager::Impl::ReadHeaderFormat(
    HostTexture& texture, const kernel::xd3d::TextureHeader& header) {
  const u32 format = TitleFormatOfFetch(ReadFetch(header));
  if (rex::xenos::GetBaseFormat(GetTitleFormat(format)) !=
      rex::xenos::GetBaseFormat(GetTitleFormat(texture.title_format))) {
    REXGPU_WARN_FIRST(4, "The change of a texture of format {:08X} to format {:08X} is ignored",
                      texture.title_format, format);
    return std::nullopt;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  SetViewFields(render.host, texture, format, render.texture_generation);
  if (LacksSignedView(texture, format) && CanAddSignedView(texture)) {
    MakeRenderTarget(texture, texture.bgra);
  }
  return format;
}

bool TextureManager::Impl::HasEqualSerials(const RepeatedTexture& last) const {
  const auto& render = owner.GetRenderDevice().GetImpl();
  return last.title_header_serial == render.title_header_serial &&
         last.texture_generation == render.texture_generation.load(std::memory_order_relaxed);
}

RepeatedTexture TextureManager::Impl::MakeRepeatedTexture(HostTexture& texture, u32 address,
                                                          const kernel::xd3d::TextureHeader& header,
                                                          const std::array<u32, 6>& words) const {
  const auto& render = owner.GetRenderDevice().GetImpl();
  HostTexture* const entry = render.FindTexture(address);
  if (entry == nullptr || &GetSharedTexture(*entry) != &texture || texture.surface ||
      (entry->from_title_header && entry->fetch != words) ||
      !GetCurrentViewFormat(texture, std::bit_cast<xenos::TextureFetch>(words))) {
    return {};
  }
  RepeatedTexture repeated{
      .address = address,
      .header = &header,
      .texture = &texture,
      .texture_generation = render.texture_generation.load(std::memory_order_relaxed),
      .title_header_serial = render.title_header_serial};
  std::ranges::transform(words, repeated.fetch.begin(),
                         [](u32 word) { return rex::byte_swap(word); });
  return repeated;
}

bool TextureManager::Impl::ChangeTitleHeader(HostTexture& header,
                                             const xenos::TextureFetch& fetch) {
  const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
  HostTexture& texture = GetSharedTexture(header);
  auto& render = owner.GetRenderDevice().GetImpl();
  if (words == header.fetch) {
    SetViewFields(render.host, texture, TitleFormatOfFetch(fetch), render.texture_generation);
    return true;
  }
  HostTextureInfo info;
  u32 title_format = 0;
  bool bgra = false;
  if (!GetTextureInfoFromFetch(fetch, info, title_format, bgra) ||
      GetTexelLayout(fetch, info.levels) != GetTexelLayout(texture)) {
    return false;
  }
  const bool add_signed_view = LacksSignedView(texture, title_format);
  if (add_signed_view && (!HasHostContent(texture) || !CanAddSignedView(texture))) {
    return false;
  }
  // The title can write a level while its header leaves the level out.
  const u32 end = HasHostContent(texture)
                      ? texture.first_level
                      : std::max(texture.first_level,
                                 GetFirstLevel(std::bit_cast<xenos::TextureFetch>(header.fetch)));
  if (!LoadTitleLevels(texture, GetFirstLevel(fetch), end)) {
    return false;
  }
  header.fetch = words;
  ++render.title_header_serial;
  if (add_signed_view) {
    MakeRenderTarget(texture, texture.bgra);
  }
  SetViewFields(render.host, texture, title_format, render.texture_generation);
  return true;
}

bool TextureManager::Impl::LoadTitleLevels(HostTexture& texture, u32 first, u32 end,
                                           bool* complete) const {
  if (first >= end) {
    return true;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return false;
  }
  REX_PROFILE_GPU_SCOPE(render.profile_zones, "Texture upload");
  const bool uploaded = LoadTitleTexture(*list, render.frames, render.owner.GetMemory(), texture,
                                         first, end, render.texture_generation);
  if (complete != nullptr) {
    *complete = uploaded;
  }
  texture.first_level = std::min(texture.first_level, first);
  return true;
}

void TextureManager::Impl::LoadTitleMemory(HostTexture& texture) {
  MarkLoadsOutdated(GetTexelLayout(texture));
  const bool readable =
      !IsDepth(texture.info.format) &&
      CanUploadTitleData(texture.title_format, GetNRIFormat(GetDefaultHostFormat(texture)));
  if (!readable && HasHostContent(texture)) {
    return;
  }
  PrepareForCPUWrite(texture);
  if (texture.texture == nullptr) {
    return;
  }
  u32 first_level = std::min(texture.first_level,
                             GetFirstLevel(std::bit_cast<xenos::TextureFetch>(texture.fetch)));
  for (const HostTexture* header : texture.sharing_headers) {
    first_level =
        std::min(first_level, GetFirstLevel(std::bit_cast<xenos::TextureFetch>(header->fetch)));
  }
  texture.first_level = first_level;
  if (LacksLinearCopy(texture) && owner.GetRenderDevice().GetImpl().GetCommandList() != nullptr) {
    std::ignore = CreateLinearCopy(texture);
  }
  const bool has_linear_copy = texture.linear_copy != nullptr;
  const bool in_step = has_linear_copy && texture.linear_copy_serial == texture.write_serial;
  bool complete = false;
  if (LoadTitleLevels(texture, first_level, texture.info.levels, &complete)) {
    texture.write_serial = 0;
    texture.memory_hash.reset();
    texture.linear_copy_serial = in_step || complete ? 0 : kNoWriteSerial;
    if ((has_linear_copy && !in_step) || texture.linear_copy_refused) {
      owner.GetRenderDevice().GetImpl().texture_generation.fetch_add(1, std::memory_order_relaxed);
    }
    texture.linear_copy_refused = false;
  }
}

void TextureManager::Impl::ReloadSharedTextures(u32 address) {
  if (textures->textures_by_layout.empty() && textures->loads.empty()) {
    return;
  }
  const std::optional<xenos::TextureFetch> fetch =
      LoadTitleFetch(owner.GetRenderDevice().GetMemory(), address);
  if (!fetch) {
    return;
  }
  HostTextureInfo info;
  u32 title_format = 0;
  bool bgra = false;
  if (!GetTextureInfoFromFetch(*fetch, info, title_format, bgra)) {
    return;
  }
  const std::array<u32, 6> layout = GetTexelLayout(*fetch, info.levels);
  MarkLoadsOutdated(layout);
  const auto [first, last] = textures->textures_by_layout.equal_range(layout);
  for (auto entry = first; entry != last; ++entry) {
    if (HasHostContent(*entry->second)) {
      LoadTitleMemory(*entry->second);
    }
  }
}

HostTexture* TextureManager::Impl::FindSharedTexture(const std::array<u32, 6>& layout,
                                                     u32 title_format) const {
  const auto [first, last] = textures->textures_by_layout.equal_range(layout);
  const auto found = std::ranges::find_if(first, last, [title_format](const auto& entry) {
    const HostTexture& texture = *entry.second;
    return texture.texture != nullptr && (!LacksSignedView(texture, title_format) ||
                                          !HasHostContent(texture) || CanAddSignedView(texture));
  });
  return found != last ? found->second : nullptr;
}

bool TextureManager::Impl::KeepsHostContent(const HostTexture& texture) const {
  const kernel::GuestMemory& memory = owner.GetRenderDevice().GetImpl().owner.GetMemory();
  const auto is_live = [&](const HostTexture& header) {
    return IsTitleHeaderLive(memory, header, texture.info.levels, GetTexelLayout(texture));
  };
  // The title can write to the memory without a call, and the renderer never writes to it.
  const auto is_unchanged = [&] {
    const u64 hash = GetTitleMemoryHash(memory, texture);
    return hash != 0 && texture.memory_hash == hash;
  };
  return HasHostContent(texture) && AnyTitleHeader(texture, is_live) && is_unchanged();
}

HostTexture* TextureManager::Impl::ShareTitleTexture(u32 address, const xenos::TextureFetch& fetch,
                                                     const std::array<u32, 6>& layout,
                                                     u32 title_format) {
  HostTexture* const found = FindSharedTexture(layout, title_format);
  if (found == nullptr) {
    return nullptr;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  HostTexture& texture = *found;
  const bool keeps_content = KeepsHostContent(texture);
  auto header = std::make_unique<HostTexture>();
  header->title_address = address;
  header->from_title_header = true;
  header->fetch = std::bit_cast<std::array<u32, 6>>(fetch);
  header->header_last_use = render.frames.GetSubmitValue();
  header->shared = &texture;
  texture.sharing_headers.push_back(header.get());
  render.AddTexture(address, std::move(header));
  if (keeps_content) {
    if (LacksSignedView(texture, title_format)) {
      MakeRenderTarget(texture, texture.bgra);
    }
    std::ignore = LoadTitleLevels(texture, GetFirstLevel(fetch), texture.first_level);
  } else {
    LoadTitleMemory(texture);
  }
  SetViewFields(render.host, texture, title_format, render.texture_generation);
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return &texture;
}

HostTexture* TextureManager::Impl::CreateTitleTexture(u32 address, const xenos::TextureFetch& fetch,
                                                      TitleLoad* load) {
  auto& render = owner.GetRenderDevice().GetImpl();
  HostTextureInfo info;
  u32 title_format = 0;
  bool bgra = false;
  if (!GetTextureInfoFromFetch(fetch, info, title_format, bgra)) {
    if (title_format != 0) {
      REXGPU_WARN_ONCE(textures->unsupported_formats, title_format & kFormatMask,
                       "texture format {} (0x{:08X}) is not supported", title_format & kFormatMask,
                       title_format);
    }
    return nullptr;
  }
  const std::array<u32, 6> layout = GetTexelLayout(fetch, info.levels);
  if (const std::shared_ptr<TitleLoad> other = textures->FindLoad(
          [&layout](const TitleLoad& entry) { return entry.layout == layout; })) {
    other->ready.wait(false, std::memory_order_acquire);
    FinishLoad(other);
  }
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return nullptr;
  }
  if (HostTexture* shared = ShareTitleTexture(address, fetch, layout, title_format)) {
    shared->last_use = render.frames.GetSubmitValue();
    return shared;
  }
  auto texture = std::make_unique<HostTexture>();
  SetTitleHeader(*texture, address, fetch, info, title_format, bgra);
  if (!CreateHostResources(render.host, *texture, "title texture", render.texture_generation)) {
    DestroyHostResources(render.frames, *texture, render.texture_generation);
    return nullptr;
  }
  if (LacksLinearCopy(*texture)) {
    std::ignore = CreateLinearCopy(*texture);
  }
  {
    REX_PROFILE_GPU_SCOPE(render.profile_zones, "Texture upload");
    const bool complete =
        load != nullptr
            ? UploadLoadedLevels(*list, render.frames, *texture, *load)
            : LoadTitleTexture(*list, render.frames, render.owner.GetMemory(), *texture,
                               texture->first_level, info.levels, render.texture_generation);
    if (complete && texture->linear_copy != nullptr) {
      texture->linear_copy_serial = texture->write_serial;
    }
  }
  HostTexture* result = texture.get();
  result->last_use = render.frames.GetSubmitValue();
  result->header_last_use = result->last_use;
  textures->textures_by_layout.emplace(layout, result);
  render.AddTexture(address, std::move(texture));
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return result;
}

HostTexture* TextureManager::Impl::LoadTexture(u32 address, std::unique_lock<RendererMutex>& lock) {
  auto& render = owner.GetRenderDevice().GetImpl();
  TextureManagerData& data = *textures;
  const kernel::GuestMemory& memory = render.owner.GetMemory();
  const bool outermost = render.mutex.GetDepth() == 1;
  std::shared_ptr<TitleLoad> load = data.FindLoad(
      [address](const TitleLoad& entry) { return entry.texture.title_address == address; });
  const bool starts = load == nullptr;
  if (starts) {
    const std::optional<xenos::TextureFetch> fetch = LoadTitleFetch(memory, address);
    if (!fetch) {
      return nullptr;
    }
    load = outermost ? StartLoad(address, *fetch) : nullptr;
    if (load == nullptr) {
      return CreateTitleTexture(address, *fetch);
    }
  }
  if (outermost) {
    const LoadingThread thread(data.loading_threads);
    lock.unlock();
    if (starts) {
      const LoadReader reader(*load, data.reading_loads);
      load->complete = ReadTitleLevels(memory, *load, [&load, &render] {
        return load->canceled.load(std::memory_order_relaxed) || render.frames.AreListsDisabled();
      });
    } else {
      load->ready.wait(false, std::memory_order_acquire);
    }
    lock.lock();
  } else {
    load->ready.wait(false, std::memory_order_acquire);
  }
  // The title can have freed the header of a canceled load.
  if (load->canceled.load(std::memory_order_relaxed) || !render.IsRunning() ||
      render.frames.AreListsDisabled()) {
    return nullptr;
  }
  FinishLoad(load);
  return render.FindTexture(address) != nullptr ? owner.TextureManager::GetHostTexture(address)
                                                : nullptr;
}

std::shared_ptr<TitleLoad> TextureManager::Impl::StartLoad(u32 address,
                                                           const xenos::TextureFetch& fetch) const {
  HostTextureInfo info;
  u32 title_format = 0;
  bool bgra = false;
  if (!GetTextureInfoFromFetch(fetch, info, title_format, bgra) || IsDepth(info.format) ||
      !CanUploadTitleData(title_format, GetNRIFormat(info.format)) ||
      owner.GetRenderDevice().GetImpl().GetCommandList() == nullptr) {
    return nullptr;
  }
  const std::array<u32, 6> layout = GetTexelLayout(fetch, info.levels);
  if (FindSharedTexture(layout, title_format) != nullptr ||
      textures->FindLoad([&layout](const TitleLoad& entry) { return entry.layout == layout; })) {
    return nullptr;
  }
  auto load = std::make_shared<TitleLoad>();
  SetTitleHeader(load->texture, address, fetch, info, title_format, bgra);
  load->layout = layout;
  textures->loads.push_back(load);
  return load;
}

void TextureManager::Impl::FinishLoad(const std::shared_ptr<TitleLoad>& load) {
  if (std::erase(textures->loads, load) == 0) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  const u32 address = load->texture.title_address;
  if (render.FindTexture(address) != nullptr) {
    return;
  }
  const std::optional<xenos::TextureFetch> fetch =
      LoadTitleFetch(render.owner.GetMemory(), address);
  if (!fetch) {
    return;
  }
  const bool current = load->complete && !load->outdated &&
                       std::bit_cast<std::array<u32, 6>>(*fetch) == load->texture.fetch;
  CreateTitleTexture(address, *fetch, current ? load.get() : nullptr);
}

void TextureManager::Impl::CancelLoad(u32 address) const {
  const std::shared_ptr<TitleLoad> load = textures->FindLoad(
      [address](const TitleLoad& entry) { return entry.texture.title_address == address; });
  if (load == nullptr) {
    return;
  }
  load->canceled.store(true, std::memory_order_relaxed);
  load->ready.wait(false, std::memory_order_acquire);
  std::erase(textures->loads, load);
}

void TextureManager::Impl::MarkLoadsOutdated(const std::array<u32, 6>& layout) const {
  for (const std::shared_ptr<TitleLoad>& load : textures->loads) {
    load->outdated |= load->layout == layout;
  }
}

void TextureManager::Impl::WaitForLoadReads() const {
  const std::atomic<u32>& reading_loads = textures->reading_loads;
  for (u32 count = reading_loads.load(); count != 0; count = reading_loads.load()) {
    reading_loads.wait(count);
  }
}

bool TextureManager::Impl::HasLoadingThreads() const {
  return textures->loading_threads.load() != 0;
}

void TextureManager::Impl::MakeRenderTarget(HostTexture& texture, bool bgra) {
  CopyPendingResolvesFrom(texture);
  const bool swap_red_blue = texture.bgra != bgra;
  texture.bgra = bgra;
  texture.info.render_target = true;
  RecreateWithContents(texture, texture.scale_x, texture.scale_y, GetDefaultHostFormat(texture),
                       texture.info.sample_count, swap_red_blue);
}

void TextureManager::Impl::HashTitleMemory(HostTexture& texture) const {
  if (texture.from_title_header && !texture.memory_hash) {
    texture.memory_hash = GetTitleMemoryHash(owner.GetRenderDevice().GetMemory(), texture);
  }
}

void TextureManager::Impl::SetLastWritten(HostTexture& target, bool by_upload) const {
  HashTitleMemory(target);
  const bool in_step =
      target.linear_copy != nullptr && target.linear_copy_serial == target.write_serial;
  target.write_serial = ++textures->last_write_serial;
  if (in_step && by_upload) {
    target.linear_copy_serial = target.write_serial;
  } else if (in_step) {
    owner.GetRenderDevice().GetImpl().texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

void TextureManager::Impl::DestroyIdleSurfaces() {
  std::vector<std::unique_ptr<HostTexture>> idle;
  std::erase_if(textures->pool, [&idle](TextureManagerData::PooledTexture& entry) {
    if (++entry.idle_swap_count <= kMaxIdleSwaps) {
      return false;
    }
    idle.push_back(std::move(entry.texture));
    return true;
  });
  for (const std::unique_ptr<HostTexture>& surface : idle) {
    DestroyReleasedSurface(*surface);
  }
}

void TextureManager::Impl::DestroyIdleTextures() {
  auto& render = owner.GetRenderDevice().GetImpl();
  const u64 submit = render.frames.GetSubmitValue();
  if (submit - textures->last_cleanup < kMaxIdleSubmits) {
    return;
  }
  textures->last_cleanup = submit;
  const bool crowded = textures->textures_by_layout.size() > kMaxTitleTextures;
  const StateManager::Impl& states = owner.GetRenderDevice().GetStateManager().GetImpl();
  const kernel::GuestMemory& memory = render.owner.GetMemory();

  // The textures that a level surface or the view of another texture uses.
  std::unordered_set<const HostTexture*> used;
  const auto add_views = [&used](const HostTexture& texture) {
    for (const HostTexture* view : texture.dimension_textures) {
      if (view != nullptr && view != texture.first_slice.get()) {
        used.insert(view);
      }
    }
  };
  for (const auto& [address, texture] : render.textures) {
    add_views(*texture);
    if (IsLevelSurface(*texture)) {
      const auto words = memory.Load<kernel::xd3d::SurfaceHeader>(address);
      HostTexture* const parent = words ? render.FindTexture(words->surface_info) : nullptr;
      if (parent != nullptr) {
        used.insert(&GetSharedTexture(*parent));
      }
    }
  }
  for (const auto& texture : textures->project_textures) {
    add_views(*texture);
  }

  const auto is_bound = [&states](const HostTexture& header) {
    const u32 address = header.title_address;
    return std::ranges::contains(states.textures, address) ||
           std::ranges::contains(states.targets, address) || states.depth == address;
  };
  for (const auto& [layout, texture] : textures->textures_by_layout) {
    if (texture->sharing_headers.empty()) {
      continue;
    }
    const auto is_current = [&](const HostTexture& header) {
      const auto words = memory.Load<kernel::xd3d::TextureHeader>(header.title_address);
      return words && GetTexelLayout(ReadFetch(*words), texture->info.levels) == layout;
    };
    // The holder comes last. Its removal moves it to the address of another header.
    std::vector<HostTexture*> headers = texture->sharing_headers;
    headers.push_back(texture);
    auto current = std::ranges::count_if(
        headers, [&is_current](const HostTexture* header) { return is_current(*header); });
    for (HostTexture* header : headers) {
      const bool reads_texels = is_current(*header);
      // One header that reads the texels stays, to keep the content of the texture.
      if (texture->sharing_headers.empty() || header->released || is_bound(*header) ||
          (reads_texels && (current == 1 || header->header_last_use + kMaxIdleSubmits >= submit))) {
        continue;
      }
      current -= reads_texels ? 1 : 0;
      Destroy(*header);
    }
  }

  std::vector<HostTexture*> idle;
  for (const auto& [layout, texture] : textures->textures_by_layout) {
    if (texture->last_use + kMaxIdleSubmits >= submit || used.contains(texture) ||
        std::ranges::contains(states.title_textures, texture) ||
        std::ranges::contains(states.project_textures, texture) ||
        AnyTitleHeader(*texture, is_bound) || texture->resolve_source != nullptr ||
        !texture->resolve_destinations.empty() ||
        textures->FindLoad([&layout](const TitleLoad& load) { return load.layout == layout; })) {
      continue;
    }
    // Only host content is lost with a texture that the title can load again.
    const bool unused = crowded && !HasHostContent(*texture) &&
                        std::ranges::all_of(texture->dimension_textures, [texture](auto* view) {
                          return view == nullptr || view == texture->first_slice.get();
                        });
    const auto is_current = [&](const HostTexture& header) {
      const auto words = memory.Load<kernel::xd3d::TextureHeader>(header.title_address);
      return words && GetTexelLayout(ReadFetch(*words), texture->info.levels) == layout;
    };
    if (unused || !AnyTitleHeader(*texture, is_current)) {
      idle.push_back(texture);
    }
  }
  for (HostTexture* texture : idle) {
    // The texture goes with its last header.
    for (HostTexture* header : std::vector(texture->sharing_headers)) {
      Destroy(*header);
    }
    Destroy(*texture);
  }

  // An idle title surface goes when its header changed or when there are too many. Its content
  // cannot be loaded again.
  std::vector<HostTexture*> stale;
  std::vector<HostTexture*> unchanged;
  size_t title_surfaces = 0;
  for (HostTexture* surface : textures->surfaces) {
    if (!surface->title_surface || surface->title_address == 0) {
      continue;
    }
    ++title_surfaces;
    if (is_bound(*surface)) {
      surface->last_use = submit;
    }
    if (surface->last_use + kMaxIdleSubmits >= submit || surface->released ||
        used.contains(surface) || std::ranges::contains(states.title_textures, surface) ||
        std::ranges::contains(states.project_textures, surface) ||
        surface->resolve_source != nullptr || !surface->resolve_destinations.empty()) {
      continue;
    }
    const bool changed = LoadTitleSurface(memory, surface->title_address) != surface->title_surface;
    (changed ? stale : unchanged).push_back(surface);
  }
  const size_t kept = title_surfaces - stale.size();
  if (kept > kMaxTitleSurfaces) {
    std::ranges::sort(unchanged, {}, &HostTexture::last_use);
    const size_t excess = std::min(kept - kMaxTitleSurfaces, unchanged.size());
    stale.insert(stale.end(), unchanged.begin(),
                 unchanged.begin() + static_cast<std::ptrdiff_t>(excess));
  }
  for (HostTexture* surface : stale) {
    Destroy(*surface);
  }
}

TextureManager::TextureManager(RenderDevice& device)
    : kernel::xd3d::TextureManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

TextureManager::~TextureManager() = default;

HostTexture* TextureManager::GetHostTexture(u32 address) {
  auto& render = GetRenderDevice().GetImpl();
  if (render.mutex.IsHeldByCurrentThread()) {
    Impl& impl = GetImpl();
    const RepeatedTexture* const repeated = impl.repeated_texture;
    if (repeated != nullptr && repeated->address == address && impl.HasEqualSerials(*repeated) &&
        repeated->fetch == CopyFetchWords(repeated->header->fetch)) {
      impl.returned_repeated_texture = true;
      return repeated->texture;
    }
  }
  std::unique_lock lock(render.mutex);
  if (address == 0 || !render.IsRunning()) {
    return nullptr;
  }
  Impl& impl = GetImpl();
  const kernel::MemoryView view = *render.title_view;
  if (HostTexture* texture = render.FindTexture(address)) {
    if (IsLevelSurface(*texture)) {
      const auto* header = view.TranslateVirtual<const kernel::xd3d::SurfaceHeader*>(address);
      if ((header->depth_info >> kLevelShift) != 0) {
        REXGPU_WARN_FIRST(4, "A surface of a texture level other than 0 is not supported");
        return nullptr;
      }
      return GetHostTexture(header->surface_info);
    }
    if (texture->title_surface) {
      if (LoadTitleSurface(*render.title_memory, address) == texture->title_surface) {
        texture->last_use = render.frames.GetSubmitValue();
        return texture;
      }
      GetRenderDevice().GetStateManager().GetImpl().UnbindTexture(*texture, true);
      impl.Destroy(*texture);
      render.CancelDestroy(address);
      return GetHostTexture(address);
    }
    // The title destroyed the header and built it again before the destroy ran.
    const bool revived = texture->from_title_header && texture->released;
    if (revived) {
      render.CancelDestroy(address);
      texture->released = false;
    }
    if (!texture->from_title_header ||
        impl.ChangeTitleHeader(
            *texture,
            ReadFetch(*view.TranslateVirtual<const kernel::xd3d::TextureHeader*>(address)))) {
      HostTexture& shared = GetSharedTexture(*texture);
      if (revived && !impl.KeepsHostContent(shared)) {
        impl.LoadTitleMemory(shared);
      }
      shared.last_use = render.frames.GetSubmitValue();
      texture->header_last_use = shared.last_use;
      return &shared;
    }
    StateManager::Impl& states = GetRenderDevice().GetStateManager().GetImpl();
    std::array<bool, kernel::xd3d::kTextureCount> bound{};
    for (u32 slot = 0; slot < kernel::xd3d::kTextureCount; ++slot) {
      bound[slot] = states.title_textures[slot] == &GetSharedTexture(*texture);
    }
    states.UnbindTexture(*texture, true);
    impl.Destroy(*texture);
    render.CancelDestroy(address);
    HostTexture* created = GetHostTexture(address);
    std::optional<u32> title_format;
    if (created != nullptr && HasTitleAddress(*created, address)) {
      title_format = TitleFormatOfFetch(
          ReadFetch(*view.TranslateVirtual<const kernel::xd3d::TextureHeader*>(address)));
    }
    for (u32 slot = 0; slot < kernel::xd3d::kTextureCount; ++slot) {
      if ((bound[slot] && states.title_textures[slot] == nullptr) ||
          states.textures[slot] == address) {
        states.title_textures[slot] = created;
        states.title_formats[slot] = title_format;
        states.UpdateSlotBinding(slot);
      }
    }
    return created;
  }

  if (HostTexture* const surface = impl.CreateTitleSurface(address)) {
    return surface;
  }
  return impl.LoadTexture(address, lock);
}

HostTexture* TextureManager::Impl::CreateTitleSurface(u32 address) {
  const auto words = LoadTitleSurface(*owner.GetRenderDevice().GetImpl().title_memory, address);
  if (!words) {
    return nullptr;
  }
  const auto [surface_info, depth_info, size_bits, format] = *words;
  const u32 width = (size_bits >> kSizeWidthShift) + 1;
  const u32 height = ((size_bits >> kSizeHeightShift) & kSizeHeightMask) + 1;
  constexpr u32 kUnusedBits = 32 - kExponentBiasShift - kExponentBiasBits;
  bool bgra = false;
  const i32 exponent_bias =
      IsDepth(GetHostFormat(format, bgra))
          ? 0
          : static_cast<i32>(depth_info << kUnusedBits) >> (32 - kExponentBiasBits);
  return CreateSurface(address, width, height, format, (surface_info >> kMultisampleShift) & 3,
                       depth_info & kEdramBaseMask, exponent_bias);
}

HostTexture* TextureManager::CreateHostTexture(std::string_view name, const HostTextureInfo& info) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  const nri::Format format = GetNRIFormat(info.format);
  if (!render.IsRunning() || format == nri::Format::UNKNOWN || info.width == 0 ||
      info.height == 0) {
    return nullptr;
  }
  return GetImpl().CreateTexture(name, info, format);
}

void TextureManager::DestroyHostTexture(HostTexture* texture) {
  auto& render = GetRenderDevice().GetImpl();
  if (!render.IsAttached()) {
    return;
  }
  std::lock_guard lock(render.mutex);
  if (texture == nullptr || !render.IsRunning()) {
    return;
  }
  GetRenderDevice().GetStateManager().GetImpl().UnbindTexture(*texture);
  GetImpl().Destroy(*texture);
}

void TextureManager::WriteHostTexture(HostTexture& texture, u32 level, u32 layer,
                                      std::span<const std::byte> data, u32 row_pitch) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || texture.texture == nullptr) {
    return;
  }
  if (IsDepth(texture.info.format)) {
    REXGPU_ERROR("WriteHostTexture cannot write a depth texture");
    return;
  }
  if (texture.info.sample_count > 1) {
    REXGPU_ERROR("WriteHostTexture cannot write a multisample texture");
    return;
  }
  if (level >= texture.info.levels || layer >= GetLayerCount(texture.info)) {
    REXGPU_ERROR("WriteHostTexture got level {} of {} and layer {} of {}", level,
                 texture.info.levels, layer, GetLayerCount(texture.info));
    return;
  }
  const nri::FormatProps* props = nri::nriGetFormatProps(texture.format);
  const u32 columns =
      (GetLevelSize(texture.info.width, level) + props->blockWidth - 1) / props->blockWidth;
  const u32 rows =
      (GetLevelSize(texture.info.height, level) + props->blockHeight - 1) / props->blockHeight;
  const u32 slices = IsVolume(texture.info) ? GetLevelSize(texture.info.depth, level) : 1;
  const u32 row_bytes = columns * props->stride;
  const u64 required_size = (u64{rows} * slices - 1) * row_pitch + row_bytes;
  if (row_pitch < row_bytes || data.size() < required_size) {
    REXGPU_ERROR("WriteHostTexture requires {} bytes and rows of at least {} bytes", required_size,
                 row_bytes);
    return;
  }
  GetImpl().CopyPendingResolvesFrom(texture);
  GetImpl().CopyStartContent(texture);
  std::ignore = GetImpl().LoadTitleLevels(texture, 0, texture.first_level);
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return;
  }
  CancelPendingResolve(texture, render.texture_generation);
  texture.cpu_written = true;
  SetLinearContent(texture, false, render.texture_generation);
  REX_PROFILE_GPU_SCOPE(render.profile_zones, "Texture upload");
  if (UploadSubresource(*list, render.frames, texture, level, layer,
                        reinterpret_cast<const u8*>(data.data()), row_pitch, row_pitch * rows,
                        xenos::Endian::kNone, TexelSource::kProject)) {
    GetImpl().SetLastWritten(texture, true);
    list->Transition(texture, kStateShaderRead);
    render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

HostTextureInfo TextureManager::GetTextureInfo(const HostTexture& texture) const {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  HostTextureInfo info = texture.info;
  info.has_content = !texture.content_undefined || texture.resolve_source != nullptr ||
                     texture.content_source != nullptr;
  info.scale_x = texture.scale_x;
  info.scale_y = texture.scale_y;
  info.title_sample_count = texture.title_sample_count;
  return info;
}

void TextureManager::SetTextureForDimension(HostTexture& texture, TextureDimension dimension,
                                            HostTexture* other) const {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  HostTexture*& view = texture.dimension_textures[static_cast<size_t>(dimension) % kViewCount];
  HostTexture* const selected =
      other == nullptr && dimension == TextureDimension::k2D ? texture.first_slice.get() : other;
  if (view != selected) {
    view = selected;
    render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

u32 TextureManager::GetTextureIndex(HostTexture& texture, TextureDimension dimension) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return 0;
  }
  HostTexture* used = nullptr;
  const u32 index = GetImpl().GetPassTextureSlot(texture, dimension, &used);
  // A clear that waits for its pass leaves the texture in the layout of a target.
  if (CommandList* list = render.GetCommandList()) {
    list->Transition(used->texture.get(), used->state, kStateShaderRead);
  }
  return index;
}

void TextureManager::DiscardResolve(u32 address) const {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return;
  }
  if (HostTexture* texture = render.FindTexture(address)) {
    CancelPendingResolve(GetSharedTexture(*texture), render.texture_generation);
  }
}

void TextureManager::ReloadTexture(u32 address) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return;
  }
  HostTexture* texture = render.FindTexture(address);
  if (texture == nullptr) {
    GetImpl().ReloadSharedTextures(address);
  } else if (texture->from_title_header) {
    GetImpl().Unlock(*texture, 0, 0);
  } else {
    GetImpl().UploadLockedTexels(*texture);
  }
}

void TextureManager::EvictTexture(u32 address) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  GetImpl().CancelLoad(address);
  if (!render.IsRunning()) {
    return;
  }
  if (HostTexture* texture = render.FindTexture(address);
      texture != nullptr && texture->from_title_header) {
    GetRenderDevice().GetStateManager().GetImpl().UnbindTexture(*texture, true);
    GetImpl().Destroy(*texture);
  }
}

void TextureManager::RecreateRenderTargets() const {
  GetRenderDevice().GetPresentManager().GetImpl().surfaces_requested.store(
      true, std::memory_order_release);
}

void TextureManager::Impl::RecreateSurfaces() {
  auto& render = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return;
  }
  for (HostTexture* surface : std::vector(textures->surfaces)) {
    if (!surface->released) {
      CopyStartContent(*surface);
    }
  }
  for (const TextureManagerData::PooledTexture& entry : std::exchange(textures->pool, {})) {
    DestroyReleasedSurface(*entry.texture);
  }
  std::vector<HostTexture*> candidates;
  for (const auto& [address, texture] : render.textures) {
    if (texture->texture != nullptr &&
        (texture->surface ||
         (texture->scale_decided && !texture->follows_source && IsScalableTexture(*texture)))) {
      candidates.push_back(texture.get());
    }
  }
  // Every pending resolve is copied before a source or a destination is created again.
  for (HostTexture* texture : candidates) {
    CopyPendingResolvesFrom(*texture);
    CopyPendingResolve(*texture);
  }
  // A texture reads the scale of its source after the source has the new one.
  std::ranges::stable_partition(candidates,
                                [](const HostTexture* texture) { return texture->surface; });
  for (HostTexture* texture : candidates) {
    const HostTexture* scale_source = nullptr;
    if (texture->scale_source_address != 0) {
      scale_source = render.FindTexture(texture->scale_source_address);
      // A released source leaves the texture at its scale.
      if (scale_source == nullptr) {
        scale_source = texture;
      }
    }
    const TitleSurfaceInfo surface{.is_texture = !texture->surface,
                                   .address = texture->title_address,
                                   .width = texture->title_width,
                                   .height = texture->title_height,
                                   .format = GetTitleFormat(texture->title_format),
                                   .sample_count = texture->title_sample_count,
                                   .host_format = GetDefaultHostFormat(*texture),
                                   .edram_base = texture->edram_base,
                                   .exponent_bias = texture->exponent_bias,
                                   .resolve_source = scale_source};
    Vec2 scale = owner.GetSurfaceScale(surface);
    LimitScale(texture->title_width, texture->title_height, render.host.GetMaxTextureSize(),
               scale.x, scale.y);
    const HostFormat format = GetAllowedTextureFormat(*texture, owner.GetSurfaceFormat(surface),
                                                      surface.host_format, nullptr);
    const u32 samples = texture->surface
                            ? SupportedSampleCount(owner.GetSurfaceSampleCount(surface),
                                                   render.host.GetSupportedSampleCounts())
                            : 1;
    if (scale.x == texture->scale_x && scale.y == texture->scale_y &&
        samples == texture->info.sample_count && format == texture->info.format) {
      continue;
    }
    RecreateWithContents(*texture, scale.x, scale.y, format, samples);
  }
  owner.GetRenderDevice().GetStateManager().GetImpl().targets_dirty = true;
  owner.GetRenderDevice().GetStateManager().GetImpl().viewport_dirty = true;
}

Vec2 TextureManager::GetSurfaceScale(const TitleSurfaceInfo& surface) {
  if (surface.resolve_source != nullptr) {
    return {surface.resolve_source->scale_x, surface.resolve_source->scale_y};
  }
  PresentManager::Impl& frame = GetRenderDevice().GetPresentManager().GetImpl();
  std::lock_guard lock(frame.frame_size_mutex);
  return {static_cast<f32>(frame.render_size.width) / static_cast<f32>(frame.title_size.width),
          static_cast<f32>(frame.render_size.height) / static_cast<f32>(frame.title_size.height)};
}

u32 TextureManager::GetSurfaceSampleCount(const TitleSurfaceInfo& surface) {
  return surface.sample_count;
}

HostFormat TextureManager::GetSurfaceFormat(const TitleSurfaceInfo& surface) {
  return surface.host_format;
}

u32 TextureManager::CreateTexture(u32 width, u32 height, u32 depth, u32 levels, u32 usage,
                                  u32 format, [[maybe_unused]] u32 pool, u32 type) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || width == 0 || height == 0) {
    return 0;
  }
  Impl& impl = GetImpl();
  bool bgra = false;
  const HostFormat host_format = GetTextureFormat(format, bgra);
  if (host_format == HostFormat::kUnknown) {
    REXGPU_WARN_ONCE(impl.textures->unsupported_formats, format & kFormatMask,
                     "texture format {} (0x{:08X}) is not supported", format & kFormatMask, format);
    return 0;
  }

  HostTextureInfo info;
  info.width = width;
  info.height = height;
  info.title_width = width;
  info.title_height = height;
  info.format = host_format;
  info.dimension = type == kTypeVolumeTexture  ? TextureDimension::k3D
                   : type == kTypeCubeTexture  ? TextureDimension::kCube
                   : type == kTypeArrayTexture ? TextureDimension::k2DArray
                                               : TextureDimension::k2D;
  info.depth = info.dimension == TextureDimension::kCube ? kCubeFaces
               : info.dimension == TextureDimension::k2D ? 1
                                                         : std::max(depth, 1u);
  info.render_target = !IsDepth(host_format) && !IsBlockCompressed(host_format);
  const u32 full = FullLevelCount(width, height, IsVolume(info) ? info.depth : 1);
  info.levels = levels == 0 ? full : std::min(levels, full);

  const bool title_writes_header = GetDevice().HasOriginal("D3D__SetTextureHeader");
  u32 address = 0;
  u32 sizes = 0;
  render.AllocateOrReclaim([&] {
    address = render.CreateResourceHeader(sizeof(kernel::xd3d::TextureHeader), kTypeTexture);
    sizes = address != 0 && title_writes_header ? render.AllocateGuestMemory(8, kLockAlignment) : 0;
    if (title_writes_header && sizes == 0) {
      render.FreeGuestMemory(address);
      address = 0;
    }
  });
  if (address == 0) {
    return 0;
  }
  const kernel::MemoryView view = GetDevice().GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel::xd3d::TextureHeader*>(address);
  if (title_writes_header) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::SetTextureHeader(type, width, height, depth, levels, usage,
                                                       format, kDefaultMipPacking, 0, 0, 0, address,
                                                       sizes, sizes + 4);
    lock.lock();
    render.FreeGuestMemory(sizes);
    if (!render.IsAttached()) {
      render.FreeGuestMemory(address);
      return 0;
    }
    info.levels = std::min<u32>(ReadFetch(*header).mip_max_level + 1, full);
  } else {
    xenos::TextureFetch fetch{};
    const TextureBlockInfo blocks = GetBlockInfo(format);
    fetch.type = xenos::FetchConstantType::kTexture;
    fetch.sign_x = static_cast<xenos::TextureSign>((format >> kSignShift) & 3);
    fetch.sign_y = static_cast<xenos::TextureSign>((format >> (kSignShift + 2)) & 3);
    fetch.sign_z = static_cast<xenos::TextureSign>((format >> (kSignShift + 4)) & 3);
    fetch.sign_w = static_cast<xenos::TextureSign>((format >> (kSignShift + 6)) & 3);
    fetch.pitch = rex::AlignUp(width, 32 * blocks.width) >> 5;
    fetch.tiled = IsTitleTiled(format) ? 1 : 0;
    fetch.format = GetTitleFormat(format);
    fetch.endianness = GetTitleEndian(format);
    fetch.stacked = info.dimension == TextureDimension::k2DArray ? 1 : 0;
    fetch.num_format = (format >> kNumFormatShift) & 1;
    fetch.swizzle = (format >> kSwizzleShift) & kSwizzleMask;
    fetch.mip_max_level = info.levels - 1;
    switch (info.dimension) {
      case TextureDimension::k3D:
        fetch.dimension = xenos::DataDimension::k3D;
        fetch.size_3d.width = width - 1;
        fetch.size_3d.height = height - 1;
        fetch.size_3d.depth = info.depth - 1;
        break;
      case TextureDimension::kCube:
        fetch.dimension = xenos::DataDimension::kCube;
        fetch.size_2d.width = width - 1;
        fetch.size_2d.height = height - 1;
        fetch.size_2d.stack_depth = kCubeFaces - 1;
        break;
      default:
        fetch.dimension = xenos::DataDimension::k2DOrStacked;
        fetch.size_2d.width = width - 1;
        fetch.size_2d.height = height - 1;
        fetch.size_2d.stack_depth = info.depth - 1;
        break;
    }
    const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
    for (size_t i = 0; i < words.size(); ++i) {
      header->fetch[i] = words[i];
    }
  }

  auto texture = std::make_unique<HostTexture>();
  texture->info = info;
  texture->format = GetNRIFormat(host_format);
  texture->title_address = address;
  texture->title_width = width;
  texture->title_height = height;
  texture->title_format = format;
  texture->bgra = bgra;
  texture->volume = IsVolume(info);
  texture->packed_mips = ReadFetch(*header).packed_mips != 0;
  if (!CreateHostResources(render.host, *texture, "texture", render.texture_generation)) {
    DestroyHostResources(render.frames, *texture, render.texture_generation);
    if (!render.host.IsLost()) {
      render.FreeGuestMemory(address);
      return 0;
    }
  }
  render.AddTexture(address, std::move(texture));
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return address;
}

HostTexture* TextureManager::Impl::CreateSurface(u32 title_surface, u32 width, u32 height,
                                                 u32 format, u32 multisample,
                                                 std::optional<u32> edram_base, i32 exponent_bias) {
  auto& render = owner.GetRenderDevice().GetImpl();
  bool bgra = false;
  const HostFormat base_format = GetHostFormat(format, bgra);
  if (base_format == HostFormat::kUnknown || IsBlockCompressed(base_format)) {
    REXGPU_WARN_ONCE(textures->unsupported_formats, format & kFormatMask,
                     "surface format {} (0x{:08X}) is not supported", format & kFormatMask, format);
    return nullptr;
  }
  TitleSurfaceInfo surface{.is_texture = false,
                           .address = 0,
                           .width = width,
                           .height = height,
                           .format = GetTitleFormat(format),
                           .sample_count = GetSampleCount(multisample),
                           .host_format = base_format,
                           .edram_base = edram_base,
                           .exponent_bias = exponent_bias,
                           .resolve_source = nullptr};
  owner.GetRenderDevice().GetPresentManager().GetImpl().EnsureFrameSize();
  Vec2 scale = owner.GetSurfaceScale(surface);
  LimitScale(width, height, render.host.GetMaxTextureSize(), scale.x, scale.y);
  const HostFormat host_format = GetAllowedHostFormat(owner.GetSurfaceFormat(surface), base_format);

  auto texture = std::make_unique<HostTexture>();
  texture->info.width = GetScaledSize(width, scale.x);
  texture->info.height = GetScaledSize(height, scale.y);
  texture->info.sample_count = SupportedSampleCount(owner.GetSurfaceSampleCount(surface),
                                                    render.host.GetSupportedSampleCounts());
  texture->info.format = host_format;
  texture->info.render_target = !IsDepth(host_format);
  texture->info.title_width = width;
  texture->info.title_height = height;
  texture->format = GetNRIFormat(host_format);
  texture->title_width = width;
  texture->title_height = height;
  texture->title_format = format;
  texture->bgra = bgra;
  texture->title_sample_count = surface.sample_count;
  texture->edram_base = surface.edram_base;
  texture->exponent_bias = exponent_bias;
  texture->scale_x = scale.x;
  texture->scale_y = scale.y;
  texture->scale_decided = true;
  texture->surface = true;

  if (title_surface != 0) {
    texture->title_surface = LoadTitleSurface(owner.GetDevice().GetMemory(), title_surface);
  }

  const auto title_words = texture->title_surface;
  HostTexture* const released = FindReleasedSurface(*texture);
  u32 address = released != nullptr ? released->title_address : 0;
  if (title_surface != 0) {
    address = title_surface;
    render.CancelDestroy(address);
  } else if (address != 0) {
    render.CancelDestroy(address);
    render.ResetResourceHeader(address, sizeof(kernel::xd3d::SurfaceHeader), kTypeSurface);
  } else {
    address = render.CreateResourceHeader(sizeof(kernel::xd3d::SurfaceHeader), kTypeSurface);
  }
  bool created = address != 0;
  if (created && released == nullptr &&
      !CreateHostResources(render.host, *texture, "surface", render.texture_generation)) {
    DestroyHostResources(render.frames, *texture, render.texture_generation);
    if (!render.host.IsLost()) {
      REXGPU_ERROR("Creating a surface of {} by {} with {} samples failed", texture->info.width,
                   texture->info.height, texture->info.sample_count);
      if (title_surface == 0) {
        render.FreeGuestMemory(address);
      }
      created = false;
    }
  }
  if (!created) {
    return nullptr;
  }

  if (released != nullptr) {
    textures->ResetTitleSurface(*released);
    // The copy of the stencil selects a sample by the count of the title.
    if (IsDepth(host_format) && released->title_sample_count != surface.sample_count) {
      CopyPendingResolvesFrom(*released);
    }
    released->released = false;
    released->exponent_bias = exponent_bias;
    released->title_sample_count = surface.sample_count;
    std::ranges::fill(released->dimension_textures, nullptr);
    texture.reset();
    if (released->title_address == 0) {
      const auto pooled = std::ranges::find_if(
          textures->pool, [released](const TextureManagerData::PooledTexture& entry) {
            return entry.texture.get() == released;
          });
      texture = std::move(pooled->texture);
      textures->pool.erase(pooled);
    }
  } else {
    textures->surfaces.push_back(texture.get());
  }
  HostTexture& result = released != nullptr ? *released : *texture;
  result.title_address = address;
  result.title_surface = title_words;
  if (title_words) {
    ++textures->title_surface_count;
    result.last_use = render.frames.GetSubmitValue();
  }
  HostTexture* const content_source = FindContentSource(result);
  if (released != nullptr && content_source != nullptr) {
    CopyPendingResolvesFrom(result);
  }
  result.content_source = content_source;
  result.content_serial = content_source != nullptr ? content_source->write_serial : 0;
  result.takes_content = content_source != nullptr ||
                         (released == nullptr && result.edram_base && !IsDepth(result.info.format));

  if (texture != nullptr) {
    render.AddTexture(address, std::move(texture));
  }
  owner.GetRenderDevice().GetStateManager().GetImpl().targets_dirty = true;
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return &result;
}

void TextureManager::Impl::ResetSurface(u32 address, u32 width, u32 height, u32 format,
                                        u32 multisample) {
  auto& render = owner.GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  const auto find = [&render, address]() -> HostTexture* {
    HostTexture* const found =
        render.IsRunning() && address != 0 ? render.FindTexture(address) : nullptr;
    return found != nullptr && found->surface && !IsTitleHeader(*found) && !found->released
               ? found
               : nullptr;
  };
  HostTexture* surface = find();
  if (surface == nullptr) {
    return;
  }
  width = width != 0 ? width : surface->title_width;
  height = height != 0 ? height : surface->title_height;
  format = format != 0 ? format : surface->title_format;
  if (width == surface->title_width && height == surface->title_height &&
      format == surface->title_format &&
      GetSampleCount(multisample) == surface->title_sample_count) {
    return;
  }
  bool bgra = false;
  const HostFormat base_format = GetHostFormat(format, bgra);
  if (base_format == HostFormat::kUnknown || IsBlockCompressed(base_format)) {
    REXGPU_WARN_ONCE(textures->unsupported_formats, format & kFormatMask,
                     "surface format {} (0x{:08X}) is not supported", format & kFormatMask, format);
    return;
  }
  // Can run a function of the title, called without the lock.
  lock.unlock();
  const u32 tiles = owner.GetSurfaceSize(width, height, format, multisample);
  lock.lock();
  surface = find();
  if (surface == nullptr) {
    return;
  }

  // The other surfaces and the textures take the old content before it is destroyed.
  for (HostTexture* other : textures->surfaces) {
    if (other->content_source == surface ||
        (other != surface && other->takes_content && HasSamePlace(*other, *surface))) {
      CopyStartContent(*other);
      other->content_source = nullptr;
    }
  }
  CopyPendingResolvesFrom(*surface);

  const TitleSurfaceInfo info{.is_texture = false,
                              .address = address,
                              .width = width,
                              .height = height,
                              .format = GetTitleFormat(format),
                              .sample_count = GetSampleCount(multisample),
                              .host_format = base_format,
                              .edram_base = surface->edram_base,
                              .exponent_bias = surface->exponent_bias,
                              .resolve_source = nullptr};
  Vec2 scale = owner.GetSurfaceScale(info);
  LimitScale(width, height, render.host.GetMaxTextureSize(), scale.x, scale.y);
  const HostFormat host_format = GetAllowedHostFormat(owner.GetSurfaceFormat(info), base_format);

  surface->info.render_target = !IsDepth(host_format);
  surface->info.title_width = width;
  surface->info.title_height = height;
  surface->title_width = width;
  surface->title_height = height;
  surface->title_format = format;
  surface->title_sample_count = info.sample_count;
  surface->bgra = bgra;
  surface->takes_content = false;
  surface->content_source = nullptr;
  surface->write_serial = 0;
  RecreateHostResources(render.host, render.frames, *surface, scale.x, scale.y, host_format,
                        SupportedSampleCount(owner.GetSurfaceSampleCount(info),
                                             render.host.GetSupportedSampleCounts()),
                        render.texture_generation);

  auto* header =
      render.owner.GetMemory().GetView().TranslateVirtual<kernel::xd3d::SurfaceHeader*>(address);
  FillSurfaceHeader(*header, width, height, format);
  header->surface_info = (multisample & 3) << kMultisampleShift;
  header->size = tiles * kEdramTileBytes;
  StateManager::Impl& states = owner.GetRenderDevice().GetStateManager().GetImpl();
  states.targets_dirty = true;
  states.viewport_dirty = true;
}

u32 TextureManager::CreateSurface(u32 width, u32 height, u32 format, u32 multisample,
                                  u32 parameters) {
  auto& render = GetRenderDevice().GetImpl();
  if (width == 0 || height == 0) {
    return 0;
  }
  // Can run a function of the title, called without the lock.
  const u32 tiles = GetSurfaceSize(width, height, format, multisample);
  std::lock_guard lock(render.mutex);
  if (!render.IsAttached()) {
    return 0;
  }
  std::optional<u32> edram_base;
  i32 exponent_bias = 0;
  // The base, the hierarchical Z base and the color exponent bias of the title.
  const be_u32* values =
      parameters != 0
          ? GetDevice().GetMemory().GetView().TryTranslateVirtual<const be_u32*>(parameters)
          : nullptr;
  if (values != nullptr) {
    edram_base = values[0] & kEdramBaseMask;
    bool bgra = false;
    exponent_bias = IsDepth(GetHostFormat(format, bgra)) ? 0 : static_cast<i32>(u32{values[2]});
  }
  const HostTexture* created = nullptr;
  render.AllocateOrReclaim([&] {
    created =
        GetImpl().CreateSurface(0, width, height, format, multisample, edram_base, exponent_bias);
  });
  if (created == nullptr) {
    return 0;
  }
  const u32 address = created->title_address;
  const kernel::MemoryView view = GetDevice().GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel::xd3d::SurfaceHeader*>(address);
  FillSurfaceHeader(*header, width, height, format);
  header->surface_info = (multisample & 3) << kMultisampleShift;
  header->size = tiles * kEdramTileBytes;
  header->depth_info =
      edram_base.value_or(0) |
      ((static_cast<u32>(exponent_bias) << kExponentBiasShift) & kExponentBiasMask);
  return address;
}

u32 TextureManager::GetSurfaceSize(u32 width, u32 height, u32 format, u32 multisample) {
  if (GetDevice().HasOriginal("XGSurfaceSize")) {
    return kernel::xd3d::TextureManagerBase::GetSurfaceSize(width, height, format, multisample);
  }
  const u32 samples_x = multisample >= 2 ? 2 : 1;
  const u32 samples_y = multisample >= 1 ? 2 : 1;
  const u32 columns = (width * samples_x + kEdramTileWidth - 1) / kEdramTileWidth;
  const u32 rows = (height * samples_y + kEdramTileHeight - 1) / kEdramTileHeight;
  return columns * rows * (Has64BitSamples(format) ? 2 : 1);
}

void TextureManager::LockSurface(u32 surface, MappedPtr<kernel::xd3d::LockedRect> locked,
                                 MappedPtr<const kernel::xd3d::Rect> rect, u32 flags) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !locked) {
    return;
  }
  HostTexture* entry = render.FindTexture(surface);
  if (entry == nullptr) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::LockSurface(surface, locked, rect,
                                                  flags | kLockNoGPUCacheInvalidation);
    return;
  }
  locked->pitch = 0;
  locked->bits = 0;
  if (!IsLevelSurface(*entry)) {
    REXGPU_WARN_FIRST(1, "Locking a render target is not supported");
    return;
  }
  const auto* header =
      GetDevice().GetMemory().GetView().TranslateVirtual<const kernel::xd3d::SurfaceHeader*>(
          surface);
  HostTexture* texture = nullptr;
  LevelLayout layout;
  u32 address = 0;
  render.AllocateOrReclaim([&] {
    texture = render.FindTexture(header->surface_info);
    address = texture != nullptr
                  ? GetLockAddress(render, *texture, header->depth_info >> kLevelShift,
                                   (header->depth_info >> kLayerShift) & kLayerMask, flags, layout)
                  : 0;
  });
  if (address == 0) {
    return;
  }
  if (rect) {
    address +=
        GetLockOffset(texture->title_format, layout, static_cast<u32>(std::max<i32>(rect->left, 0)),
                      static_cast<u32>(std::max<i32>(rect->top, 0)), 0);
  }
  locked->pitch = static_cast<i32>(layout.row_pitch);
  locked->bits = address;
}

void TextureManager::LockRect(u32 texture, u32 level, MappedPtr<kernel::xd3d::LockedRect> locked,
                              MappedPtr<const kernel::xd3d::Rect> rect, u32 flags) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !locked) {
    return;
  }
  HostTexture* entry = render.FindTexture(texture);
  if (entry == nullptr || entry->from_title_header) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::LockRect(texture, level, locked, rect,
                                               flags | kLockNoGPUCacheInvalidation);
    return;
  }
  locked->pitch = 0;
  locked->bits = 0;
  LevelLayout layout;
  u32 address = 0;
  render.AllocateOrReclaim([&] {
    entry = render.FindTexture(texture);
    address = entry != nullptr ? GetLockAddress(render, *entry, level, 0, flags, layout) : 0;
  });
  if (address == 0) {
    return;
  }
  if (rect) {
    address +=
        GetLockOffset(entry->title_format, layout, static_cast<u32>(std::max<i32>(rect->left, 0)),
                      static_cast<u32>(std::max<i32>(rect->top, 0)), 0);
  }
  locked->pitch = static_cast<i32>(layout.row_pitch);
  locked->bits = address;
}

void TextureManager::LockBox(u32 texture, u32 level, MappedPtr<kernel::xd3d::LockedBox> locked,
                             MappedPtr<const kernel::xd3d::Box> box, u32 flags) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !locked) {
    return;
  }
  HostTexture* entry = render.FindTexture(texture);
  if (entry == nullptr || entry->from_title_header) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::LockBox(texture, level, locked, box,
                                              flags | kLockNoGPUCacheInvalidation);
    return;
  }
  locked->row_pitch = 0;
  locked->slice_pitch = 0;
  locked->bits = 0;
  LevelLayout layout;
  u32 address = 0;
  render.AllocateOrReclaim([&] {
    entry = render.FindTexture(texture);
    address = entry != nullptr ? GetLockAddress(render, *entry, level, 0, flags, layout) : 0;
  });
  if (address == 0) {
    return;
  }
  if (box) {
    address += GetLockOffset(entry->title_format, layout, box->left, box->top, box->front);
  }
  locked->row_pitch = static_cast<i32>(layout.row_pitch);
  locked->slice_pitch = static_cast<i32>(layout.slice_pitch);
  locked->bits = address;
}

u32 TextureManager::GetSurfaceLevel(u32 texture, u32 level) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached()) {
    return 0;
  }
  HostTexture* parent = render.FindTexture(texture);
  if (parent == nullptr || parent->from_title_header) {
    lock.unlock();
    return kernel::xd3d::TextureManagerBase::GetSurfaceLevel(texture, level);
  }
  if (level >= parent->info.levels) {
    return 0;
  }
  u32 address = 0;
  render.AllocateOrReclaim([&] {
    parent = render.FindTexture(texture);
    address = parent != nullptr
                  ? render.CreateResourceHeader(sizeof(kernel::xd3d::SurfaceHeader), kTypeSurface)
                  : 0;
  });
  if (address == 0) {
    return 0;
  }
  const kernel::MemoryView view = GetDevice().GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel::xd3d::SurfaceHeader*>(address);
  header->resource.common = kTypeSurface | kLevelSurfaceFlag;
  header->surface_info = texture;
  header->depth_info = level << kLevelShift;
  const u32 width = GetLevelSize(parent->title_width, level);
  const u32 height = GetLevelSize(parent->title_height, level);
  FillSurfaceHeader(*header, width, height, parent->title_format);

  auto surface = std::make_unique<HostTexture>();
  surface->info = parent->info;
  surface->title_address = address;
  surface->title_width = width;
  surface->title_height = height;
  surface->title_format = parent->title_format;
  surface->surface = true;
  render.AddTexture(address, std::move(surface));
  auto* resource = view.TranslateVirtual<kernel::xd3d::ResourceHeader*>(texture);
  resource->reference_count = resource->reference_count + 1;
  return address;
}

void TextureManager::GetSurfaceDesc(u32 surface, MappedPtr<kernel::xd3d::SurfaceDesc> info) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !info) {
    return;
  }
  const HostTexture* entry = render.FindTexture(surface);
  if (entry == nullptr) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::GetSurfaceDesc(surface, info);
    return;
  }
  const auto* header =
      GetDevice().GetMemory().GetView().TranslateVirtual<const kernel::xd3d::SurfaceHeader*>(
          surface);
  info->format = entry->title_format;
  info->type = kTypeSurface;
  info->usage = 0;
  info->pool = 0;
  info->multisample_type =
      IsLevelSurface(*entry) ? 0 : (header->surface_info >> kMultisampleShift) & 3;
  info->multisample_quality = 0;
  info->width = entry->title_width;
  info->height = entry->title_height;
}

void TextureManager::GetLevelDesc(u32 texture, u32 level,
                                  MappedPtr<kernel::xd3d::SurfaceDesc> info) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !info) {
    return;
  }
  const HostTexture* entry = render.FindTexture(texture);
  if (entry == nullptr || entry->from_title_header) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::GetLevelDesc(texture, level, info);
    return;
  }
  info->format = entry->title_format;
  info->type = kTypeSurface;
  info->usage = 0;
  info->pool = 0;
  info->multisample_type = 0;
  info->multisample_quality = 0;
  info->width = GetLevelSize(entry->title_width, level);
  info->height = GetLevelSize(entry->title_height, level);
}

void TextureManager::GetVolumeLevelDesc(u32 texture, u32 level,
                                        MappedPtr<kernel::xd3d::VolumeDesc> info) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached() || !info) {
    return;
  }
  const HostTexture* entry = render.FindTexture(texture);
  if (entry == nullptr || entry->from_title_header) {
    lock.unlock();
    kernel::xd3d::TextureManagerBase::GetVolumeLevelDesc(texture, level, info);
    return;
  }
  info->format = entry->title_format;
  info->type = kTypeVolumeTexture;
  info->usage = 0;
  info->pool = 0;
  info->width = GetLevelSize(entry->title_width, level);
  info->height = GetLevelSize(entry->title_height, level);
  info->depth = GetLevelSize(entry->info.depth, level);
}

void TextureManager::OnDetachTitle() {
  auto& render = GetRenderDevice().GetImpl();
  if (!render.abandoned) {
    std::lock_guard lock(render.mutex);
    Impl& impl = GetImpl();
    for (HostTexture* surface : impl.textures->surfaces) {
      impl.textures->ResetTitleSurface(*surface);
    }
    impl.textures->surfaces.clear();
    impl.textures->textures_by_layout.clear();
    impl.textures->loads.clear();
    if (render.host.IsCreated()) {
      for (const auto& [address, texture] : render.textures) {
        DestroyHostResources(render.frames, *texture, render.texture_generation);
      }
      for (const auto& texture : impl.textures->project_textures) {
        DestroyHostResources(render.frames, *texture, render.texture_generation);
      }
      for (TextureManagerData::PooledTexture& entry : impl.textures->pool) {
        DestroyHostResources(render.frames, *entry.texture, render.texture_generation);
      }
      impl.textures->project_textures.clear();
      impl.textures->pool.clear();
    }
  }
  kernel::xd3d::TextureManagerBase::OnDetachTitle();
}

}  // namespace rex::gpu::xd3d
