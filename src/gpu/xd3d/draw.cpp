/**
 * @file        gpu/xd3d/draw.cpp
 * @brief       Draws, clears, tiling and primitive conversion
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <rex/assert.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/xenos/register.h>

#include "gpu/xd3d/device_state.h"
#include "xenos/raster_state.h"
#include "xenos/index_conversion.h"

namespace rex::gpu::xd3d {

struct DrawArguments {
  xenos::PrimitiveType primitive = xenos::PrimitiveType::kTriangleList;
  u32 count = 0;
  u32 start = 0;
  i32 base_vertex = 0;
  bool indexed = false;
  std::span<const std::byte> vertices;  // stream 0 in the byte order of the title, else empty
  u32 stride = 0;
  u32 vertex_address = 0;              // the title address of DrawVerticesUP
  bool project_vertices = false;       // the vertices are those of DrawHostVertices
  std::span<const std::byte> indices;  // in the byte order of the title, else empty
  bool wide_indices = false;           // the element size of indices
};

// The declaration, the targets and the state of the last draw, with the values they derive from.
// The state is the one after OverrideDrawState.
struct DerivedDraw {
  const VertexDeclarationResource* declaration = nullptr;
  u32 declaration_address = 0;
  u64 declaration_generation = 0;
  bool title_declaration = false;  // the renderer did not create the declaration
  bool valid = false;              // for all below
  xenos::PrimitiveType primitive = xenos::PrimitiveType::kNone;
  u64 input_serial = 0;
  u64 list_number = 0;
  kernel::xd3d::DeviceRegisters registers{};
  RenderTargets targets;
  DrawCallState state{};
  u64 serial = 0;  // of state, an equal serial means an equal state
  u64 title_vertex_shader_hash = 0;
  u64 title_pixel_shader_hash = 0;
};

// The bound state, the pipeline key without its strides and most shared constants derive from this.
struct RecordedState {
  struct Values {
    u64 declaration = 0;
    nri::Topology topology = nri::Topology::TRIANGLE_LIST;
    bool rectangle_list = false;
    bool primitive_restart = false;
    bool clip_planes = false;
    bool apply_transform = false;
    u32 vertex_control = 0;
    u32 point_size = 0;
    u32 point_size_range = 0;
    u32 multisample_mask = 0;
    bool operator==(const Values&) const = default;
  };
  Values values;
  RenderTargets targets;
  DrawCallState state{};
  u64 derived_serial = 0;  // DerivedDraw::serial of state
};

struct DrawManagerData {
  DerivedDraw derived;
  RecordedState recorded;
  u64 state_serial = 0;       // raised when recorded changes
  u64 derived_serial = 0;     // the last DerivedDraw::serial that was given out
  u32 draws_in_progress = 0;  // inside DrawManager::Draw
  // The command list state after the last draw that was recorded.
  u64 bound_serial = 0;
  u64 bound_list_number = 0;
  u64 bound_count = 0;
  // The key and pipeline of the last draw, null for none.
  PipelineKey pipeline_key;
  const nri::Pipeline* pipeline = nullptr;
  u64 pipeline_generation = 0;
  u64 key_serial = 0;
  std::array<u32, kernel::xd3d::kStreamCount> key_strides{};
  u32 key_stream_mask = 0;  // of key_strides
  // The last draw that wrote its targets, null after any other draw.
  const VertexDeclarationResource* last_declaration = nullptr;
  xenos::PrimitiveType last_primitive = xenos::PrimitiveType::kNone;
  u64 draw_count = 0;
  std::unordered_map<u32, NRIPtr<nri::Buffer>> patterns;
  // Bound in place of an absent color target in front of a present one.
  std::array<HostTexture*, kernel::xd3d::kRenderTargetCount> unread_targets{};
  // The unused memory of DrawCall::GetVertices. Each draw in progress takes one entry.
  std::vector<std::vector<std::byte>> vertex_copies;
  std::vector<u16> short_indices;
  std::vector<u32> indices;
  std::vector<u32> converted_indices;
  u32 begin_vertices_address = 0;
  u32 begin_vertices_size = 0;
  xenos::PrimitiveType pending_primitive = xenos::PrimitiveType::kNone;
  u32 pending_count = 0;
  u32 pending_stride = 0;
  // 0 for the vertices of BeginVertices.
  u32 pending_index_count = 0;
  u32 pending_index_offset = 0;
  i32 pending_base_vertex = 0;
  bool pending_wide_indices = false;
};

struct DrawCall::Impl {
  DrawManagerData& draws;
  const DrawCallState& derived_state;
  RenderTargets targets;
  const VertexDeclarationResource* declaration = nullptr;
  const kernel::xd3d::DeviceRegisters* registers = nullptr;
  const kernel::xd3d::DeviceConstants* guest_constants = nullptr;
  xenos::PrimitiveType primitive = xenos::PrimitiveType::kTriangleList;
  nri::Topology topology = nri::Topology::TRIANGLE_LIST;
  bool indexed = false;
  u32 count = 0;
  u32 start = 0;
  i32 base_vertex = 0;
  std::span<const std::byte> source_vertices;  // DrawArguments::vertices
  u32 stride = 0;
  u32 vertex_address = 0;
  bool project_vertices = false;
  std::vector<std::byte> vertex_copy;       // of GetVertices, empty before its first call
  UploadAllocation vertices{};              // stream 0, empty for the bound stream
  BufferRef indices{};                      // empty for a draw without indices
  std::span<const std::byte> index_memory;  // of the title, empty for the one of index_header
  BufferEncoding index_encoding;
  u32 index_header = 0;  // the title buffer that holds indices, 0 for an upload
  u64 index_submit = 0;  // the submit that index_header was looked up for
  nri::IndexType index_type = nri::IndexType::UINT32;
  u32 index_count = 0;
  u32 first_index = 0;
  bool primitive_restart = false;
  bool apply_transform = false;
  u64 vertex_shader_hash = 0;  // the shaders that the title bound
  u64 pixel_shader_hash = 0;
  bool base_called = false;
  bool drawn = false;
};

void DataDeleter::operator()(DrawManagerData* manager_data) const {
  delete manager_data;
}

DataPtr<DrawManagerData> CreateDrawManagerData() {
  return DataPtr<DrawManagerData>(new DrawManagerData());
}

bool GetDirectTopology(xenos::PrimitiveType type, nri::Topology& topology) {
  switch (type) {
    case xenos::PrimitiveType::kPointList:
      topology = nri::Topology::POINT_LIST;
      return true;
    case xenos::PrimitiveType::kLineList:
      topology = nri::Topology::LINE_LIST;
      return true;
    case xenos::PrimitiveType::kLineStrip:
      topology = nri::Topology::LINE_STRIP;
      return true;
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kRectangleList:
      topology = nri::Topology::TRIANGLE_LIST;
      return true;
    case xenos::PrimitiveType::kTriangleStrip:
      topology = nri::Topology::TRIANGLE_STRIP;
      return true;
    default:
      return false;
  }
}

nri::Topology GetListTopology(xenos::PrimitiveType type) {
  switch (type) {
    case xenos::PrimitiveType::kPointList:
      return nri::Topology::POINT_LIST;
    case xenos::PrimitiveType::kLineList:
    case xenos::PrimitiveType::kLineStrip:
    case xenos::PrimitiveType::kLineLoop:
      return nri::Topology::LINE_LIST;
    default:
      return nri::Topology::TRIANGLE_LIST;
  }
}

namespace {

constexpr u32 kPatternVertices = 65536;
constexpr u32 kClearColorFlags = 0x0F;
constexpr u32 kClearDepthFlag = 0x10;
constexpr u32 kClearStencilFlag = 0x20;
constexpr u32 kSkipFirstTileClear = 1;
constexpr u32 kOnePassZPass = 2;
constexpr u32 kIndexFormat32 = 6;
constexpr u32 kStreamedDataAlignment = 32;
constexpr i32 kOutOfMemoryResult = static_cast<i32>(0x8007000E);

// Copies all bytes, the padding too, without a library call.
template <typename T>
void CopyBytes(T& to, const T& from) {
  static_assert(std::is_trivially_copyable_v<T>);
  constexpr size_t kBlock = 128;
  constexpr size_t kBlocks = sizeof(T) / kBlock;
  auto* const target = reinterpret_cast<std::byte*>(&to);
  const auto* const source = reinterpret_cast<const std::byte*>(&from);
  [&]<size_t... Index>(std::index_sequence<Index...>) {
    (__builtin_memcpy_inline(target + Index * kBlock, source + Index * kBlock, kBlock), ...);
  }(std::make_index_sequence<kBlocks>{});
  __builtin_memcpy_inline(target + kBlocks * kBlock, source + kBlocks * kBlock, sizeof(T) % kBlock);
}

bool IsStripType(xenos::PrimitiveType type) {
  return type == xenos::PrimitiveType::kTriangleStrip || type == xenos::PrimitiveType::kLineStrip;
}

bool RequiresConversion(xenos::PrimitiveType type) {
  switch (type) {
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kPolygon:
    case xenos::PrimitiveType::kQuadList:
    case xenos::PrimitiveType::kQuadStrip:
    case xenos::PrimitiveType::kLineLoop:
      return true;
    default:
      return false;
  }
}

void ConvertRange(xenos::PrimitiveType type, std::span<const u32> source, bool provoking_last,
                  std::vector<u32>& out) {
  const u32 count = static_cast<u32>(source.size());
  const PassthroughIndexTransform keep;
  const size_t at = out.size();
  const auto grow = [&](u32 added) {
    out.resize(at + added);
    return out.data() + at;
  };
  const auto append = [&](u32 used) {
    out.insert(out.end(), source.begin(), source.begin() + used);
  };
  switch (type) {
    case xenos::PrimitiveType::kPointList:
      append(count);
      break;
    case xenos::PrimitiveType::kLineList:
      append(count - count % 2);
      break;
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kRectangleList:
      append(count - count % 3);
      break;
    case xenos::PrimitiveType::kTriangleStrip:
      TriangleStripToList(grow(GetTriangleStripListIndexCount(count)), source.data(), count, keep);
      break;
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kPolygon:
      TriangleFanToList(grow(GetTriangleFanListIndexCount(count)), source.data(), count, keep,
                        GetFanFirstVertex(type, provoking_last));
      break;
    case xenos::PrimitiveType::kLineStrip:
      LineStripToList(grow(GetLineStripListIndexCount(count)), source.data(), count, keep);
      break;
    case xenos::PrimitiveType::kLineLoop:
      if (count > 1) {
        LineStripToList(grow(GetLineStripListIndexCount(count)), source.data(), count, keep);
        out.push_back(source[count - 1]);
        out.push_back(source[0]);
      }
      break;
    case xenos::PrimitiveType::kQuadList:
      QuadListToTriangleList(grow(GetQuadListTriangleListIndexCount(count)), source.data(), count,
                             keep, provoking_last);
      break;
    case xenos::PrimitiveType::kQuadStrip:
      QuadStripToTriangleList(grow(GetQuadStripTriangleListIndexCount(count)), source.data(), count,
                              keep, provoking_last);
      break;
    default:
      break;
  }
}

u32 GetPatternIndexCount(xenos::PrimitiveType type, u32 vertex_count) {
  switch (type) {
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kPolygon:
      return GetTriangleFanListIndexCount(vertex_count);
    case xenos::PrimitiveType::kQuadList:
      return GetQuadListTriangleListIndexCount(vertex_count);
    case xenos::PrimitiveType::kQuadStrip:
      return GetQuadStripTriangleListIndexCount(vertex_count);
    default:
      return 0;
  }
}

nri::Color32f ToColor(u32 argb) {
  const auto channel = [argb](u32 shift) {
    return static_cast<f32>((argb >> shift) & 0xFF) / 255.0f;
  };
  return {channel(16), channel(8), channel(0), channel(24)};
}

nri::Color32f ReadColor(MappedPtr<const be_f32> color) {
  if (!color) {
    return {};
  }
  const be_f32* channels = color;
  return {channels[0].Get(), channels[1].Get(), channels[2].Get(), channels[3].Get()};
}

void SetWholeViewport(StateManager& states) {
  kernel::xd3d::Viewport viewport{};
  viewport.width = static_cast<u32>(std::numeric_limits<i32>::max());
  viewport.height = static_cast<u32>(std::numeric_limits<i32>::max());
  viewport.max_z = 1.0f;
  states.SetViewport(MappedPtr<const kernel::xd3d::Viewport>::FromHost(&viewport));
}

void CopySwappedWords(std::byte* destination, std::span<const std::byte> source) {
  const size_t whole = source.size() / sizeof(u32) * sizeof(u32);
  for (size_t i = 0; i < whole; i += sizeof(u32)) {
    u32 word;
    std::memcpy(&word, source.data() + i, sizeof(word));
    word = rex::byte_swap(word);
    std::memcpy(destination + i, &word, sizeof(word));
  }
  std::memcpy(destination + whole, source.data() + whole, source.size() - whole);
}

// The value of PipelineKey::sample_mask. The register has 4 bits for each pixel of a 2x2 quad.
u8 GetSampleMask(const HostTexture& target, u32 multisample_mask) {
  const u32 title_count = target.title_sample_count;
  const u32 host_count = target.info.sample_count;
  if (title_count <= 1 || host_count <= 1) {
    return 0;
  }
  const u32 all_samples = (1u << title_count) - 1;
  const u32 mask = multisample_mask & (0x1111u * all_samples);
  if (mask == 0x1111u * all_samples) {
    return 0;
  }
  const u32 samples = mask & all_samples;
  if (samples == 0 || mask != 0x1111u * samples) {
    REXGPU_WARN_FIRST(1, "The multisample mask {:04X} does not apply to the draws",
                      multisample_mask);
    return 0;
  }
  u32 host_samples = 0;
  for (u32 sample = 0; sample < title_count; ++sample) {
    if ((samples & (1u << sample)) != 0) {
      host_samples |= GetHostSamples(title_count, sample, host_count);
    }
  }
  return static_cast<u8>(host_samples);
}

void ReadIndices(std::span<const std::byte> memory, const BufferEncoding& encoding, size_t start,
                 std::vector<u16>& short_indices, std::span<u32> indices) {
  if (encoding.index_32bit) {
    CopyBufferData(encoding, indices.data(),
                   memory.subspan(start * sizeof(u32), indices.size_bytes()));
    return;
  }
  // The byte order can exchange the two indices of a 32 bit word, which are read as a pair.
  const size_t skipped = start % 2;
  const size_t offset = (start - skipped) * sizeof(u16);
  const size_t count = std::min(rex::AlignUp(skipped + indices.size(), size_t{2}),
                                (memory.size() - offset) / sizeof(u16));
  short_indices.resize(count);
  CopyBufferData(encoding, short_indices.data(), memory.subspan(offset, count * sizeof(u16)));
  std::copy_n(short_indices.begin() + static_cast<std::ptrdiff_t>(skipped), indices.size(),
              indices.begin());
}

auto GetMembers(const BlendState& blend) {
  const auto& [enable, source, destination, op, source_alpha, destination_alpha, op_alpha,
               write_mask] = blend;
  return std::tie(enable, source, destination, op, source_alpha, destination_alpha, op_alpha,
                  write_mask);
}

auto GetMembers(const StencilFace& face) {
  const auto& [function, fail, depth_fail, pass] = face;
  return std::tie(function, fail, depth_fail, pass);
}

auto GetMembers(const DrawCallState::HostViewport& viewport) {
  const auto& [x, y, width, height, min_depth, max_depth, left, top, right, bottom] = viewport;
  return std::tie(x, y, width, height, min_depth, max_depth, left, top, right, bottom);
}

// Without the arrays, which HasEqualState compares.
auto GetMembers(const DrawCallState& state) {
  const auto& [vertex_shader_hash, pixel_shader_hash, blend, blend_factor, depth_test, depth_write,
               depth_function, stencil_test, stencil_front, stencil_back, stencil_read_mask,
               stencil_write_mask, stencil_reference, cull_front, cull_back, front_clockwise,
               wireframe, depth_clamp, depth_bias, depth_bias_slope, alpha_test, alpha_function,
               alpha_reference, alpha_to_coverage, clip_plane_mask, clip_plane_cull_only,
               clip_planes, viewport] = state;
  return std::tuple_cat(
      std::tie(vertex_shader_hash, pixel_shader_hash, depth_test, depth_write, depth_function,
               stencil_test, stencil_read_mask, stencil_write_mask, stencil_reference, cull_front,
               cull_back, front_clockwise, wireframe, depth_clamp, depth_bias, depth_bias_slope,
               alpha_test, alpha_function, alpha_reference, alpha_to_coverage, clip_plane_mask,
               clip_plane_cull_only),
      GetMembers(stencil_front), GetMembers(stencil_back), GetMembers(viewport));
}

bool HasEqualState(const DrawCallState& first, const DrawCallState& second) {
  const auto equal_blends = [](const BlendState& a, const BlendState& b) {
    return GetMembers(a) == GetMembers(b);
  };
  return GetMembers(first) == GetMembers(second) &&
         std::ranges::equal(first.blend, second.blend, equal_blends) &&
         std::ranges::equal(first.blend_factor, second.blend_factor) &&
         (first.clip_plane_mask == 0 || first.clip_planes == second.clip_planes);
}

// A draw inside another draw derives in the storage of the outer DrawCall::state. This puts the
// state of the outer draw back.
class SavedDrawState : public NonCopyable {
 public:
  SavedDrawState(DerivedDraw& derived, bool nested) : derived_(derived), nested_(nested) {
    if (nested_) {
      CopyBytes(state_, derived_.state);
      serial_ = derived_.serial;
    }
  }
  ~SavedDrawState() {
    if (nested_) {
      CopyBytes(derived_.state, state_);
      derived_.serial = serial_;
      // The other members are those of the inner draw.
      derived_.valid = false;
    }
  }

 private:
  DerivedDraw& derived_;
  const bool nested_;
  DrawCallState state_;
  u64 serial_ = 0;
};

// A stop of the title thread leaves DrawManager::Draw with an exception.
class DrawInProgress : public NonCopyable {
 public:
  explicit DrawInProgress(u32& count) : count_(count) { ++count_; }
  ~DrawInProgress() { --count_; }

 private:
  u32& count_;
};

}  // namespace

i32 ScaleCoordinate(i32 value, f32 scale, u32 limit) {
  const i64 scaled = std::lround(static_cast<f32>(value) * scale);
  return static_cast<i32>(std::clamp<i64>(scaled, 0, limit));
}

DrawManager::Impl::Impl(DrawManager& owner)
    : owner(owner),
      draws(CreateDrawManagerData()),
      constants(CreateConstantBufferData()),
      fullscreen(CreateFullscreenData()) {}

void DrawManager::Impl::MarkAllDirty() {
  constants_dirty = true;
  ResetPreparedTextures();
}

// A host pass takes no gap between its color targets.
RenderTargets DrawManager::Impl::FindDrawTargets(const StateManager::Impl& states) const {
  RenderDevice& device = owner.GetRenderDevice();
  RenderTargets targets = states.FindTargets();
  for (u32 i = 0; i < targets.color_count; ++i) {
    if (targets.colors[i] != nullptr) {
      continue;
    }
    TextureManager::Impl& textures = device.GetTextureManager().GetImpl();
    HostTexture& main_target = *targets.GetMainTarget();
    // This can create the target again at the resolution scale.
    textures.GetAttachment(main_target);
    const HostTextureInfo& info = main_target.info;
    HostTexture*& unread = draws->unread_targets[i];
    if (unread != nullptr &&
        (unread->info.width != info.width || unread->info.height != info.height ||
         unread->info.sample_count != info.sample_count)) {
      textures.Destroy(*std::exchange(unread, nullptr));
    }
    if (unread == nullptr) {
      unread = textures.CreateTexture("unread target",
                                      {.width = info.width,
                                       .height = info.height,
                                       .sample_count = info.sample_count,
                                       .format = HostFormat::kR8,
                                       .render_target = true},
                                      nri::Format::R8_UNORM);
    }
    if (unread == nullptr) {
      targets.color_count = i;
      break;
    }
    targets.colors[i] = unread;
  }
  return targets;
}

void DrawManager::Impl::UpdateDerivedDraw(StateManager::Impl& states,
                                          xenos::PrimitiveType primitive,
                                          const kernel::xd3d::DeviceRegisters& registers) const {
  const FrameRing& frames = owner.GetRenderDevice().GetImpl().frames;
  const std::span<const std::byte> title_bytes = std::as_bytes(std::span(&registers, 1));
  DerivedDraw& derived = draws->derived;
  if (derived.valid && derived.primitive == primitive &&
      derived.input_serial == states.draw_input_serial &&
      derived.list_number == frames.GetListNumber() && states.IsCurrent(derived.targets) &&
      HasEqualBytes(std::as_bytes(std::span(&derived.registers, 1)), title_bytes)) {
    return;
  }
  // The calls of the project can draw, so the values change only after them.
  const RenderTargets targets = FindDrawTargets(states);
  DrawCallState state = states.GetDrawState(targets, primitive, &registers);
  derived.input_serial = states.draw_input_serial;
  derived.title_vertex_shader_hash = state.vertex_shader_hash;
  derived.title_pixel_shader_hash = state.pixel_shader_hash;
  owner.OverrideDrawState(state);
  if (!HasEqualState(derived.state, state)) {
    derived.serial = ++draws->derived_serial;
  }
  CopyBytes(derived.state, state);
  derived.targets = targets;
  derived.primitive = primitive;
  derived.list_number = frames.GetListNumber();
  // FillSharedConstants can read a register that no value of the draw state holds.
  if (!HasEqualBytes(std::as_bytes(std::span(&derived.registers, 1)), title_bytes)) {
    RaiseSharedConstantsSerial();
  }
  derived.registers = registers;
  // GetHostTexture reads the header of any other target in each draw.
  const auto is_registered = [](u32 address, const HostTexture* texture) {
    return address == 0 ||
           (texture != nullptr && texture->title_address == address && !texture->from_title_header);
  };
  derived.valid = is_registered(targets.depth_address, targets.bound_depth) &&
                  std::ranges::equal(targets.color_addresses, targets.colors, is_registered);
}

bool DrawManager::Impl::BindTargets(TextureManager::Impl& textures, CommandList& list,
                                    const RenderTargets& targets) const {
  std::array<Attachment, kernel::xd3d::kRenderTargetCount> colors{};
  for (u32 i = 0; i < targets.color_count; ++i) {
    colors[i] = textures.GetAttachment(*targets.colors[i]);
  }
  Attachment depth;
  if (targets.depth != nullptr) {
    depth = textures.GetAttachment(*targets.depth);
  }
  list.SetTargets(std::span<const Attachment>(colors.data(), targets.color_count), depth);
  return list.BeginPass();
}

bool DrawManager::Impl::Draw(const DrawArguments& call) {
  RenderDevice& device = owner.GetRenderDevice();
  RenderDevice::Impl& rs = device.GetImpl();
  std::lock_guard lock(rs.mutex);
  if (!rs.IsRunning() || draws == nullptr || call.count == 0) {
    return false;
  }
  CommandList* list = rs.GetCommandList();
  if (list == nullptr) {
    return false;
  }
  StateManager::Impl& states = *rs.state_manager;
  BufferManager::Impl& buffers = *rs.buffer_manager;
  ShaderManager::Impl& shaders = *rs.shader_manager;

  DerivedDraw& derived = draws->derived;
  const SavedDrawState outer(derived, draws->draws_in_progress != 0);
  if (derived.declaration == nullptr || derived.declaration_address != states.vertex_declaration ||
      derived.declaration_generation != rs.texture_generation.load(std::memory_order_relaxed) ||
      (derived.title_declaration && states.declaration_unread)) {
    derived.declaration = rs.FindDeclaration(states.vertex_declaration);
    derived.title_declaration = derived.declaration == nullptr;
    if (derived.title_declaration) {
      states.declaration_unread = false;
      derived.declaration = shaders.ReadTitleDeclaration(states.vertex_declaration);
    }
    derived.declaration_address = states.vertex_declaration;
    // A changed declaration of the title raises the generation.
    derived.declaration_generation = rs.texture_generation.load(std::memory_order_relaxed);
  }
  const VertexDeclarationResource* declaration = derived.declaration;
  if (declaration == nullptr) {
    REXGPU_WARN_FIRST(1, "a draw without a vertex declaration is skipped");
    return false;
  }
  const kernel::xd3d::DeviceRegisters* registers = device.GetRegisters();
  if (registers == nullptr) {
    return false;
  }
  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.value = registers->mode_control;

  const xenos::PrimitiveType primitive = call.primitive;
  if (primitive == xenos::PrimitiveType::kRectangleList &&
      (!rs.host.HasGeometryShader() ||
       shaders.GetBytecode(xenos::kRectangleGeometryShaderHash, true).empty())) {
    REXGPU_WARN_FIRST(1, "rectangle lists require geometry shaders, the draws are skipped");
    return false;
  }

  nri::Topology topology{};
  const bool direct_type = GetDirectTopology(primitive, topology);
  if (!direct_type && !RequiresConversion(primitive)) {
    REXGPU_WARN_FIRST(1, "primitive type {} is not supported", static_cast<u32>(primitive));
    return false;
  }
  bool convert = RequiresConversion(primitive);
  BufferEncoding encoding;
  bool reset_enabled = false;
  u32 reset_index = 0;
  u64 index_submit = 0;
  BufferManager::Impl::Binding index_data;
  std::span<const std::byte> index_memory;
  bool upload_indices = !call.indices.empty();
  if (call.indexed) {
    if (call.indices.empty()) {
      index_submit = rs.frames.GetSubmitValue();
      buffers.GetIndexBinding(states.indices, call.count, encoding, index_data);
    } else {
      encoding = {.endian = call.wide_indices ? xenos::Endian::k8in32 : xenos::Endian::k8in16,
                  .index_32bit = call.wide_indices};
      index_memory = call.indices;
    }
    const bool wide = encoding.index_32bit;
    const u64 end = (u64{call.start} + call.count) * (wide ? sizeof(u32) : sizeof(u16));
    if (call.indices.empty()) {
      // A byte order of 32 bit words reads 16 bit indices in pairs.
      const bool reads_pairs = !wide && encoding.endian > xenos::Endian::k8in16;
      const u64 read_end = reads_pairs ? rex::AlignUp(end, u64{sizeof(u32)}) : end;
      upload_indices = read_end > index_data.size;
    }
    const u32 all_ones = wide ? kIndexMask : 0xFFFFu;
    reset_enabled = mode.multi_prim_ib_ena != 0;
    reset_index = registers->primitive_reset_index & all_ones;
    // The cut value of the pipelines is that of 16 bit indices.
    if (reset_enabled && (reset_index != all_ones || (wide && IsStripType(primitive)))) {
      convert = true;
    }
    if (convert || upload_indices) {
      if (call.indices.empty()) {
        index_memory = buffers.GetIndexMemory(states.indices, end);
      }
      if (index_memory.size() < end) {
        REXGPU_WARN_FIRST(1, "a draw with unreadable indices is skipped");
        return false;
      }
    }
  }
  if (convert) {
    topology = GetListTopology(primitive);
  }

  draws->converted_indices.clear();
  nri::Buffer* pattern = nullptr;
  u32 pattern_count = 0;
  const bool provoking_last = mode.provoking_vtx_last != 0;
  if (convert && call.indexed) {
    draws->indices.resize(call.count);
    ReadIndices(index_memory, encoding, call.start, draws->short_indices, draws->indices);
    const std::span<const u32> source(draws->indices);
    u32 first = 0;
    for (u32 i = 0; i <= call.count; ++i) {
      if (i == call.count || (reset_enabled && source[i] == reset_index)) {
        ConvertRange(primitive, source.subspan(first, i - first), provoking_last,
                     draws->converted_indices);
        first = i + 1;
      }
    }
  } else if (convert) {
    pattern_count = GetPatternIndexCount(primitive, call.count);
    if (pattern_count != 0 && call.count <= kPatternVertices) {
      const u32 key = static_cast<u32>(primitive) | (provoking_last ? 0x100u : 0u);
      NRIPtr<nri::Buffer>& cached = draws->patterns[key];
      if (cached == nullptr) {
        draws->indices.resize(kPatternVertices);
        std::iota(draws->indices.begin(), draws->indices.end(), 0u);
        std::vector<u32> list_indices;
        ConvertRange(primitive, draws->indices, provoking_last, list_indices);
        const u64 size = list_indices.size() * sizeof(u16);
        NRIPtr<nri::Buffer> buffer =
            rs.host.CreateBuffer({.size = size,
                                  .structureStride = {},
                                  .usage = nri::BufferUsageBits::INDEX,
                                  .byteAddress = {},
                                  .shared = {}},
                                 nri::MemoryLocation::HOST_UPLOAD, "index pattern");
        if (buffer == nullptr) {
          return false;
        }
        auto* memory = static_cast<u16*>(GetNRI().MapBuffer(*buffer, 0, nri::WHOLE_SIZE));
        if (memory == nullptr) {
          return false;
        }
        for (size_t i = 0; i < list_indices.size(); ++i) {
          memory[i] = static_cast<u16>(list_indices[i]);
        }
        GetNRI().UnmapBuffer(*buffer);
        cached = std::move(buffer);
      }
      pattern = cached.get();
    } else {
      draws->indices.resize(call.count);
      std::iota(draws->indices.begin(), draws->indices.end(), 0u);
      ConvertRange(primitive, draws->indices, provoking_last, draws->converted_indices);
    }
  }
  if (convert && pattern == nullptr && draws->converted_indices.empty()) {
    return true;
  }

  UpdateDerivedDraw(states, primitive, *registers);
  DrawCall::Impl draw{.draws = *draws,
                      .derived_state = derived.state,
                      .targets = derived.targets,
                      .declaration = declaration,
                      .registers = registers,
                      .guest_constants = device.GetConstants(),
                      .primitive = primitive,
                      .topology = topology,
                      .indexed = call.indexed,
                      .count = call.count,
                      .start = call.start,
                      .base_vertex = call.base_vertex,
                      .source_vertices = call.vertices,
                      .stride = call.stride,
                      .vertex_address = call.vertex_address,
                      .project_vertices = call.project_vertices,
                      .vertex_copy = {},
                      .index_memory = index_memory,
                      .index_encoding = encoding,
                      .primitive_restart = mode.multi_prim_ib_ena != 0,
                      .vertex_shader_hash = derived.title_vertex_shader_hash,
                      .pixel_shader_hash = derived.title_pixel_shader_hash};
  u32 first_index = call.start;
  if (upload_indices && !convert) {
    // A pair of 16 bit indices stays together, the byte order can exchange the two.
    first_index = encoding.index_32bit ? 0 : call.start % 2;
    const std::span<const std::byte> data = index_memory.subspan(
        size_t{call.start - first_index} * (encoding.index_32bit ? sizeof(u32) : sizeof(u16)));
    const UploadAllocation allocation =
        rs.frames.Allocate(static_cast<u32>(data.size()), sizeof(u32));
    if (allocation.memory == nullptr) {
      return false;
    }
    CopyBufferData(encoding, allocation.memory, data);
    index_data.buffer = allocation.buffer;
  }
  if (pattern != nullptr) {
    draw.indices = {pattern, 0};
    draw.index_type = nri::IndexType::UINT16;
    draw.index_count = pattern_count;
  } else if (convert) {
    const u32 count = static_cast<u32>(draws->converted_indices.size());
    const UploadAllocation allocation =
        rs.frames.Allocate(count * static_cast<u32>(sizeof(u32)), sizeof(u32));
    if (allocation.memory == nullptr) {
      return false;
    }
    std::memcpy(allocation.memory, draws->converted_indices.data(), count * sizeof(u32));
    draw.indices = allocation.buffer;
    draw.index_count = count;
  } else if (call.indexed) {
    draw.indices = index_data.buffer;
    draw.index_header = upload_indices ? 0 : states.indices;
    draw.index_submit = index_submit;
    draw.index_type = encoding.index_32bit ? nri::IndexType::UINT32 : nri::IndexType::UINT16;
    draw.index_count = call.count;
    draw.first_index = first_index;
  }
  xenos::reg::PA_CL_VTE_CNTL vte{};
  vte.value = registers->vertex_transform_control;
  draw.apply_transform = vte.vport_x_scale_ena != 0;

  DrawCall draw_call(draw, states.owner);
  {
    const DrawInProgress in_progress(draws->draws_in_progress);
    owner.Draw(draw_call);
  }
  if (!draw.vertex_copy.empty()) {
    draws->vertex_copies.push_back(std::move(draw.vertex_copy));
  }
  return draw.drawn;
}

void DrawManager::Impl::DrawStreamedVertices(const DrawArguments& call) {
  u32 address = std::exchange(draws->begin_vertices_address, 0);
  u32 size = std::exchange(draws->begin_vertices_size, 0);
  Draw(call);
  if (draws->begin_vertices_size < size) {
    std::swap(draws->begin_vertices_address, address);
    std::swap(draws->begin_vertices_size, size);
  }
  if (address != 0) {
    owner.GetRenderDevice().GetImpl().FreeGuestMemory(address);
  }
}

namespace {

bool WritesDepthStencil(const DrawCallState& state) {
  const auto writes_stencil = [](const StencilFace& face) {
    return face.fail != xenos::StencilOp::kKeep || face.depth_fail != xenos::StencilOp::kKeep ||
           face.pass != xenos::StencilOp::kKeep;
  };
  return (state.depth_test && state.depth_write) ||
         (state.stencil_test && state.stencil_write_mask != 0 &&
          (writes_stencil(state.stencil_front) || writes_stencil(state.stencil_back)));
}

bool WritesTargets(const DrawCallState& state, const RenderTargets& targets) {
  for (u32 i = 0; i < targets.color_count; ++i) {
    if (targets.color_addresses[i] != 0 && state.blend[i].write_mask != 0) {
      return true;
    }
  }
  return targets.depth != nullptr && WritesDepthStencil(state);
}

// Reads one stride at a time, to take no wide load of strides that were just written.
bool HasEqualStrides(const std::array<u32, kernel::xd3d::kStreamCount>& first,
                     const std::array<u32, kernel::xd3d::kStreamCount>& second, u32 stream_mask) {
  for (u32 left = stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    if (first[slot] != second[slot]) {
      return false;
    }
  }
  return true;
}

bool ReadsBlendConstants(const PipelineKey& key) {
  const auto is_constant = [](nri::BlendFactor factor) {
    return factor == nri::BlendFactor::CONSTANT_COLOR ||
           factor == nri::BlendFactor::ONE_MINUS_CONSTANT_COLOR ||
           factor == nri::BlendFactor::CONSTANT_ALPHA ||
           factor == nri::BlendFactor::ONE_MINUS_CONSTANT_ALPHA;
  };
  return std::ranges::any_of(key.blend, [&](const BlendKey& blend) {
    return is_constant(blend.source) || is_constant(blend.destination) ||
           is_constant(blend.source_alpha) || is_constant(blend.destination_alpha);
  });
}

u64 UpdateStateSerial(DrawManagerData& draws, const DrawCallState& state,
                      const RenderTargets& targets, const RecordedState::Values& values) {
  RecordedState& recorded = draws.recorded;
  // Each path below leaves a state in recorded that is equal to state.
  recorded.derived_serial = draws.derived.serial;
  if (recorded.values == values && recorded.targets == targets) {
    if (HasEqualBytes(std::as_bytes(std::span(&recorded.state, 1)),
                      std::as_bytes(std::span(&state, 1)))) {
      return draws.state_serial;
    }
    if (HasEqualState(recorded.state, state)) {
      // The copy has the same padding, so the next draw with this state has equal bytes.
      CopyBytes(recorded.state, state);
      return draws.state_serial;
    }
  }
  recorded.values = values;
  CopyBytes(recorded.targets, targets);
  CopyBytes(recorded.state, state);
  return ++draws.state_serial;
}

}  // namespace

std::optional<DataRange> DrawManager::Impl::FindReadVertices(const DrawCall::Impl& draw,
                                                             const DrawCallState& state,
                                                             const BufferManager::Impl& buffers,
                                                             u32 slot, u32 offset,
                                                             u32 stride) const {
  const xenos::ShaderCache* const cache = owner.GetRenderDevice().GetShaderCache();
  const xenos::ShaderCacheEntry* const shader =
      cache != nullptr ? cache->FindEntry(state.vertex_shader_hash) : nullptr;
  if (shader != nullptr && shader->vertex_buffer_inputs != 0) {
    return std::nullopt;
  }
  i64 first = draw.start;
  i64 last = first + draw.count - 1;
  if (draw.indexed) {
    const u64 index_size = draw.index_encoding.index_32bit ? sizeof(u32) : sizeof(u16);
    const std::span<const std::byte> memory =
        draw.index_memory.empty()
            ? buffers.GetIndexMemory(draw.index_header, (u64{draw.start} + draw.count) * index_size)
            : draw.index_memory;
    if (memory.empty()) {
      return std::nullopt;
    }
    draws->indices.resize(draw.count);
    ReadIndices(memory, draw.index_encoding, draw.start, draws->short_indices, draws->indices);
    const u32 reset_index = draw.registers->primitive_reset_index &
                            (draw.index_encoding.index_32bit ? kIndexMask : 0xFFFFu);
    u32 largest = 0;
    for (const u32 index : draws->indices) {
      const bool resets = draw.primitive_restart && index == reset_index;
      largest = std::max(largest, resets ? 0 : index);
    }
    // From index 0, so that no vertex buffer view starts before its buffer.
    first = draw.base_vertex;
    last = first + largest;
  }
  u32 vertex_size = stride;
  for (const nri::VertexAttributeDesc& attribute : draw.declaration->attributes) {
    if (attribute.streamIndex == slot) {
      constexpr u32 kLargestAttribute = 16;
      vertex_size = std::max(vertex_size, attribute.offset + kLargestAttribute);
    }
  }
  const i64 begin = i64{offset} + first * stride;
  const i64 end = i64{offset} + last * stride + vertex_size;
  if (begin < 0 || end > i64{UINT32_MAX}) {
    return std::nullopt;
  }
  return DataRange{.begin = static_cast<u32>(begin), .end = static_cast<u32>(end)};
}

void DrawManager::Impl::BindStream(const DrawCall::Impl& draw, const DrawCallState& state,
                                   const StateManager::Impl& states,
                                   const BufferManager::Impl& buffers, u32 slot) {
  const StateManager::Impl::Stream& stream = states.streams[slot];
  if (!buffers.GetVertexBinding(stream.buffer, stream.offset, input.streams[slot])) {
    buffers.GetReadVertexBinding(
        stream.buffer, stream.offset,
        FindReadVertices(draw, state, buffers, slot, stream.offset, stream.stride),
        input.streams[slot]);
  }
}

bool DrawManager::Impl::FillVertexInput(const DrawCall::Impl& draw, const DrawCallState& state,
                                        const StateManager::Impl& states,
                                        const BufferManager::Impl& buffers) {
  for (u32 left = input.stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    input.streams[slot] = {};
    input.strides[slot] = 0;
  }
  input.stream_mask = draw.declaration->stream_mask;
  input.declaration = draw.declaration;
  for (u32 left = draw.declaration->stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    if (slot == 0 && draw.vertices.memory != nullptr) {
      input.streams[0] = {.buffer = draw.vertices.buffer,
                          .size = draw.vertices.size,
                          .vertex_buffer_slot = 0,
                          .address = draw.vertices.address};
      input.strides[0] = draw.stride;
    } else if (states.HasStreamData(slot)) {
      BindStream(draw, state, states, buffers, slot);
      input.strides[slot] = states.streams[slot].stride;
    }
  }
  input.vertex_index_offset = draw.indexed ? draw.base_vertex : static_cast<i32>(draw.start);
  bool offset_bindings = true;
  for (u32 left = draw.declaration->stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    if (input.streams[slot].buffer.buffer != nullptr &&
        static_cast<i64>(input.streams[slot].buffer.offset) +
                i64{input.vertex_index_offset} * input.strides[slot] <
            0) {
      offset_bindings = false;
    }
  }
  if (!offset_bindings && owner.GetRenderDevice().GetImpl().host.IsVulkan()) {
    input.vertex_index_offset = 0;
  }
  return offset_bindings;
}

bool DrawManager::Impl::RecordVertices(CommandList& list, const DrawCall::Impl& draw,
                                       const DrawCallState& state, const RenderTargets& targets,
                                       TextureManager::Impl& textures,
                                       const BufferManager::Impl& buffers, bool offset_bindings) {
  RenderDevice::Impl& rs = owner.GetRenderDevice().GetImpl();
  const i32 base = draw.indexed ? draw.base_vertex : static_cast<i32>(draw.start);
  i32 host_base = offset_bindings ? 0 : base;
  // SV_VertexID of Direct3D 12 holds no base vertex, and that of Vulkan does.
  if (offset_bindings && !rs.host.IsVulkan()) {
    std::optional<u64> whole_vertices;
    for (u32 left = draw.declaration->stream_mask; left != 0; left &= left - 1) {
      const u32 slot = static_cast<u32>(std::countr_zero(left));
      const BufferRef& data = input.streams[slot].buffer;
      const u32 stride = input.strides[slot];
      if (stride == 0) {
        continue;
      }
      // The offset of a vertex buffer view must be a multiple of 4.
      if (data.buffer == nullptr || stride % sizeof(u32) != 0) {
        whole_vertices.reset();
        break;
      }
      const u64 vertex =
          static_cast<u64>(static_cast<i64>(data.offset) + i64{base} * stride) / stride;
      if (vertex > u64{std::numeric_limits<i32>::max()} ||
          (whole_vertices && *whole_vertices != vertex)) {
        whole_vertices.reset();
        break;
      }
      whole_vertices = vertex;
    }
    host_base = static_cast<i32>(whole_vertices.value_or(0));
  }

  for (u32 left = draw.declaration->stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    const BufferRef& data = input.streams[slot].buffer;
    nri::VertexBufferDesc view{
        .buffer = &rs.frames.GetZeroBuffer(), .offset = 0, .stride = input.strides[slot]};
    if (data.buffer != nullptr) {
      const i64 offset = static_cast<i64>(data.offset) +
                         (offset_bindings ? (i64{base} - host_base) * input.strides[slot] : 0);
      view = {
          .buffer = data.buffer, .offset = static_cast<u64>(offset), .stride = input.strides[slot]};
    }
    list.SetVertexBuffers(slot, std::span<const nri::VertexBufferDesc>(&view, 1));
  }

  if (draw.indices.buffer != nullptr) {
    BufferRef indices = draw.indices;
    if (draw.index_header != 0 && draw.index_submit != rs.frames.GetSubmitValue()) {
      BufferEncoding encoding;
      BufferManager::Impl::Binding binding;
      buffers.GetIndexBinding(draw.index_header, UINT32_MAX, encoding, binding);
      indices = binding.buffer;
      if (indices.buffer == nullptr) {
        return false;
      }
    }
    // The draws from one memory block keep the same binding.
    const u32 index_size =
        static_cast<u32>(draw.index_type == nri::IndexType::UINT16 ? sizeof(u16) : sizeof(u32));
    u32 first_index = draw.first_index;
    if (indices.offset % index_size == 0) {
      first_index += static_cast<u32>(indices.offset / index_size);
      indices.offset = 0;
    }
    list.SetIndexBuffer(indices, draw.index_type);
    list.DrawIndexed({.indexNum = draw.index_count,
                      .instanceNum = 1,
                      .baseIndex = first_index,
                      .baseVertex = host_base,
                      .baseInstance = {}});
  } else {
    list.Draw({.vertexNum = draw.count,
               .instanceNum = 1,
               .baseVertex = static_cast<u32>(host_base),
               .baseInstance = {}});
  }
  for (u32 i = 0; i < targets.color_count; ++i) {
    if (targets.colors[i] != nullptr && state.blend[i].write_mask != 0) {
      textures.SetLastWritten(*targets.colors[i]);
    }
  }
  if (targets.depth != nullptr && WritesDepthStencil(state)) {
    textures.SetLastWritten(*targets.depth);
  }
  return true;
}

bool DrawManager::Impl::RecordDraw(DrawCall::Impl& draw, const DrawCallState& state) {
  RenderDevice::Impl& rs = owner.GetRenderDevice().GetImpl();
  const StateManager::Impl& states = *rs.state_manager;
  TextureManager::Impl& textures = *rs.texture_manager;
  BufferManager::Impl& buffers = *rs.buffer_manager;
  ShaderManager::Impl& shaders = *rs.shader_manager;
  const xenos::PrimitiveType primitive = draw.primitive;
  if (draw_state::IsPrimitivePolygonal(false, primitive) && state.cull_front && state.cull_back) {
    return true;
  }

  const std::array<u64, 2> selected_shaders{
      state.vertex_shader_hash != draw.vertex_shader_hash ? state.vertex_shader_hash : 0,
      state.pixel_shader_hash != draw.pixel_shader_hash ? state.pixel_shader_hash : 0};
  const auto is_ready = [](const HostTexture* target) {
    return target == nullptr || IsReadyForRendering(*target);
  };
  // True when the list holds the targets, viewport and pipeline of the last draw and this draw has
  // the same targets.
  const auto has_bound_state = [&] {
    const CommandList* const open_list = rs.frames.GetOpenList();
    return open_list != nullptr && !rs.host.IsLost() &&
           draws->bound_list_number == rs.frames.GetListNumber() &&
           draws->bound_count == open_list->GetBindCount() &&
           draws->bound_serial == draws->state_serial && draws->key_serial == draws->state_serial &&
           draws->pipeline != nullptr &&
           draws->pipeline_generation ==
               shaders.pipeline_generation.load(std::memory_order_acquire) &&
           states.IsCurrent(draw.targets) && draws->recorded.targets == draw.targets &&
           std::ranges::all_of(draw.targets.colors, is_ready) && is_ready(draw.targets.depth);
  };
  const auto has_last_values = [&] {
    const RecordedState::Values& last = draws->recorded.values;
    return draws->last_declaration == draw.declaration && draws->last_primitive == primitive &&
           draw.source_vertices.empty() && last.topology == draw.topology &&
           last.primitive_restart == draw.primitive_restart &&
           last.apply_transform == draw.apply_transform &&
           last.vertex_control == draw.registers->vertex_control &&
           last.point_size == draw.registers->point_size &&
           last.point_size_range == draw.registers->point_size_range &&
           last.multisample_mask == draw.registers->multisample_mask &&
           draws->recorded.derived_serial == draws->derived.serial;
  };
  const u64 draw_number = ++draws->draw_count;
  bool constants_updated = false;
  u64 updated_transition_count = 0;
  if (has_last_values() && has_bound_state()) {
    const bool offset_bindings = FillVertexInput(draw, state, states, buffers);
    if (HasEqualStrides(draws->key_strides, input.strides,
                        draws->key_stream_mask | input.stream_mask)) {
      const HostTexture& target = *draw.targets.GetMainTarget();
      const ConstantsUpdate update = UpdateSharedConstants(
          states, textures, shaders, state, draw.guest_constants, draw.registers, target.scale_x,
          target.scale_y, draw.apply_transform, selected_shaders, draws->state_serial);
      if (update == ConstantsUpdate::kFailed) {
        return false;
      }
      // A call of the project can draw, resolve or submit.
      if (update == ConstantsUpdate::kUnchanged ||
          (draws->draw_count == draw_number && has_bound_state())) {
        CommandList& list = *rs.frames.GetOpenList();
        return BindConstants(list, draw.guest_constants) &&
               RecordVertices(list, draw, state, draw.targets, textures, buffers, offset_bindings);
      }
      if (const CommandList* const open_list = rs.frames.GetOpenList();
          draws->draw_count == draw_number && open_list != nullptr &&
          draws->bound_list_number == rs.frames.GetListNumber()) {
        constants_updated = true;
        updated_transition_count = open_list->GetTransitionCount();
      }
    }
  }
  draws->last_declaration = nullptr;

  CommandList* list = nullptr;
  RenderTargets targets = draw.targets;
  u64 list_number = 0;
  const auto reopened = [&] {
    return !rs.frames.IsOpen() || rs.frames.GetListNumber() != list_number;
  };
  for (u32 attempt = 0;; ++attempt) {
    list = rs.GetCommandList();
    if (list == nullptr) {
      return false;
    }
    list_number = rs.frames.GetListNumber();

    if (!states.IsCurrent(targets)) {
      targets = FindDrawTargets(states);
    }
    if (targets.GetMainTarget() == nullptr) {
      REXGPU_WARN_FIRST(1, "a draw with no color target and no depth target is skipped");
      return false;
    }
    for (u32 i = 0; i < targets.color_count; ++i) {
      textures.PrepareForRendering(*targets.colors[i]);
    }
    if (targets.depth != nullptr) {
      textures.PrepareForRendering(*targets.depth);
    }
    // A shader of the project can write to other resources.
    const bool writes_targets = WritesTargets(state, targets);
    if (!writes_targets && !rs.query_manager->HasRunningQueries() &&
        shaders.IsCachedShader(state.vertex_shader_hash) &&
        (state.pixel_shader_hash == 0 || shaders.IsCachedShader(state.pixel_shader_hash))) {
      break;
    }

    const bool clip = shaders.UsesClipPlanes(state, primitive, draw.topology);
    if (clip && draw.topology == nri::Topology::POINT_LIST) {
      xenos::reg::PA_CL_CLIP_CNTL clip_control{};
      clip_control.value = draw.registers->clip_control;
      if (clip_control.ps_ucp_mode != 0) {
        REXGPU_WARN_FIRST(1, "The clip mode {} of points is not supported, their centers are used",
                          u32{clip_control.ps_ucp_mode});
      }
    }

    if (reopened() && attempt == 0) {
      continue;
    }

    if (!draw.source_vertices.empty() && draw.vertices.memory == nullptr) {
      draw.vertices = rs.frames.Allocate(static_cast<u32>(draw.source_vertices.size()), 4);
      if (draw.vertices.memory == nullptr) {
        return false;
      }
      auto* const memory = reinterpret_cast<std::byte*>(draw.vertices.memory);
      CopySwappedWords(memory, draw.vertex_copy.empty() ? draw.source_vertices : draw.vertex_copy);
    }

    const bool offset_bindings = FillVertexInput(draw, state, states, buffers);

    const RecordedState::Values values{
        .declaration = draw.declaration->hash,
        .topology = draw.topology,
        .rectangle_list = primitive == xenos::PrimitiveType::kRectangleList,
        .primitive_restart = draw.primitive_restart,
        .clip_planes = clip,
        .apply_transform = draw.apply_transform,
        .vertex_control = draw.registers->vertex_control,
        .point_size = draw.registers->point_size,
        .point_size_range = draw.registers->point_size_range,
        .multisample_mask = draw.registers->multisample_mask};
    u64 serial = UpdateStateSerial(*draws, state, targets, values);
    const HostTexture& first_target = *targets.GetMainTarget();
    // A second update can call FillSharedConstants again, which can draw its pass twice.
    const bool has_constants = constants_updated && list_number == draws->bound_list_number &&
                               list->GetTransitionCount() == updated_transition_count;
    if (!has_constants &&
        UpdateSharedConstants(states, textures, shaders, state, draw.guest_constants,
                              draw.registers, first_target.scale_x, first_target.scale_y,
                              draw.apply_transform, selected_shaders,
                              serial) == ConstantsUpdate::kFailed) {
      return false;
    }
    if (reopened() && attempt == 0) {
      continue;
    }
    list = rs.GetCommandList();
    if (!states.IsCurrent(targets)) {
      targets = FindDrawTargets(states);
      serial = UpdateStateSerial(*draws, state, targets, values);
    }
    if (list == nullptr || targets.GetMainTarget() == nullptr) {
      return false;
    }
    const u64 bound_list_number = rs.frames.GetListNumber();
    const auto is_bound = [&] {
      return draws->bound_serial == serial && draws->bound_list_number == bound_list_number &&
             draws->bound_count == list->GetBindCount();
    };
    const bool bound = is_bound();
    if (!bound && !BindTargets(textures, *list, targets)) {
      return false;
    }
    if (reopened()) {
      for (u32 slot = 0; slot < kernel::xd3d::kStreamCount; ++slot) {
        if (input.streams[slot].buffer.buffer != nullptr &&
            input.streams[slot].buffer.buffer != draw.vertices.buffer.buffer) {
          BindStream(draw, state, states, buffers, slot);
        }
      }
    }

    if (!bound) {
      const DrawCallState::HostViewport& viewport = state.viewport;
      const i32 scissor_width = std::max(viewport.scissor_right - viewport.scissor_left, 0);
      const i32 scissor_height = std::max(viewport.scissor_bottom - viewport.scissor_top, 0);
      // Vulkan has no empty viewport.
      if (!(viewport.width > 0.0f) || !(viewport.height > 0.0f) || scissor_width == 0 ||
          scissor_height == 0) {
        return true;
      }
      list->SetViewport({.x = viewport.x,
                         .y = viewport.y,
                         .width = viewport.width,
                         .height = viewport.height,
                         .depthMin = viewport.min_depth,
                         .depthMax = viewport.max_depth,
                         .originBottomLeft = {}});
      list->SetScissor({.x = static_cast<i16>(viewport.scissor_left),
                        .y = static_cast<i16>(viewport.scissor_top),
                        .width = static_cast<nri::Dim_t>(scissor_width),
                        .height = static_cast<nri::Dim_t>(scissor_height)});
    }

    const u64 pipeline_generation = shaders.pipeline_generation.load(std::memory_order_acquire);
    bool find_pipeline =
        draws->pipeline == nullptr || draws->pipeline_generation != pipeline_generation;
    if (draws->key_serial != serial ||
        !HasEqualStrides(draws->key_strides, input.strides,
                         draws->key_stream_mask | input.stream_mask)) {
      PipelineDrawInfo draw_info;
      draw_info.topology = values.topology;
      draw_info.rectangle_list = values.rectangle_list;
      draw_info.primitive_restart = values.primitive_restart;
      draw_info.clip_planes = values.clip_planes;
      draw_info.strides = input.strides;
      for (u32 i = 0; i < targets.color_count; ++i) {
        draw_info.colors[i] = targets.colors[i]->format;
      }
      if (targets.depth != nullptr) {
        draw_info.depth = targets.depth->format;
      }
      draw_info.sample_count = static_cast<u8>(targets.GetMainTarget()->info.sample_count);
      draw_info.sample_mask = GetSampleMask(*targets.GetMainTarget(), values.multisample_mask);
      const PipelineKey key =
          ShaderManager::Impl::MakePipelineKey(state, *draw.declaration, draw_info);
      find_pipeline = find_pipeline || draws->pipeline_key != key;
      draws->pipeline_key = key;
      draws->key_serial = serial;
      draws->key_strides = input.strides;
      draws->key_stream_mask = input.stream_mask;
    }
    if (find_pipeline) {
      draws->pipeline = shaders.GetPipeline(draws->pipeline_key);
      draws->pipeline_generation = pipeline_generation;
    }
    if (draws->pipeline == nullptr) {
      return false;
    }
    list->SetPipeline(*draws->pipeline);
    if (!is_bound()) {
      if (draws->pipeline_key.stencil_test) {
        list->SetStencilReference(state.stencil_reference);
      }
      if (ReadsBlendConstants(draws->pipeline_key)) {
        list->SetBlendConstants({state.blend_factor[0], state.blend_factor[1],
                                 state.blend_factor[2], state.blend_factor[3]});
      }
    }
    if (!BindConstants(*list, draw.guest_constants)) {
      return false;
    }

    if (!RecordVertices(*list, draw, state, targets, textures, buffers, offset_bindings)) {
      return false;
    }
    draws->bound_serial = serial;
    draws->bound_list_number = bound_list_number;
    draws->bound_count = list->GetBindCount();
    if (writes_targets) {
      draws->last_declaration = draw.declaration;
      draws->last_primitive = primitive;
    }
    break;
  }
  return true;
}

void DrawManager::Impl::CountCoveredSamples(DrawCall::Impl& draw, const DrawCallState& state) {
  RenderDevice& device = owner.GetRenderDevice();
  const QueryManager::Impl& queries = *device.GetImpl().query_manager;
  if (!queries.HasOpenSlot() || WritesTargets(state, draw.targets)) {
    return;
  }
  CommandList* list = device.GetImpl().GetCommandList();
  if (list == nullptr) {
    return;
  }
  DrawCallState covered = state;
  covered.depth_test = false;
  covered.stencil_test = false;
  queries.BeginCoveredDraw(*list);
  std::ignore = RecordDraw(draw, covered);
  list = device.GetImpl().GetCommandList();
  if (list != nullptr) {
    queries.EndCoveredDraw(*list);
  }
}

DrawCall::DrawCall(Impl& impl, [[maybe_unused]] const StateManager& states)
    : state(impl.derived_state), impl_(impl) {}

xenos::PrimitiveType DrawCall::GetPrimitiveType() const {
  return impl_.primitive;
}

u32 DrawCall::GetVertexStride() const {
  return impl_.project_vertices ? 0 : impl_.stride;
}

u32 DrawCall::GetVertexAddress() const {
  return impl_.vertex_address;
}

std::span<std::byte> DrawCall::GetVertices() {
  if (impl_.project_vertices || impl_.source_vertices.empty()) {
    return {};
  }
  std::vector<std::byte>& copy = impl_.vertex_copy;
  if (copy.empty()) {
    std::vector<std::vector<std::byte>>& unused = impl_.draws.vertex_copies;
    if (!unused.empty()) {
      copy = std::move(unused.back());
      unused.pop_back();
    }
    copy.assign(impl_.source_vertices.begin(), impl_.source_vertices.end());
  }
  return copy;
}

DrawManager::DrawManager(RenderDevice& device)
    : kernel::xd3d::DrawManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

DrawManager::~DrawManager() = default;

bool DrawManager::DrawHostVertices(xenos::PrimitiveType type, std::span<const std::byte> vertices,
                                   u32 stride) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.draws == nullptr || stride == 0 || vertices.size() < stride) {
    return false;
  }
  return impl.Draw({.primitive = type,
                    .count = static_cast<u32>(vertices.size() / stride),
                    .vertices = vertices,
                    .stride = stride,
                    .project_vertices = true,
                    .indices = {}});
}

// Mask index 0 is the vertex constants, 1 the pixel constants.
void DrawManager::Impl::SetFloatConstants(u32 mask_index, u32 first,
                                          std::span<const f32> values) const {
  REX_ASSERT(values.size() % 4 == 0, "A shader float constant has four values");
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return;
  }
  kernel::xd3d::DeviceConstants* device_constants = render_device.GetConstants();
  be_u64* masks = render_device.GetDirtyMasks();
  const u32 count = static_cast<u32>(values.size() / 4);
  if (device_constants == nullptr || masks == nullptr || first >= 256 || count > 256 - first) {
    return;
  }
  be_f32(*floats)[4] =
      mask_index == 0 ? device_constants->vertex_floats : device_constants->pixel_floats;
  u64 groups = 0;
  for (u32 i = 0; i < count; ++i) {
    for (u32 j = 0; j < 4; ++j) {
      floats[first + i][j] = values[i * 4 + j];
    }
    groups |= u64{1} << (63 - (first + i) / 4);
  }
  masks[mask_index] = masks[mask_index] | groups;
}

void DrawManager::SetPixelConstants(u32 first, std::span<const f32> values) {
  GetImpl().SetFloatConstants(1, first, values);
}

void DrawManager::SetVertexConstants(u32 first, std::span<const f32> values) {
  GetImpl().SetFloatConstants(0, first, values);
}

void DrawManager::Impl::ClearTargets(std::span<const kernel::xd3d::Rect> areas, u32 flags,
                                     const nri::Color32f& color, f64 z, u32 stencil,
                                     bool clip) const {
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return;
  }
  const RenderTargets targets = render_device.GetStateManager().GetImpl().FindTargets();
  const u32 color_flags = flags & kClearColorFlags;
  const bool clear_depth = (flags & kClearDepthFlag) != 0 && targets.depth != nullptr;
  const bool clear_stencil = (flags & kClearStencilFlag) != 0 && targets.depth != nullptr;
  std::array<HostTexture*, kernel::xd3d::kRenderTargetCount> present_colors{};
  u32 color_count = 0;
  u32 cleared_colors = 0;
  for (u32 i = 0; i < targets.color_count; ++i) {
    if (targets.colors[i] != nullptr) {
      cleared_colors |= ((color_flags >> i) & 1) << color_count;
      present_colors[color_count++] = targets.colors[i];
    }
  }
  // The title library clears the depth together with the first color target of the flags.
  if (color_flags != 0 ? cleared_colors == 0 : !clear_depth && !clear_stencil) {
    return;
  }
  const std::optional<kernel::xd3d::Rect> bounds =
      clip ? render_device.GetStateManager().GetImpl().GetClearBounds() : std::nullopt;
  std::vector<kernel::xd3d::Rect> clipped;
  if (bounds) {
    if (areas.empty()) {
      clipped.push_back(*bounds);
    } else {
      clipped.assign(areas.begin(), areas.end());
    }
    for (kernel::xd3d::Rect& area : clipped) {
      area.left = std::max<i32>(area.left, bounds->left);
      area.top = std::max<i32>(area.top, bounds->top);
      area.right = std::min<i32>(area.right, bounds->right);
      area.bottom = std::min<i32>(area.bottom, bounds->bottom);
    }
    areas = clipped;
  }
  CommandList* list = device.GetCommandList();
  if (list == nullptr) {
    return;
  }
  TextureManager::Impl& textures = render_device.GetTextureManager().GetImpl();
  std::array<Attachment, kernel::xd3d::kRenderTargetCount> colors{};
  Attachment depth;
  // On Vulkan, the pass ends at the smallest bound target.
  PixelSize pass_size{UINT32_MAX, UINT32_MAX};
  const auto limit_pass = [&device, &textures, &pass_size](HostTexture& target) {
    // This can create the target again at the resolution scale.
    textures.GetAttachment(target);
    if (device.host.IsVulkan()) {
      pass_size.width = std::min(pass_size.width, target.info.width);
      pass_size.height = std::min(pass_size.height, target.info.height);
    }
  };
  for (u32 i = 0; i < color_count; ++i) {
    limit_pass(*present_colors[i]);
  }
  if (targets.depth != nullptr) {
    limit_pass(*targets.depth);
  }
  const auto covers = [&areas](const HostTexture& target) {
    return areas.empty() || (areas.size() == 1 && areas[0].left <= 0 && areas[0].top <= 0 &&
                             areas[0].right >= static_cast<i32>(target.title_width) &&
                             areas[0].bottom >= static_cast<i32>(target.title_height));
  };
  bool covers_all = (!clear_depth && !clear_stencil) || covers(*targets.depth);
  for (u32 i = 0; i < color_count; ++i) {
    covers_all = covers_all && ((cleared_colors & (1u << i)) == 0 || covers(*present_colors[i]));
  }
  if (covers_all) {
    areas = {};
  }
  const HostTexture& main_target = *targets.GetMainTarget();
  const auto replaces = [&areas, &pass_size, &covers, &main_target](const HostTexture& target) {
    // The areas have the scale of the main target.
    const bool scaled = areas.empty() || (target.scale_x == main_target.scale_x &&
                                          target.scale_y == main_target.scale_y);
    return scaled && covers(target) && target.info.width <= pass_size.width &&
           target.info.height <= pass_size.height;
  };
  // A new target can take the content of a target that the clear replaces.
  for (const bool replaced : {false, true}) {
    for (u32 i = 0; i < color_count; ++i) {
      const bool selected = (cleared_colors & (1u << i)) != 0;
      if ((selected && replaces(*present_colors[i])) == replaced) {
        textures.PrepareForRendering(*present_colors[i], replaced);
      }
    }
  }
  if (targets.depth != nullptr) {
    textures.PrepareForRendering(
        *targets.depth, clear_depth && (clear_stencil || !HasStencil(targets.depth->info.format)) &&
                            replaces(*targets.depth));
  }
  list = device.GetCommandList();
  if (list == nullptr) {
    return;
  }
  for (u32 i = 0; i < color_count; ++i) {
    colors[i] = textures.GetAttachment(*present_colors[i]);
  }
  if (targets.depth != nullptr) {
    depth = textures.GetAttachment(*targets.depth);
  }
  list->SetTargets(std::span<const Attachment>(colors.data(), color_count), depth);
  for (u32 i = 0; i < color_count; ++i) {
    if ((cleared_colors & (1u << i)) != 0) {
      textures.SetLastWritten(*present_colors[i]);
    }
  }
  if (clear_depth || clear_stencil) {
    textures.SetLastWritten(*targets.depth);
  }

  const std::optional<f32> depth_value =
      clear_depth ? std::optional<f32>(static_cast<f32>(z)) : std::nullopt;
  const std::optional<u8> stencil_value =
      clear_stencil ? std::optional<u8>(static_cast<u8>(stencil)) : std::nullopt;
  if (areas.empty()) {
    for (u32 i = 0; i < color_count; ++i) {
      if ((cleared_colors & (1u << i)) != 0) {
        list->ClearColor(i, color);
      }
    }
    if (clear_depth || clear_stencil) {
      list->ClearDepthStencil(depth_value, stencil_value);
    }
  } else {
    std::array<nri::ClearAttachmentDesc, kernel::xd3d::kRenderTargetCount + 1> clears{};
    u32 clear_count = 0;
    for (u32 i = 0; i < color_count; ++i) {
      if ((cleared_colors & (1u << i)) == 0) {
        continue;
      }
      nri::ClearAttachmentDesc& clear = clears[clear_count++];
      clear.value.color.f = color;
      clear.planes = nri::PlaneBits::COLOR;
      clear.colorAttachmentIndex = static_cast<u8>(i);
    }
    const bool has_stencil = depth.has_stencil && clear_stencil;
    if (clear_depth || has_stencil) {
      nri::ClearAttachmentDesc& clear = clears[clear_count++];
      clear.value.depthStencil = {depth_value.value_or(0.0f), stencil_value.value_or(u8{0})};
      clear.planes = clear_depth && has_stencil ? nri::PlaneBits::DEPTH | nri::PlaneBits::STENCIL
                     : clear_depth              ? nri::PlaneBits::DEPTH
                                                : nri::PlaneBits::STENCIL;
    }
    std::vector<nri::Rect> host;
    host.reserve(areas.size());
    for (const kernel::xd3d::Rect& area : areas) {
      const i32 left = ScaleCoordinate(area.left, main_target.scale_x, main_target.info.width);
      const i32 top = ScaleCoordinate(area.top, main_target.scale_y, main_target.info.height);
      const i32 right = ScaleCoordinate(area.right, main_target.scale_x, main_target.info.width);
      const i32 bottom = ScaleCoordinate(area.bottom, main_target.scale_y, main_target.info.height);
      if (right > left && bottom > top) {
        host.push_back({.x = static_cast<i16>(left),
                        .y = static_cast<i16>(top),
                        .width = static_cast<nri::Dim_t>(right - left),
                        .height = static_cast<nri::Dim_t>(bottom - top)});
      }
    }
    list->ClearRects(std::span<const nri::ClearAttachmentDesc>(clears.data(), clear_count), host);
  }
  // The clear changes the layout of its targets when the next pass begins.
  ResetPreparedTextures();
}

i32 DrawManager::Clear(u32 rect_count, MappedPtr<const kernel::xd3d::Rect> rects, u32 flags,
                       u32 color, f64 z, u32 stencil, [[maybe_unused]] u32 edram_clear) {
  std::span<const kernel::xd3d::Rect> areas;
  if (rects) {
    if (rect_count == 0) {
      return 0;
    }
    areas = {static_cast<const kernel::xd3d::Rect*>(rects), rect_count};
  }
  GetImpl().ClearTargets(areas, flags, ToColor(color), z, stencil, true);
  return 0;
}

void DrawManager::ClearF(u32 flags, MappedPtr<const kernel::xd3d::Rect> rect,
                         MappedPtr<const be_f32> color, f64 z, u32 stencil) {
  std::span<const kernel::xd3d::Rect> areas;
  if (rect) {
    areas = {static_cast<const kernel::xd3d::Rect*>(rect), 1};
  }
  GetImpl().ClearTargets(areas, flags, ReadColor(color), z, stencil, true);
}

i32 DrawManager::DrawVertices(u32 primitive_type, u32 start_vertex, u32 vertex_count) {
  GetImpl().Draw({.primitive = static_cast<xenos::PrimitiveType>(primitive_type),
                  .count = vertex_count,
                  .start = start_vertex,
                  .vertices = {},
                  .indices = {}});
  return 0;
}

i32 DrawManager::DrawIndexedVertices(u32 primitive_type, i32 base_vertex, u32 start_index,
                                     u32 index_count) {
  GetImpl().Draw({.primitive = static_cast<xenos::PrimitiveType>(primitive_type),
                  .count = index_count,
                  .start = start_index,
                  .base_vertex = base_vertex,
                  .indexed = true,
                  .vertices = {},
                  .indices = {}});
  return 0;
}

i32 DrawManager::DrawVerticesUP(u32 primitive_type, u32 vertex_count, u32 data, u32 stride) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  const u64 size = u64{vertex_count} * stride;
  if (!device.IsRunning() || impl.draws == nullptr || data == 0 || size == 0 || size > UINT32_MAX) {
    return 0;
  }
  const auto* source = render_device.GetMemory().GetView().TranslateVirtual<const std::byte*>(data);
  impl.Draw({.primitive = static_cast<xenos::PrimitiveType>(primitive_type),
             .count = vertex_count,
             .vertices = {source, static_cast<size_t>(size)},
             .stride = stride,
             .vertex_address = data,
             .indices = {}});
  return 0;
}

i32 DrawManager::DrawIndexedVerticesUP(u32 primitive_type, u32 first_vertex, u32 vertex_count,
                                       u32 index_count, u32 index_data, u32 index_format,
                                       u32 vertex_data, u32 stride) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  const bool wide = index_format == kIndexFormat32;
  const u64 vertex_size = u64{vertex_count} * stride;
  const u64 index_size = u64{index_count} * (wide ? sizeof(u32) : sizeof(u16));
  if (!device.IsRunning() || impl.draws == nullptr || index_data == 0 || vertex_data == 0 ||
      vertex_size == 0 || index_size == 0 || std::max(vertex_size, index_size) > UINT32_MAX) {
    return 0;
  }
  const kernel::MemoryView view = render_device.GetMemory().GetView();
  const u32 vertices = vertex_data + first_vertex * stride;
  impl.Draw({.primitive = static_cast<xenos::PrimitiveType>(primitive_type),
             .count = index_count,
             .base_vertex = -static_cast<i32>(first_vertex),
             .indexed = true,
             .vertices = {view.TranslateVirtual<const std::byte*>(vertices),
                          static_cast<size_t>(vertex_size)},
             .stride = stride,
             .vertex_address = vertices,
             .indices = {view.TranslateVirtual<const std::byte*>(index_data),
                         static_cast<size_t>(index_size)},
             .wide_indices = wide});
  return 0;
}

u32 DrawManager::BeginVertices(u32 primitive_type, u32 vertex_count, u32 stride) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.draws == nullptr) {
    return 0;
  }
  DrawManagerData& draws = *impl.draws;
  draws.pending_count = 0;
  draws.pending_index_count = 0;
  const u64 size = u64{vertex_count} * stride;
  if (size == 0 || size > UINT32_MAX) {
    return 0;
  }
  if (draws.begin_vertices_size < size) {
    u32 address = 0;
    device.AllocateOrReclaim(
        [&] { address = device.AllocateGuestMemory(static_cast<u32>(size), 32); });
    if (address == 0) {
      return 0;
    }
    device.FreeGuestMemory(draws.begin_vertices_address);
    draws.begin_vertices_address = address;
    draws.begin_vertices_size = static_cast<u32>(size);
  }
  draws.pending_primitive = static_cast<xenos::PrimitiveType>(primitive_type);
  draws.pending_count = vertex_count;
  draws.pending_stride = stride;
  return draws.begin_vertices_address;
}

i32 DrawManager::EndVertices() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.draws == nullptr || impl.draws->pending_count == 0 ||
      impl.draws->pending_index_count != 0) {
    return 0;
  }
  DrawManagerData& draws = *impl.draws;
  const u32 count = std::exchange(draws.pending_count, 0);
  const u32 stride = draws.pending_stride;
  const auto* source = render_device.GetMemory().GetView().TranslateVirtual<const std::byte*>(
      draws.begin_vertices_address);
  impl.DrawStreamedVertices({.primitive = draws.pending_primitive,
                             .count = count,
                             .vertices = {source, size_t{count} * stride},
                             .stride = stride,
                             .indices = {}});
  return 0;
}

i32 DrawManager::BeginIndexedVertices(u32 primitive_type, i32 base_vertex, u32 vertex_count,
                                      u32 index_count, u32 index_format, u32 stride,
                                      MappedPtr<be_u32> index_data, MappedPtr<be_u32> vertex_data) {
  if (index_data) {
    *index_data = 0;
  }
  if (vertex_data) {
    *vertex_data = 0;
  }
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.draws == nullptr) {
    return kOutOfMemoryResult;
  }
  DrawManagerData& draws = *impl.draws;
  draws.pending_count = 0;
  draws.pending_index_count = 0;
  const bool wide = index_format == kIndexFormat32;
  const u64 vertex_size = u64{vertex_count} * stride;
  const u64 index_size = u64{index_count} * (wide ? sizeof(u32) : sizeof(u16));
  const u64 index_offset = rex::AlignUp(vertex_size, u64{kStreamedDataAlignment});
  const u64 size = index_offset + index_size;
  if (!index_data || !vertex_data || vertex_size == 0 || index_size == 0 || size > UINT32_MAX) {
    return kOutOfMemoryResult;
  }
  if (draws.begin_vertices_size < size) {
    u32 address = 0;
    device.AllocateOrReclaim([&] {
      address = device.AllocateGuestMemory(static_cast<u32>(size), kStreamedDataAlignment);
    });
    if (address == 0) {
      return kOutOfMemoryResult;
    }
    device.FreeGuestMemory(draws.begin_vertices_address);
    draws.begin_vertices_address = address;
    draws.begin_vertices_size = static_cast<u32>(size);
  }
  draws.pending_primitive = static_cast<xenos::PrimitiveType>(primitive_type);
  draws.pending_count = vertex_count;
  draws.pending_stride = stride;
  draws.pending_index_count = index_count;
  draws.pending_index_offset = static_cast<u32>(index_offset);
  draws.pending_base_vertex = base_vertex;
  draws.pending_wide_indices = wide;
  *vertex_data = draws.begin_vertices_address;
  *index_data = draws.begin_vertices_address + draws.pending_index_offset;
  return 0;
}

void DrawManager::EndIndexedVertices() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.draws == nullptr || impl.draws->pending_index_count == 0) {
    return;
  }
  DrawManagerData& draws = *impl.draws;
  const u32 vertex_count = std::exchange(draws.pending_count, 0);
  const u32 index_count = std::exchange(draws.pending_index_count, 0);
  const u32 stride = draws.pending_stride;
  const auto* source = render_device.GetMemory().GetView().TranslateVirtual<const std::byte*>(
      draws.begin_vertices_address);
  const size_t element = draws.pending_wide_indices ? sizeof(u32) : sizeof(u16);
  impl.DrawStreamedVertices(
      {.primitive = draws.pending_primitive,
       .count = index_count,
       .base_vertex = draws.pending_base_vertex,
       .indexed = true,
       .vertices = {source, size_t{vertex_count} * stride},
       .stride = stride,
       .indices = {source + draws.pending_index_offset, index_count * element},
       .wide_indices = draws.pending_wide_indices});
}

i32 DrawManager::BeginTiling(u32 flags, [[maybe_unused]] u32 count,
                             [[maybe_unused]] MappedPtr<const kernel::xd3d::Rect> rects,
                             MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil) {
  if ((flags & kSkipFirstTileClear) == 0) {
    constexpr u32 kDepthFlags = kClearDepthFlag | kClearStencilFlag;
    const nri::Color32f color = ReadColor(clear_color);
    if ((flags & kOnePassZPass) != 0) {
      // The title library clears the depth of this mode on its own, also without a color target.
      GetImpl().ClearTargets({}, kDepthFlags, color, clear_z, clear_stencil, false);
      GetImpl().ClearTargets({}, kClearColorFlags, color, clear_z, clear_stencil, false);
    } else {
      GetImpl().ClearTargets({}, kClearColorFlags | kDepthFlags, color, clear_z, clear_stencil,
                             false);
    }
  }
  SetWholeViewport(GetRenderDevice().GetStateManager());
  return 0;
}

i32 DrawManager::EndTiling(u32 resolve_flags,
                           [[maybe_unused]] MappedPtr<const kernel::xd3d::Rect> rects, u32 texture,
                           MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil,
                           u32 parameters) {
  i32 result = 0;
  if (texture != 0) {
    result = GetRenderDevice().GetTextureManager().Resolve(
        resolve_flags, {}, texture, {}, 0, 0, clear_color, clear_z, clear_stencil, parameters);
  }
  SetWholeViewport(GetRenderDevice().GetStateManager());
  return result;
}

void DrawManager::BeginZPass([[maybe_unused]] u32 flags) {}

i32 DrawManager::EndZPass() {
  return 0;
}

Result<void> DrawManager::OnAttachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (impl.draws == nullptr) {
    impl.draws = CreateDrawManagerData();
  }
  if (impl.constants == nullptr) {
    impl.constants = CreateConstantBufferData();
  }
  if (impl.fullscreen == nullptr) {
    impl.fullscreen = CreateFullscreenData();
  }
  impl.draws->pipeline = nullptr;
  impl.draws->last_declaration = nullptr;
  impl.draws->derived = {};
  impl.input = {};
  impl.MarkAllDirty();
  return Ok();
}

void DrawManager::OnDetachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  if (device.abandoned) {
    return;
  }
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (impl.draws != nullptr) {
    impl.draws->pipeline = nullptr;
    impl.draws->begin_vertices_address = 0;
    impl.draws->begin_vertices_size = 0;
    impl.draws->pending_count = 0;
    impl.draws->pending_index_count = 0;
    for (auto& [key, buffer] : impl.draws->patterns) {
      device.frames.DestroyDeferred(std::move(buffer));
    }
    impl.draws->patterns.clear();
    impl.draws->unread_targets = {};
  }
}

void DrawManager::Draw(DrawCall& draw) {
  if (!std::exchange(draw.impl_.base_called, true)) {
    Impl& impl = GetImpl();
    draw.impl_.drawn = impl.RecordDraw(draw.impl_, draw.state);
    if (draw.impl_.drawn && impl.query_slot_open) {
      impl.CountCoveredSamples(draw.impl_, draw.state);
    }
  }
}

void DrawManager::OverrideDrawState([[maybe_unused]] DrawCallState& state) {}

void DrawManager::OverrideSamplerState([[maybe_unused]] u32 slot,
                                       [[maybe_unused]] SamplerState& sampler) {}

void DrawManager::FillSharedConstants([[maybe_unused]] std::span<std::byte> constants) {}

}  // namespace rex::gpu::xd3d
