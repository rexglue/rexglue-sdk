/**
 * @file        gpu/xd3d/constant_buffer.cpp
 * @brief       The float constant blocks and the shared constant block of a draw
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kFloatCount = 256 * 4;
constexpr u32 kFloatBlockBytes = kFloatCount * sizeof(f32);
constexpr u32 kConstantAlignment = 256;
constexpr u32 kDirtyGroupWords = 16;
constexpr u32 kSharedTableSlots = 32;
constexpr u32 kTable2D = 0;
constexpr u32 kTable3D = 1;
constexpr u32 kTableCube = 2;
constexpr u32 kTableSampler = 3;
constexpr f32 kLODBiasSteps = 32.0f;
// Red, green, blue and alpha in this order, with the gamma sign mode for the colors.
constexpr u32 kGammaView = (0x688u << kSwizzleShift) | (0x3Fu << kSignShift);
constexpr f32 kNoValueLimit = -std::numeric_limits<f32>::infinity();
// The scale, the offset and the limit of each component of a slot, in this order.
using ValueRows = std::array<f32, 12>;
constexpr ValueRows kIdentityValueRows = {
    1.0f,  1.0f,  1.0f,          1.0f,          -0.0f,         -0.0f,
    -0.0f, -0.0f, kNoValueLimit, kNoValueLimit, kNoValueLimit, kNoValueLimit};
static_assert(sizeof(ValueRows) == kTextureValueSlotBytes);

struct ByteRange {
  u32 offset = 0;
  u32 size = 0;
};

struct ConstantOffsets {
  u32 booleans = kernel::xd3d::kNoOffset;
  u32 half_pixel = kernel::xd3d::kNoOffset;
  u32 half_pixel_size = kernel::xd3d::kNoOffset;
  u32 alpha_reference = kernel::xd3d::kNoOffset;
  u32 alpha_function = kernel::xd3d::kNoOffset;
  u32 vertex_index_offset = kernel::xd3d::kNoOffset;
  u32 vertex_index_min = kernel::xd3d::kNoOffset;
  u32 vertex_index_max = kernel::xd3d::kNoOffset;
  u32 texture_fetch = kernel::xd3d::kNoOffset;
  u32 point_size = kernel::xd3d::kNoOffset;
  u32 point_size_min = kernel::xd3d::kNoOffset;
  u32 point_size_max = kernel::xd3d::kNoOffset;
  u32 loop_constants = kernel::xd3d::kNoOffset;
  u32 position_scale = kernel::xd3d::kNoOffset;
  u32 position_offset = kernel::xd3d::kNoOffset;
  u32 vertex_elements = kernel::xd3d::kNoOffset;
  u32 vertex_input_types = kernel::xd3d::kNoOffset;
  u32 pixel_scale_inv = kernel::xd3d::kNoOffset;
  u32 alpha_to_coverage = kernel::xd3d::kNoOffset;
  u32 clip_plane_cull_only = kernel::xd3d::kNoOffset;
  u32 clip_planes = kernel::xd3d::kNoOffset;
  u32 texture_values = kernel::xd3d::kNoOffset;
  u32 texture_value_slots = 0;            // that the value rows hold
  std::vector<ByteRange> project_ranges;  // of the members that the project added
};

struct RawBufferView {
  const nri::Buffer* buffer = nullptr;
  u64 list_number = 0;
  u32 slot = 0;
};

struct FloatBlock {
  std::array<u32, kFloatCount> words{};
  UploadAllocation upload;
  u64 list_number = 0;
};

struct CachedSampler {
  const HostTexture* texture = nullptr;
  u32 texture_slot = 0;
  std::array<u32, 6> fetch{};
  u64 pixel_shader_hash = 0;
  i32 anisotropy = 0;
  bool fetch_constant_slot = false;
  // The words of the fetch constant with the clamp modes and the LOD bias that the shader reads.
  u32 dword_0 = 0;
  u32 dword_4 = 0;
  u32 index = 0;
};

// The value rows of a slot and what they were given from.
struct CachedValueRows {
  std::array<u32, 6> fetch{};  // the fields that the rows are given from
  u32 view_format = 0;
  nri::Format format = nri::Format::UNKNOWN;
  i32 exponent = 0;
  bool holds_numbers = false;
  bool fetch_constant = false;
  bool has_source = false;  // false for a slot without a texture of the title
  ValueRows rows = kIdentityValueRows;
};

// The values of the slots that each draw compares with those of the last draw.
struct TextureSlotInputs {
  using Fetch = std::array<u32, 6>;
  std::array<Fetch, kernel::xd3d::kTextureCount> fetches{};  // in the byte order of the title
  std::array<TextureSlotBinding, kernel::xd3d::kTextureCount> bindings{};
  u64 binding_serial = 0;
  u32 bound = 0;  // bit n is set for a slot with a texture
};
static_assert(sizeof(TextureSlotInputs::fetches) ==
              sizeof(kernel::xd3d::DeviceConstants::texture_fetch));

// The texture that each table of a slot samples, null for a table without one.
using SampledTextures = std::array<HostTexture*, 3>;

constexpr u32 kBooleanCount = 8;
constexpr u32 kLoopCount = 32;
static_assert(sizeof(kernel::xd3d::DeviceConstants) -
                  offsetof(kernel::xd3d::DeviceConstants, vertex_bools) ==
              (kBooleanCount + kLoopCount) * sizeof(u32));

struct DrawTextureSlots {
  u64 vertex_shader_hash = 0;
  u64 pixel_shader_hash = 0;
  u32 vertex_buffer_inputs = 0;  // of the vertex shader
  // Bit n is set for a slot that a shader reads by the fetch constant method or as a cube.
  u32 fetch_constant = 0;
  u32 cube = 0;
};

}  // namespace

struct ConstantBufferData {
  const xenos::ShaderLayoutConstant* layout = nullptr;
  ConstantOffsets offsets;
  // The constants of the renderer and of the project, kept between draws.
  std::vector<std::byte> shared;
  TextureSlotInputs slot_inputs;
  std::array<SampledTextures, kernel::xd3d::kTextureCount> sampled{};
  // Bit n is set for a slot whose constants a draw writes again.
  u32 dirty_slots = 0;
  u64 texture_generation = 0;
  i32 anisotropy = 0;
  bool prepare_textures = true;
  u64 prepared_list_number = 0;
  u64 prepared_transition_count = 0;
  // The booleans and loops that shared holds, in the byte order of the title.
  std::array<u32, kBooleanCount + kLoopCount> integers{};
  bool integers_written = false;
  u64 state_serial = 0;                  // of the state that shared holds
  i32 vertex_index_offset = 0;           // that shared holds
  std::vector<std::byte> project_bytes;  // of the project ranges, from before its last call
  bool upload_stale = false;             // set when shared changed after the last upload
  UploadAllocation shared_upload;
  u64 shared_list_number = 0;
  // Raised when a change needs a new call of FillSharedConstants.
  u64 change_serial = 1;
  // Each as it was before the call of FillSharedConstants that filled the upload.
  u64 uploaded_change_serial = 0;
  u64 uploaded_texture_generation = 0;
  u64 uploaded_input_serial = 0;
  std::array<FloatBlock, 2> floats;
  RawBufferView raw_view;
  std::array<CachedSampler, kernel::xd3d::kTextureCount> samplers;
  std::array<CachedValueRows, kernel::xd3d::kTextureCount> value_rows;
  DrawTextureSlots texture_slots;
};

void DataDeleter::operator()(ConstantBufferData* manager_data) const {
  delete manager_data;
}

DataPtr<ConstantBufferData> CreateConstantBufferData() {
  return DataPtr<ConstantBufferData>(new ConstantBufferData());
}

namespace {

ConstantOffsets FindOffsets(const xenos::ShaderLayout& layout) {
  ConstantOffsets offsets;
  const std::pair<std::string_view, u32 ConstantOffsets::*> names[] = {
      {"g_BooleansArray", &ConstantOffsets::booleans},
      {"g_HalfPixelOffset", &ConstantOffsets::half_pixel},
      {"g_AlphaTestReference", &ConstantOffsets::alpha_reference},
      {"g_AlphaTestFunction", &ConstantOffsets::alpha_function},
      {"g_VertexIndexOffset", &ConstantOffsets::vertex_index_offset},
      {"g_VertexIndexMin", &ConstantOffsets::vertex_index_min},
      {"g_VertexIndexMax", &ConstantOffsets::vertex_index_max},
      {"g_TextureFetchConstants", &ConstantOffsets::texture_fetch},
      {"g_PointSize", &ConstantOffsets::point_size},
      {"g_PointSizeMin", &ConstantOffsets::point_size_min},
      {"g_PointSizeMax", &ConstantOffsets::point_size_max},
      {"g_LoopConstants", &ConstantOffsets::loop_constants},
      {"g_PositionScale", &ConstantOffsets::position_scale},
      {"g_PositionOffset", &ConstantOffsets::position_offset},
      {"g_VertexElements", &ConstantOffsets::vertex_elements},
      {"g_VertexInputTypes", &ConstantOffsets::vertex_input_types},
      {"g_PixelScaleInv", &ConstantOffsets::pixel_scale_inv},
      {"g_AlphaToCoverage", &ConstantOffsets::alpha_to_coverage},
      {"g_ClipPlaneCullOnly", &ConstantOffsets::clip_plane_cull_only},
      {"g_ClipPlanes", &ConstantOffsets::clip_planes},
      {"g_HalfPixelSize", &ConstantOffsets::half_pixel_size},
      {"g_TextureValues", &ConstantOffsets::texture_values},
  };
  std::vector<ByteRange> added;
  for (const xenos::ShaderLayoutConstant& constant : layout.constants) {
    const bool fits = u64{constant.offset} + constant.size <= layout.shared_constants_size;
    const auto* const found = std::ranges::find(
        names, constant.name, &std::pair<std::string_view, u32 ConstantOffsets::*>::first);
    if (found == std::end(names)) {
      if (fits) {
        added.push_back({constant.offset, constant.size});
      }
    } else if (fits) {
      offsets.*(found->second) = constant.offset;
    }
  }
  offsets.texture_value_slots = GetTextureValueSlots(layout);
  std::ranges::sort(added, {}, &ByteRange::offset);
  for (const ByteRange& range : added) {
    std::vector<ByteRange>& merged = offsets.project_ranges;
    if (!merged.empty() && range.offset <= merged.back().offset + merged.back().size) {
      ByteRange& last = merged.back();
      last.size = std::max(last.size, range.offset + range.size - last.offset);
    } else {
      merged.push_back(range);
    }
  }
  return offsets;
}

template <size_t Size>
bool HasEqualBlock(const std::byte* first, const std::byte* second) {
  u64 difference = 0;
  for (size_t i = 0; i < Size; i += sizeof(u64)) {
    u64 first_word = 0;
    u64 second_word = 0;
    std::memcpy(&first_word, first + i, sizeof(u64));
    std::memcpy(&second_word, second + i, sizeof(u64));
    difference |= first_word ^ second_word;
  }
  return difference == 0;
}

// The size is at least one block. The last block can overlap the one before it.
template <size_t Size>
bool HasEqualBlocks(const std::byte* first, const std::byte* second, size_t size) {
  const size_t last = size - Size;
  for (size_t offset = 0; offset < last; offset += Size) {
    if (!HasEqualBlock<Size>(first + offset, second + offset)) {
      return false;
    }
  }
  return HasEqualBlock<Size>(first + last, second + last);
}

}  // namespace

bool HasEqualBytes(std::span<const std::byte> first, std::span<const std::byte> second) {
  constexpr size_t kSmallBlock = 64;
  constexpr size_t kLargeBlock = 256;
  const size_t size = first.size();
  if (second.size() != size) {
    return false;
  }
  if (size >= kLargeBlock) {
    return HasEqualBlocks<kLargeBlock>(first.data(), second.data(), size);
  }
  if (size >= kSmallBlock) {
    return HasEqualBlocks<kSmallBlock>(first.data(), second.data(), size);
  }
  return std::memcmp(first.data(), second.data(), size) == 0;
}

namespace {

// Returns true when the bytes of the block changed.
template <typename T>
bool WriteConstant(std::vector<std::byte>& block, u32 offset, const T& value) {
  const auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
  if (offset == kernel::xd3d::kNoOffset || u64{offset} + sizeof(T) > block.size() ||
      std::memcmp(block.data() + offset, bytes.data(), sizeof(T)) == 0) {
    return false;
  }
  std::memcpy(block.data() + offset, bytes.data(), sizeof(T));
  return true;
}

void CopyFloats(u32* destination, const be_f32* source, u32 count) {
  const auto* words = reinterpret_cast<const u32*>(source);
  for (u32 i = 0; i < count; ++i) {
    destination[i] = rex::byte_swap(words[i]);
  }
}

// Returns true when the block changed.
__attribute__((noinline)) bool CopyAllFloats(FloatBlock& block, const be_f32* source) {
  std::array<u32, kFloatCount> words{};
  CopyFloats(words.data(), source, kFloatCount);
  if (block.words == words) {
    return false;
  }
  block.words = words;
  return true;
}

union TitleFormat {
  u32 value;
  struct {
    u32 format : 6;
    u32 endian : 2;
    u32 tiled : 1;
    u32 signs : 8;
    u32 num_format : 1;
    u32 swizzle : 12;
  };
};

bool HasGammaColors(const be_u32 (&fetch)[6]) {
  constexpr nri::Format kColor = nri::Format::RGBA8_UNORM;
  const u32 title_format =
      (((u32{fetch[0]} >> 2) & 0xFF) << kSignShift) | ((u32{fetch[3]} & 0x1FFF) << kNumFormatShift);
  return GetLinearFormat(title_format, kColor) != kColor;
}

bool HasTextureSize(const xenos::TextureFetch& fetch, TextureDimension dimension) {
  if (fetch.type != xenos::FetchConstantType::kTexture) {
    return false;
  }
  switch (dimension) {
    case TextureDimension::k3D:
      return fetch.dimension == xenos::DataDimension::k3D;
    case TextureDimension::kCube:
      return fetch.dimension == xenos::DataDimension::kCube;
    default:
      return fetch.dimension == xenos::DataDimension::k2DOrStacked &&
             (fetch.stacked != 0) == (dimension == TextureDimension::k2DArray);
  }
}

xenos::TextureFetch BuildTextureFetch(const HostTexture& texture, u32 title_format,
                                      xenos::TextureFetch fetch, bool selected_by_project) {
  const bool keeps_size = texture.info.title_width == 0 && texture.info.title_height == 0 &&
                          HasTextureSize(fetch, texture.info.dimension);
  fetch.type = xenos::FetchConstantType::kTexture;
  if (title_format != 0) {
    const TitleFormat format{title_format};
    fetch.format = static_cast<xenos::TextureFormat>(u32{format.format});
    if (selected_by_project || !texture.from_title_header) {
      fetch.dword_0 = (fetch.dword_0 & ~(0xFFu << 2)) | (u32{format.signs} << 2);
      fetch.num_format = format.num_format;
    }
    fetch.swizzle = format.swizzle;
  }
  if (texture.linear_content) {
    constexpr u32 kSignMask = 3;
    for (u32 shift = 2; shift < 10; shift += 2) {
      if (((fetch.dword_0 >> shift) & kSignMask) == static_cast<u32>(xenos::TextureSign::kGamma)) {
        fetch.dword_0 &= ~(kSignMask << shift);
      }
    }
  }
  if (keeps_size) {
    return fetch;
  }
  const u32 width = texture.title_width != 0 ? texture.title_width : texture.info.width;
  const u32 height = texture.title_height != 0 ? texture.title_height : texture.info.height;
  const u32 last_layer = std::max(texture.info.depth, 1u) - 1;
  if (texture.info.dimension == TextureDimension::k3D) {
    fetch.dimension = xenos::DataDimension::k3D;
    fetch.size_3d.width = width - 1;
    fetch.size_3d.height = height - 1;
    fetch.size_3d.depth = last_layer;
    return fetch;
  }
  fetch.dimension = xenos::DataDimension::k2DOrStacked;
  fetch.stacked = 0;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.size_2d.stack_depth = 0;
  if (texture.info.dimension == TextureDimension::kCube) {
    fetch.dimension = xenos::DataDimension::kCube;
    fetch.size_2d.stack_depth = 5;
  } else if (texture.info.dimension == TextureDimension::k2DArray) {
    fetch.stacked = 1;
    fetch.size_2d.stack_depth = last_layer;
  }
  return fetch;
}

DrawTextureSlots FindTextureSlots(const xenos::ShaderCache* cache, u64 vertex_shader_hash,
                                  u64 pixel_shader_hash) {
  DrawTextureSlots slots{.vertex_shader_hash = vertex_shader_hash,
                         .pixel_shader_hash = pixel_shader_hash};
  for (const u64 hash : {vertex_shader_hash, pixel_shader_hash}) {
    if (const xenos::ShaderCacheEntry* entry =
            cache != nullptr ? cache->FindEntry(hash) : nullptr) {
      slots.fetch_constant |= entry->fetch_constant_textures;
      slots.cube |= entry->cube_textures;
      if (hash == vertex_shader_hash) {
        slots.vertex_buffer_inputs = entry->vertex_buffer_inputs;
      }
    }
  }
  return slots;
}

// True when a draw can sample each texture without a copy, a clear or a transition.
bool AreReadyForSampling(const SampledTextures& sampled) {
  return std::ranges::all_of(sampled, [](const HostTexture* texture) {
    return texture == nullptr ||
           (texture->slot != 0 && !texture->content_undefined && !texture->takes_content &&
            texture->state.layout == kStateShaderRead.layout);
  });
}

// Returns the slots whose inputs changed.
u32 CompareTextureSlots(const kernel::xd3d::DeviceConstants& guest,
                        const std::array<TextureSlotBinding, kernel::xd3d::kTextureCount>& bindings,
                        u64 binding_serial, TextureSlotInputs& inputs) {
  if (std::exchange(inputs.binding_serial, binding_serial) == binding_serial &&
      HasEqualBytes(std::as_bytes(std::span(guest.texture_fetch)),
                    std::as_bytes(std::span(inputs.fetches)))) {
    return 0;
  }
  using FetchWords = std::array<u64, sizeof(TextureSlotInputs::Fetch) / sizeof(u64)>;
  using BindingWords = std::array<u64, sizeof(TextureSlotBinding) / sizeof(u64)>;
  u32 changed = 0;
  for (u32 slot = 0; slot < kernel::xd3d::kTextureCount; ++slot) {
    TextureSlotInputs::Fetch fetch;
    std::memcpy(fetch.data(), guest.texture_fetch[slot], sizeof(fetch));
    const auto fetch_words = std::bit_cast<FetchWords>(fetch);
    const auto last_fetch_words = std::bit_cast<FetchWords>(inputs.fetches[slot]);
    const auto binding_words = std::bit_cast<BindingWords>(bindings[slot]);
    const auto last_binding_words = std::bit_cast<BindingWords>(inputs.bindings[slot]);
    u64 difference = 0;
    for (size_t i = 0; i < fetch_words.size(); ++i) {
      difference |= fetch_words[i] ^ last_fetch_words[i];
    }
    for (size_t i = 0; i < binding_words.size(); ++i) {
      difference |= binding_words[i] ^ last_binding_words[i];
    }
    changed |= static_cast<u32>(difference != 0) << slot;
  }
  for (u32 left = changed; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    std::memcpy(inputs.fetches[slot].data(), guest.texture_fetch[slot],
                sizeof(TextureSlotInputs::Fetch));
    inputs.bindings[slot] = bindings[slot];
    inputs.bound = (inputs.bound & ~(1u << slot)) |
                   (static_cast<u32>(bindings[slot].texture != nullptr) << slot);
  }
  return changed;
}

u32 GetAnisotropy(xenos::AnisoFilter filter) {
  const u32 value = static_cast<u32>(filter);
  return value >= 1 && value <= 5 ? 1u << (value - 1) : 1u;
}

}  // namespace

DrawManager::Impl::ConstantsUpdate DrawManager::Impl::UpdateSharedConstants(
    const StateManager::Impl& states, TextureManager::Impl& textures, ShaderManager::Impl& shaders,
    const DrawCallState& state, const kernel::xd3d::DeviceConstants* guest,
    const kernel::xd3d::DeviceRegisters* registers, f32 scale_x, f32 scale_y, bool apply_transform,
    const std::array<u64, 2>& selected_shaders, u64 state_serial) {
  RenderDevice& device = owner.GetRenderDevice();
  RenderDevice::Impl& rs = device.GetImpl();
  if (constants == nullptr || guest == nullptr || registers == nullptr) {
    return ConstantsUpdate::kFailed;
  }
  ConstantBufferData& manager_data = *constants;

  const xenos::ShaderLayout& layout = shaders.GetLayout();
  if (manager_data.layout != layout.constants.data()) {
    manager_data.layout = layout.constants.data();
    manager_data.offsets = FindOffsets(layout);
    size_t project_size = 0;
    for (const ByteRange& range : manager_data.offsets.project_ranges) {
      project_size += range.size;
    }
    manager_data.project_bytes.resize(project_size);
    manager_data.shared_upload = {};
    manager_data.texture_slots = {};
  }
  const auto read_generation = [&rs] {
    return rs.texture_generation.load(std::memory_order_relaxed);
  };
  u32 bound_slots = 0;
  const auto compare_slots = [&] {
    const u32 changed = CompareTextureSlots(*guest, states.slot_bindings,
                                            states.slot_binding_serial, manager_data.slot_inputs);
    bound_slots = manager_data.slot_inputs.bound;
    manager_data.dirty_slots |= changed;
    if (changed != 0) {
      ++manager_data.change_serial;
    }
  };
  compare_slots();
  const u64 generation_before_copies = read_generation();
  const u32 table_slots = layout.texture_slot_count;
  const u32 used_slots =
      std::min(std::min(table_slots, kSharedTableSlots), kernel::xd3d::kTextureCount);
  const u32 used_mask = (1u << used_slots) - 1;
  const i32 anisotropy = rs.graphics != nullptr ? rs.graphics->anisotropy.Get() : 0;
  const auto requires_preparation = [&rs, &manager_data](CommandList& list) {
    return manager_data.prepare_textures ||
           manager_data.prepared_list_number != rs.frames.GetListNumber() ||
           manager_data.prepared_transition_count != list.GetTransitionCount();
  };
  const auto is_uploaded = [&rs, &states, &manager_data](u64 generation) {
    return manager_data.uploaded_change_serial == manager_data.change_serial &&
           manager_data.uploaded_texture_generation == generation &&
           manager_data.uploaded_input_serial == states.draw_input_serial &&
           manager_data.shared_upload.memory != nullptr &&
           manager_data.shared_list_number == rs.frames.GetListNumber();
  };
  const auto has_equal_inputs = [&] {
    if (constants_dirty || manager_data.state_serial != state_serial ||
        manager_data.texture_generation != generation_before_copies ||
        (manager_data.dirty_slots & used_mask) != 0 || manager_data.anisotropy != anisotropy ||
        manager_data.vertex_index_offset != input.vertex_index_offset ||
        manager_data.texture_slots.vertex_buffer_inputs != 0 ||
        selected_shaders != std::array<u64, 2>{} || !is_uploaded(generation_before_copies)) {
      return false;
    }
    CommandList* const list = rs.GetCommandList();
    return list != nullptr && !requires_preparation(*list) &&
           HasEqualBytes(std::as_bytes(std::span(manager_data.integers)),
                         std::as_bytes(std::span(guest, 1))
                             .subspan(offsetof(kernel::xd3d::DeviceConstants, vertex_bools)));
  };
  if (has_equal_inputs()) {
    return ConstantsUpdate::kUnchanged;
  }
  if (generation_before_copies != manager_data.texture_generation) {
    manager_data.dirty_slots |= bound_slots;
  }
  // CopyResolve of a project can change the slots and the constants.
  for (u32 left = manager_data.dirty_slots & bound_slots; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    if (HostTexture* texture = states.GetTexture(slot); texture != nullptr) {
      textures.PrepareForSampling(
          *textures.GetSampleSource(*texture, states.GetTextureFormat(slot)));
    }
  }
  if (read_generation() != generation_before_copies) {
    compare_slots();
  }

  const ConstantOffsets& offsets = manager_data.offsets;
  std::vector<std::byte>& block = manager_data.shared;
  const bool rebuild = constants_dirty || manager_data.shared_upload.memory == nullptr ||
                       block.size() != layout.shared_constants_size;
  if (rebuild) {
    block.assign(layout.shared_constants_size, std::byte{0});
    manager_data.integers_written = false;
    ++manager_data.change_serial;
    manager_data.upload_stale = true;
  }
  const auto write_constant = [&block, &manager_data](u32 offset, const auto& value) {
    if (WriteConstant(block, offset, value)) {
      ++manager_data.change_serial;
      manager_data.upload_stale = true;
    }
  };

  const auto put_index = [&write_constant, table_slots](u32 table, u32 slot, u32 index) {
    write_constant((table * table_slots + slot) * static_cast<u32>(sizeof(u32)), index);
  };
  const auto put_null = [&put_index](u32 slot) {
    put_index(kTable2D, slot, kNull2DSlot);
    put_index(kTable3D, slot, kNull3DSlot);
    put_index(kTableCube, slot, kNullCubeSlot);
    put_index(kTableSampler, slot, 0);
  };
  if (rebuild) {
    for (u32 i = 0; i < table_slots; ++i) {
      put_null(i);
    }
    for (u32 i = 0; i < offsets.texture_value_slots; ++i) {
      write_constant(offsets.texture_values + i * kTextureValueSlotBytes, kIdentityValueRows);
    }
    if (offsets.texture_value_slots != 0) {
      manager_data.value_rows = {};
    }
  }

  if (constants_dirty) {
    manager_data.samplers = {};
    manager_data.texture_slots = {};
  }
  if (rebuild || manager_data.anisotropy != anisotropy) {
    manager_data.anisotropy = anisotropy;
    manager_data.dirty_slots = ~0u;
  }
  DrawTextureSlots& texture_slots = manager_data.texture_slots;
  if (texture_slots.vertex_shader_hash != state.vertex_shader_hash ||
      texture_slots.pixel_shader_hash != state.pixel_shader_hash) {
    const DrawTextureSlots previous = texture_slots;
    texture_slots = FindTextureSlots(device.GetShaderCache(), state.vertex_shader_hash,
                                     state.pixel_shader_hash);
    manager_data.dirty_slots |= (previous.fetch_constant ^ texture_slots.fetch_constant) |
                                (previous.cube ^ texture_slots.cube);
    if (previous.pixel_shader_hash != texture_slots.pixel_shader_hash) {
      manager_data.dirty_slots |= bound_slots;
    }
  }
  // A change by another thread after this read is found by the next draw.
  u64 slot_generation = read_generation();
  if (slot_generation != manager_data.texture_generation) {
    manager_data.dirty_slots |= bound_slots;
  }
  const auto find_indices = [guest, &states, &textures, &texture_slots](
                                HostTexture& texture, u32 slot, SampledTextures& sampled) {
    std::array<u32, 3> indices{kNull2DSlot, kNull3DSlot, kNullCubeSlot};
    // The shader applies the gamma curve to a fetch constant slot.
    const bool linear = ((texture_slots.fetch_constant >> slot) & 1) == 0;
    const std::optional<u32> title_format = states.GetTextureFormat(slot);
    const auto has_dimension = [&texture](TextureDimension dimension) {
      return texture.info.dimension == dimension ||
             texture.dimension_textures[static_cast<size_t>(dimension)] != nullptr;
    };
    const auto get_slot = [&](u32 table, TextureDimension dimension) {
      HostTexture* other = texture.dimension_textures[static_cast<size_t>(dimension)];
      HostTexture& used = other != nullptr ? *other : texture;
      // A texture of the project takes the gamma sign mode of the title.
      if (linear && used.title_format == 0 &&
          GetLinearFormat(kGammaView, used.format) != used.format &&
          HasGammaColors(guest->texture_fetch[slot])) {
        return textures.GetTextureSlot(used, dimension, linear, kGammaView, &sampled[table]);
      }
      return textures.GetTextureSlot(texture, dimension, linear, title_format, &sampled[table]);
    };
    if (has_dimension(TextureDimension::k2D)) {
      indices[kTable2D] = get_slot(kTable2D, TextureDimension::k2D);
    }
    if (has_dimension(TextureDimension::k3D)) {
      indices[kTable3D] = get_slot(kTable3D, TextureDimension::k3D);
    } else if (has_dimension(TextureDimension::k2DArray)) {
      indices[kTable3D] = get_slot(kTable3D, TextureDimension::k2DArray);
    }
    if (has_dimension(TextureDimension::kCube)) {
      indices[kTableCube] = get_slot(kTableCube, TextureDimension::kCube);
    } else if (((texture_slots.cube >> slot) & 1) != 0) {
      REXGPU_WARN_FIRST(4,
                        "The {}x{} texture 0x{:08X} in slot {} has no cube, which the shader "
                        "reads, and the fetch returns 0",
                        texture.title_width, texture.title_height, texture.title_address, slot);
    }
    return indices;
  };
  const auto write_slot = [&](u32 slot) {
    HostTexture* texture = states.GetTexture(slot);
    const bool fetch_constant_slot = ((texture_slots.fetch_constant >> slot) & 1) != 0;
    manager_data.sampled[slot] = {};
    xenos::TextureFetch fetch{};
    u32* const words = &fetch.dword_0;
    for (u32 i = 0; i < 6; ++i) {
      words[i] = rex::byte_swap(manager_data.slot_inputs.fetches[slot][i]);
    }
    if (texture == nullptr) {
      put_null(slot);
    } else {
      const u32 last_level = std::max(texture->info.levels, 1u) - 1;
      u32 min_level = std::max<u32>(fetch.mip_min_level, states.max_mip_levels[slot].value_or(0));
      u32 max_level = fetch.mip_max_level;
      if (const std::optional<u32> limit = states.min_mip_levels[slot]) {
        max_level = std::min(max_level, std::max(*limit, min_level));
      }
      max_level = std::min(max_level, last_level);
      min_level = std::min(min_level, max_level);
      fetch.mip_min_level = min_level;
      fetch.mip_max_level = max_level;
      const bool reads_base_level =
          fetch.mip_filter == xenos::TextureFilter::kBaseMap && fetch.base_address != 0;
      if (reads_base_level && texture->from_title_header) {
        std::ignore = textures.LoadTitleLevels(*texture, 0, texture->first_level);
      }

      CachedSampler& cached = manager_data.samplers[slot];
      const std::array<u32, 6> source = {fetch.dword_0, fetch.dword_1, fetch.dword_2,
                                         fetch.dword_3, fetch.dword_4, fetch.dword_5};
      if (cached.texture != texture || cached.texture_slot != texture->slot ||
          cached.fetch != source || cached.pixel_shader_hash != state.pixel_shader_hash ||
          cached.anisotropy != anisotropy || cached.fetch_constant_slot != fetch_constant_slot) {
        SamplerState sampler{};
        sampler.clamp_x = fetch.clamp_x;
        sampler.clamp_y = fetch.clamp_y;
        sampler.clamp_z = fetch.clamp_z;
        sampler.mag_filter = fetch.mag_filter;
        sampler.min_filter = fetch.min_filter;
        sampler.mip_filter = fetch.mip_filter;
        sampler.border_color = fetch.border_color;
        sampler.force_border_alpha = fetch.force_bc_w_to_max != 0;
        sampler.max_anisotropy = GetAnisotropy(fetch.aniso_filter);
        const bool linear_filters = sampler.mag_filter == xenos::TextureFilter::kLinear &&
                                    sampler.min_filter == xenos::TextureFilter::kLinear;
        if (anisotropy > 0) {
          sampler.max_anisotropy = linear_filters ? static_cast<u32>(anisotropy) : 1u;
        }
        sampler.lod_bias = static_cast<f32>(fetch.lod_bias) / kLODBiasSteps;
        sampler.min_lod = reads_base_level ? 0.0f : static_cast<f32>(min_level);
        sampler.max_lod = static_cast<f32>(max_level);
        owner.OverrideSamplerState(slot, sampler);
        if (reads_base_level && sampler.mip_filter != xenos::TextureFilter::kBaseMap &&
            sampler.min_lod == 0.0f) {
          sampler.min_lod = static_cast<f32>(min_level);
        }
        if (fetch_constant_slot) {
          // The shader applies the halfway and border modes, the mode of an array layer and the LOD
          // bias. The clamp mode of the title gives the unit of an unnormalized coordinate.
          const auto get_shader_clamp = [](xenos::ClampMode title, xenos::ClampMode selected) {
            return std::max(title, selected) >= xenos::ClampMode::kClampToHalfway ? selected
                                                                                  : title;
          };
          fetch.clamp_x = get_shader_clamp(fetch.clamp_x, sampler.clamp_x);
          fetch.clamp_y = get_shader_clamp(fetch.clamp_y, sampler.clamp_y);
          fetch.clamp_z = texture->info.dimension == TextureDimension::k2DArray
                              ? sampler.clamp_z
                              : get_shader_clamp(fetch.clamp_z, sampler.clamp_z);
          fetch.lod_bias = static_cast<i32>(
              std::lround(std::clamp(sampler.lod_bias * kLODBiasSteps, -512.0f, 511.0f)));
          for (xenos::ClampMode* mode : {&sampler.clamp_x, &sampler.clamp_y, &sampler.clamp_z}) {
            if (*mode >= xenos::ClampMode::kClampToHalfway) {
              *mode = xenos::ClampMode::kClampToBorder;
            }
          }
          sampler.lod_bias = 0.0f;
        }
        cached = {texture,
                  texture->slot,
                  source,
                  state.pixel_shader_hash,
                  anisotropy,
                  fetch_constant_slot,
                  fetch.dword_0,
                  fetch.dword_4,
                  textures.GetSamplerSlot(sampler)};
      }
      fetch.dword_0 = cached.dword_0;
      fetch.dword_4 = cached.dword_4;
      const u32 sampler_index = cached.index;
      const std::array<u32, 3> indices = find_indices(*texture, slot, manager_data.sampled[slot]);
      put_index(kTable2D, slot, indices[kTable2D]);
      put_index(kTable3D, slot, indices[kTable3D]);
      put_index(kTableCube, slot, indices[kTableCube]);
      put_index(kTableSampler, slot, sampler_index);
      fetch =
          BuildTextureFetch(*texture, states.GetTextureFormat(slot).value_or(texture->title_format),
                            fetch, states.project_textures[slot] != nullptr);
    }
    if (offsets.texture_fetch != kernel::xd3d::kNoOffset) {
      write_constant(offsets.texture_fetch + slot * 6 * static_cast<u32>(sizeof(u32)),
                     std::to_array<u32>({fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3,
                                         fetch.dword_4, fetch.dword_5}));
    }
    if (slot < offsets.texture_value_slots) {
      CachedValueRows& cached = manager_data.value_rows[slot];
      if (texture == nullptr || states.project_textures[slot] != nullptr) {
        cached = {};
      } else {
        const TextureValueSource source{
            .fetch = GetTextureValueFetch(fetch),
            .view_format = states.GetTextureFormat(slot).value_or(texture->title_format),
            .format = texture->format,
            .exponent = texture->surface ? texture->exponent_bias : 0,
            .holds_numbers = texture->surface,
            .fetch_constant = fetch_constant_slot};
        const auto fetch_words = std::bit_cast<std::array<u32, 6>>(source.fetch);
        if (!cached.has_source || cached.fetch != fetch_words ||
            cached.view_format != source.view_format || cached.format != source.format ||
            cached.exponent != source.exponent || cached.holds_numbers != source.holds_numbers ||
            cached.fetch_constant != source.fetch_constant) {
          const TextureValueRows rows = GetTextureValueRows(source);
          cached = {.fetch = fetch_words,
                    .view_format = source.view_format,
                    .format = source.format,
                    .exponent = source.exponent,
                    .holds_numbers = source.holds_numbers,
                    .fetch_constant = source.fetch_constant,
                    .has_source = true};
          std::ranges::copy(rows.scale, cached.rows.begin());
          std::ranges::copy(rows.offset, cached.rows.begin() + 4);
          std::ranges::copy(rows.limit, cached.rows.begin() + 8);
        }
      }
      write_constant(offsets.texture_values + slot * kTextureValueSlotBytes, cached.rows);
    }
  };
  const auto write_dirty_slots = [&] {
    for (u32 left = manager_data.dirty_slots & used_mask; left != 0; left &= left - 1) {
      const u32 slot = static_cast<u32>(std::countr_zero(left));
      write_slot(slot);
      if (AreReadyForSampling(manager_data.sampled[slot])) {
        manager_data.dirty_slots &= ~(1u << slot);
      }
    }
  };
  write_dirty_slots();
  if (const u64 generation = read_generation(); generation != slot_generation) {
    slot_generation = generation;
    manager_data.dirty_slots |= bound_slots;
    write_dirty_slots();
  }
  manager_data.texture_generation = slot_generation;

  if (CommandList* const list = rs.GetCommandList();
      list != nullptr && requires_preparation(*list)) {
    manager_data.prepare_textures = false;
    // FillSharedConstants can sample a texture that needs a transition, a clear or a copy again.
    ++manager_data.change_serial;
    for (u32 left = bound_slots & used_mask; left != 0; left &= left - 1) {
      const u32 slot = static_cast<u32>(std::countr_zero(left));
      for (HostTexture* texture : manager_data.sampled[slot]) {
        if (texture != nullptr) {
          textures.PrepareForSampling(*texture);
          // A clear that waits for its pass leaves the texture in the layout of a target.
          list->Transition(texture->texture.get(), texture->state, kStateShaderRead);
        }
      }
    }
    manager_data.prepared_list_number = rs.frames.GetListNumber();
    manager_data.prepared_transition_count = list->GetTransitionCount();
  }

  std::array<u32, kBooleanCount + kLoopCount> integers{};
  __builtin_memcpy_inline(integers.data(),
                          reinterpret_cast<const std::byte*>(guest) +
                              offsetof(kernel::xd3d::DeviceConstants, vertex_bools),
                          sizeof(integers));
  for (const u64 shader : selected_shaders) {
    if (shader == 0) {
      continue;
    }
    for (const ShaderResource::Literal& literal : shaders.FindLiterals(shader)) {
      u32& word = integers[literal.word];
      word = rex::byte_swap((rex::byte_swap(word) & literal.mask) | literal.value);
    }
  }
  constexpr size_t kBooleanBytes = kBooleanCount * sizeof(u32);
  const auto* const next_integers = reinterpret_cast<const std::byte*>(integers.data());
  const auto* const last_integers =
      reinterpret_cast<const std::byte*>(manager_data.integers.data());
  const bool write_booleans =
      !manager_data.integers_written || !HasEqualBlock<kBooleanBytes>(last_integers, next_integers);
  const bool write_loops = !manager_data.integers_written ||
                           !HasEqualBlock<kLoopCount * sizeof(u32)>(last_integers + kBooleanBytes,
                                                                    next_integers + kBooleanBytes);
  if (write_booleans || write_loops) {
    __builtin_memcpy_inline(manager_data.integers.data(), integers.data(), sizeof(integers));
    manager_data.integers_written = true;
  }
  if (write_booleans) {
    std::array<u32, kBooleanCount> booleans{};
    for (u32 i = 0; i < kBooleanCount; ++i) {
      booleans[i] = rex::byte_swap(integers[i]);
    }
    write_constant(offsets.booleans, booleans);
  }
  if (write_loops) {
    std::array<std::array<i32, 4>, kLoopCount> loops{};
    for (u32 i = 0; i < kLoopCount; ++i) {
      xenos::LoopConstant loop{};
      loop.value = rex::byte_swap(integers[kBooleanCount + i]);
      loops[i] = {static_cast<i32>(loop.count), static_cast<i32>(loop.start), loop.step, 0};
    }
    write_constant(offsets.loop_constants, loops);
  }

  const bool write_state = rebuild || manager_data.state_serial != state_serial;
  if (write_state) {
    manager_data.state_serial = state_serial;
    ++manager_data.change_serial;
    const f32 width = state.viewport.width / scale_x;
    const f32 height = state.viewport.height / scale_y;
    const bool sized = width > 0.0f && height > 0.0f;
    const bool scale = !apply_transform && sized;
    const std::array<f32, 2> half_pixel_size{sized ? 1.0f / width : 0.0f,
                                             sized ? 1.0f / height : 0.0f};
    xenos::reg::PA_SU_VTX_CNTL vertex_control{};
    vertex_control.value = registers->vertex_control;
    const bool shifted = vertex_control.pix_center == xenos::PixelCenter::kD3DZero;
    const std::array<f32, 2> half_pixel{shifted ? half_pixel_size[0] : 0.0f,
                                        shifted ? -half_pixel_size[1] : 0.0f};
    const std::array<f32, 2> position_scale{scale ? 2.0f / width : 1.0f,
                                            scale ? -2.0f / height : 1.0f};
    const std::array<f32, 2> position_offset{scale ? -1.0f : 0.0f, scale ? 1.0f : 0.0f};
    write_constant(offsets.half_pixel, half_pixel);
    write_constant(offsets.half_pixel_size, half_pixel_size);
    write_constant(offsets.position_scale, position_scale);
    write_constant(offsets.position_offset, position_offset);
    std::array<std::array<f32, 4>, kernel::xd3d::kClipPlaneCount> planes{};
    if (state.clip_plane_mask != 0) {
      const std::array<f32, 2> shader_offset =
          layout.half_pixel_offset ? half_pixel : std::array<f32, 2>{};
      // The geometry shader reads the position after the vertex shader has scaled and moved it, and
      // the vertex shaders of Vulkan negate y last.
      for (u32 i = 0; i < kernel::xd3d::kClipPlaneCount; ++i) {
        if ((state.clip_plane_mask & (1u << i)) == 0) {
          continue;
        }
        std::array<f32, 4> plane = state.clip_planes[i];
        for (u32 axis = 0; axis < 2; ++axis) {
          plane[axis] /= position_scale[axis];
          plane[3] -= plane[axis] * (position_offset[axis] + shader_offset[axis]);
        }
        if (rs.host.IsVulkan()) {
          plane[1] = -plane[1];
        }
        planes[i] = plane;
      }
    }
    write_constant(offsets.clip_planes, planes);
    write_constant(offsets.clip_plane_cull_only, u32{state.clip_plane_cull_only ? 1u : 0u});
    write_constant(offsets.pixel_scale_inv, std::array<f32, 2>{1.0f / scale_x, 1.0f / scale_y});

    write_constant(offsets.alpha_reference, state.alpha_reference);
    write_constant(offsets.alpha_function,
                   static_cast<u32>(state.alpha_test ? state.alpha_function
                                                     : xenos::CompareFunction::kAlways));
    write_constant(offsets.alpha_to_coverage, u32{state.alpha_to_coverage ? 1u : 0u});
    write_constant(offsets.vertex_index_min, u32{0});
    write_constant(offsets.vertex_index_max, u32{0xFFFFFF});
    const u32 point_size = registers->point_size;
    const u32 point_range = registers->point_size_range;
    write_constant(offsets.point_size, point_size & 0xFFFF);
    write_constant(offsets.point_size_min, point_range & 0xFFFF);
    write_constant(offsets.point_size_max, point_range >> 16);
    if (input.declaration != nullptr) {
      write_constant(offsets.vertex_input_types, input.declaration->types);
    }
  }
  manager_data.vertex_index_offset = input.vertex_index_offset;
  write_constant(offsets.vertex_index_offset, input.vertex_index_offset);

  // One write of all rows, to count equal rows as no change.
  std::array<std::array<u32, 4>, kVertexInputCount> element_rows{};
  if (input.declaration != nullptr) {
    u32 left = texture_slots.vertex_buffer_inputs;
    for (; left != 0 && offsets.vertex_elements != kernel::xd3d::kNoOffset; left &= left - 1) {
      const u32 location = static_cast<u32>(std::countr_zero(left));
      if (location >= kVertexInputCount) {
        break;
      }
      const VertexInputLocation& source = input.declaration->sources[location];
      if (!source.declared || source.stream >= kernel::xd3d::kStreamCount) {
        continue;
      }
      const BufferManager::Impl::Binding& binding = input.streams[source.stream];
      if (binding.buffer.buffer == nullptr) {
        continue;
      }
      xenos::VertexFetch fetch{};
      fetch.endian = xenos::Endian::k8in32;
      fetch.size = binding.size / 4;
      const u32 element = (input.strides[source.stream] / 4) | ((u32{source.offset} / 4) << 16);
      std::array<u32, 4> row{};
      if (rs.host.IsVulkan()) {
        row = {static_cast<u32>(binding.address), static_cast<u32>(binding.address >> 32),
               fetch.dword_1, element};
      } else {
        u32 raw_slot = binding.vertex_buffer_slot;
        if (raw_slot == 0) {
          RawBufferView& raw = manager_data.raw_view;
          if (raw.buffer != binding.buffer.buffer || raw.list_number != rs.frames.GetListNumber()) {
            NRIPtr<nri::Descriptor> view =
                rs.host.CreateBufferView({.buffer = binding.buffer.buffer,
                                          .type = nri::BufferView::BYTE_ADDRESS_BUFFER,
                                          .offset = {},
                                          .size = nri::WHOLE_SIZE,
                                          .format = {},
                                          .structureStride = {}},
                                         "upload vertex data");
            const u32 allocated = view != nullptr ? rs.host.AllocateVertexBufferSlot(*view) : 0;
            if (allocated == 0) {
              continue;
            }
            rs.frames.DestroyDeferred(std::move(view));
            rs.frames.FreeVertexBufferSlotDeferred(allocated);
            raw = {binding.buffer.buffer, rs.frames.GetListNumber(), allocated};
          }
          raw_slot = raw.slot;
        }
        row = {raw_slot, static_cast<u32>(binding.buffer.offset), fetch.dword_1, element};
      }
      element_rows[location] = row;
    }
  }
  if (write_state || texture_slots.vertex_buffer_inputs != 0) {
    write_constant(offsets.vertex_elements, element_rows);
  }

  const u64 texture_generation = read_generation();
  if (is_uploaded(texture_generation)) {
    return ConstantsUpdate::kUpdated;
  }
  // A change during the call of FillSharedConstants counts for the next draw.
  const u64 change_serial = manager_data.change_serial;
  const u64 input_serial = states.draw_input_serial;

  // The function of the project starts from zeros in its own constants.
  const std::vector<ByteRange>& project_ranges = offsets.project_ranges;
  std::byte* saved = manager_data.project_bytes.data();
  for (const ByteRange& range : project_ranges) {
    std::memcpy(saved, block.data() + range.offset, range.size);
    std::memset(block.data() + range.offset, 0, range.size);
    saved += range.size;
  }
#ifndef NDEBUG
  std::vector<std::byte> expected = block;
#endif
  owner.FillSharedConstants(block);
#ifndef NDEBUG
  for (const ByteRange& range : project_ranges) {
    std::memcpy(expected.data() + range.offset, block.data() + range.offset, range.size);
  }
  REX_ASSERT(expected == block, "FillSharedConstants wrote a constant of the renderer");
#endif
  saved = manager_data.project_bytes.data();
  for (const ByteRange& range : project_ranges) {
    if (!HasEqualBytes(std::span<const std::byte>(saved, range.size),
                       std::span<const std::byte>(block).subspan(range.offset, range.size))) {
      manager_data.upload_stale = true;
    }
    saved += range.size;
  }
  // The project can finish a pending resolve, whose source the renderer selected for a slot. A
  // later change is found by the next draw, as texture_generation keeps the value from before.
  if (read_generation() != texture_generation) {
    compare_slots();
    manager_data.dirty_slots |= bound_slots;
    write_dirty_slots();
  }

  const u64 list_number = rs.frames.GetListNumber();
  if (!rs.frames.IsOpen()) {
    return ConstantsUpdate::kUpdated;
  }
  if (manager_data.shared_upload.memory == nullptr ||
      manager_data.shared_list_number != list_number || manager_data.upload_stale) {
    const UploadAllocation upload = rs.frames.Allocate(
        std::max(static_cast<u32>(block.size()), kConstantAlignment), kConstantAlignment);
    if (upload.memory == nullptr) {
      return ConstantsUpdate::kFailed;
    }
    std::memcpy(upload.memory, block.data(), block.size());
    manager_data.shared_upload = upload;
    manager_data.shared_list_number = list_number;
    manager_data.upload_stale = false;
  }
  manager_data.uploaded_change_serial = change_serial;
  manager_data.uploaded_texture_generation = texture_generation;
  manager_data.uploaded_input_serial = input_serial;
  return ConstantsUpdate::kUpdated;
}

void DrawManager::Impl::ResetPreparedTextures() const {
  if (constants != nullptr) {
    constants->prepare_textures = true;
  }
}

void DrawManager::Impl::RaiseSharedConstantsSerial() const {
  if (constants != nullptr) {
    ++constants->change_serial;
  }
}

void DrawManager::MarkSharedConstantsDirty() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning()) {
    GetImpl().RaiseSharedConstantsSerial();
  }
}

bool DrawManager::Impl::BindConstants(CommandList& list,
                                      const kernel::xd3d::DeviceConstants* guest) {
  RenderDevice& device = owner.GetRenderDevice();
  RenderDevice::Impl& rs = device.GetImpl();
  be_u64* masks = device.GetDirtyMasks();
  if (constants == nullptr || guest == nullptr || masks == nullptr ||
      constants->shared_upload.memory == nullptr) {
    return false;
  }
  ConstantBufferData& manager_data = *constants;
  const u64 list_number = rs.frames.GetListNumber();
  const auto has_upload = [list_number](const FloatBlock& block) {
    return block.upload.memory != nullptr && block.list_number == list_number;
  };
  if (constants_dirty || u64{masks[0]} != 0 || u64{masks[1]} != 0 ||
      !std::ranges::all_of(manager_data.floats, has_upload)) {
    const be_f32* const sources[2] = {&guest->vertex_floats[0][0], &guest->pixel_floats[0][0]};
    for (u32 stage = 0; stage < 2; ++stage) {
      FloatBlock& block = manager_data.floats[stage];
      u64 groups = masks[stage];
      if (groups != 0) {
        masks[stage] = 0;
      }
      bool changed = false;
      if (constants_dirty) {
        changed = CopyAllFloats(block, sources[stage]);
      } else {
        while (groups != 0) {
          const u32 group = static_cast<u32>(std::countl_zero(groups));
          std::array<u32, kDirtyGroupWords> words;
          CopyFloats(words.data(), sources[stage] + size_t{group} * kDirtyGroupWords,
                     kDirtyGroupWords);
          u32* const shadow = block.words.data() + size_t{group} * kDirtyGroupWords;
          u32 difference = 0;
          for (u32 i = 0; i < kDirtyGroupWords; ++i) {
            difference |= shadow[i] ^ words[i];
          }
          if (difference != 0) {
            std::memcpy(shadow, words.data(), sizeof(words));
            changed = true;
          }
          groups &= ~(u64{1} << (63 - group));
        }
      }
      if (changed || !has_upload(block)) {
        block.upload = rs.frames.Allocate(kFloatBlockBytes, kConstantAlignment);
        if (block.upload.memory == nullptr) {
          return false;
        }
        std::memcpy(block.upload.memory, block.words.data(), kFloatBlockBytes);
        block.list_number = list_number;
      }
    }
    constants_dirty = false;
  }

  const UploadAllocation* const blocks[kConstantRootCount] = {
      &manager_data.floats[0].upload, &manager_data.floats[1].upload, &manager_data.shared_upload};
  for (u32 root = 0; root < kConstantRootCount; ++root) {
    if (rs.host.IsVulkan()) {
      list.SetRootConstants(0, &blocks[root]->address, sizeof(u64),
                            root * static_cast<u32>(sizeof(u64)));
    } else {
      list.SetRootDescriptor(root, blocks[root]->view,
                             static_cast<u32>(blocks[root]->buffer.offset));
    }
  }
  return true;
}

}  // namespace rex::gpu::xd3d
