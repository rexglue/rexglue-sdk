/**
 * @file        gpu/xd3d/resolve.cpp
 * @brief       Pending resolves, resolve copies and the first clear of a render target
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/gpu/xd3d.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kResolveTargetMask = 0x3;
constexpr u32 kResolveDepthStencil = 0x4;
constexpr u32 kResolveFragmentShift = 4;
constexpr u32 kResolveFragmentMask = 0x7;
constexpr u32 kResolveClearTarget = 0x100;
constexpr u32 kResolveClearDepthStencil = 0x200;
constexpr u32 kResolveSkipCopy = 0x2000;
constexpr u32 kResolveExponentBiasShift = 26;
constexpr i32 kResolveAlignment = 8;

u32 GetScaledSize(u32 size, f32 scale) {
  return static_cast<u32>(std::lround(static_cast<f32>(size) * scale));
}

bool HasTitleSize(const HostTexture& texture) {
  return texture.info.title_width != 0 && texture.info.title_height != 0;
}

// The value of ResolveCopy::sample_mask for the fragment selection in the flags of a resolve.
u32 GetResolveSampleMask(u32 flags, const HostTexture& source) {
  const u32 title_count = source.title_sample_count;
  const u32 host_count = source.info.sample_count;
  // One host sample stands for a depth sample of the title, to keep the depths of two surfaces
  // apart at an edge.
  const bool depth = IsDepth(source.info.format);
  if (host_count <= 1 || title_count <= 1) {
    return depth ? 1 : 0;
  }
  const u32 fragments = (flags >> kResolveFragmentShift) & kResolveFragmentMask;
  static constexpr std::array<u8, 8> kSomeOfTwo{0x3, 0x1, 0x2, 0x3, 0x3, 0x3, 0x3, 0x3};
  static constexpr std::array<u8, 8> kSomeOfFour{0xF, 0x1, 0x2, 0x4, 0x8, 0x3, 0xC, 0xF};
  const u32 selected = title_count == 2 ? kSomeOfTwo[fragments] : kSomeOfFour[fragments];
  u32 mask = 0;
  for (u32 sample = 0; sample < title_count; ++sample) {
    if ((selected & (1u << sample)) != 0) {
      const u32 samples = GetHostSamples(title_count, sample, host_count);
      mask |= depth ? samples & (0u - samples) : samples;
    }
  }
  return mask;
}

// The exponent of a resolve and that of the surface, which the draws to it do not apply.
i32 GetResolveExponent(u32 flags, const HostTexture& source) {
  return (static_cast<i32>(flags) >> static_cast<i32>(kResolveExponentBiasShift)) +
         source.exponent_bias;
}

// The depth and the stencil of a surface become the bits of an 8_8_8_8 texture.
bool CanResolve(const HostTexture& source, const HostTexture& destination) {
  const bool depth = IsDepth(source.info.format);
  return depth == IsDepth(destination.info.format) ||
         (depth && rex::xenos::GetBaseFormat(GetTitleFormat(destination.title_format)) ==
                       xenos::TextureFormat::k_8_8_8_8);
}

// The exchange of red and blue for the resolve that CopyResolve copies, none outside of it. An
// override can pass another source than the resolved surface.
std::optional<bool> GetResolveSwap(const HostTexture& destination, const HostTexture& source) {
  if (!destination.copy_swaps_red_blue) {
    return std::nullopt;
  }
  const bool same_order =
      HasExchangedColors(*destination.copy_source) == HasExchangedColors(source);
  return *destination.copy_swaps_red_blue == same_order;
}

// Clears every level and layer. The caller sets the content flags.
void ClearLevels(HostDevice& host, FrameRing& frames, CommandList& list, HostTexture& texture,
                 const nri::Color32f& color, f32 depth) {
  for (u32 level = 0; level < texture.info.levels; ++level) {
    const u32 layers = GetSliceCount(texture.info, level);
    for (u32 layer = 0; layer < layers; ++layer) {
      PassTarget target = GetPassTarget(host, texture, level, layer);
      if (!target.attachment) {
        continue;
      }
      if (target.depth) {
        list.SetTargets(Attachment{}, target.attachment);
        list.ClearDepthStencil(depth, u8{0});
      } else {
        list.SetTargets(target.attachment, Attachment{});
        list.ClearColor(0, color);
      }
      list.UnbindTargets();
      frames.DestroyDeferred(std::move(target.view));
    }
  }
}

void ClearUndefinedContent(HostDevice& host, FrameRing& frames, CommandList& list,
                           HostTexture& texture) {
  if (texture.attachment == nullptr) {
    return;
  }
  const f32 depth =
      GetTitleFormat(texture.title_format) == xenos::TextureFormat::k_24_8_FLOAT ? 0.0f : 1.0f;
  ClearLevels(host, frames, list, texture, {}, depth);
  texture.content_undefined = false;
}

}  // namespace

bool IsGammaSurface(const HostTexture& texture) {
  constexpr nri::Format kColor = nri::Format::RGBA8_UNORM;
  return texture.surface &&
         (GetTitleFormat(texture.title_format) == xenos::TextureFormat::k_8_8_8_8_GAMMA_EDRAM ||
          GetLinearFormat(texture.title_format, kColor) != kColor);
}

bool HasExchangedColors(const HostTexture& texture) {
  if (texture.surface || texture.title_format == 0 || IsDepth(texture.info.format) ||
      IsBlockCompressed(texture.info.format)) {
    return false;
  }
  bool reversed = false;
  std::ignore = GetHostFormat(texture.title_format, reversed);
  return reversed != texture.bgra;
}

bool ClampsResolvedColor(const HostTexture& surface, const HostTexture& texture) {
  if (GetTitleFormat(surface.title_format) != xenos::TextureFormat::k_2_10_10_10_FLOAT_EDRAM) {
    return false;
  }
  const auto is_rgba8 = [](HostFormat format) {
    return format == HostFormat::kRGBA8 || format == HostFormat::kBGRA8;
  };
  const HostFormat base_format = GetDefaultHostFormat(texture);
  return texture.info.format == base_format ||
         (is_rgba8(texture.info.format) && is_rgba8(base_format));
}

bool HasLinearValues(const HostTexture& texture) {
  return texture.linear_content || IsGammaSurface(texture);
}

u32 GetHostSamples(u32 title_count, u32 title_sample, u32 host_count) {
  // The samples of the title are top and bottom.
  static constexpr std::array<std::array<u8, 2>, 3> kOfTwo{{{0x2, 0x1}, {0x3, 0xC}, {0xA9, 0x56}}};
  // The samples of the title are top left, bottom left, top right and bottom right.
  static constexpr std::array<std::array<u8, 4>, 3> kOfFour{
      {{0x2, 0x1, 0x2, 0x1}, {0x1, 0x4, 0x2, 0x8}, {0x28, 0x12, 0x81, 0x44}}};
  const size_t row = host_count == 2 ? 0 : host_count == 4 ? 1 : 2;
  return title_count == 2 ? kOfTwo[row][title_sample & 1] : kOfFour[row][title_sample & 3];
}

Attachment GetExistingAttachment(HostTexture& texture) {
  if (texture.attachment == nullptr) {
    return {};
  }
  return {.texture = texture.texture.get(),
          .view = texture.attachment.get(),
          .state = &texture.state,
          .has_stencil = HasStencil(texture.info.format)};
}

void TextureManager::Impl::PrepareForSampling(HostTexture& texture) {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (texture.resolve_source != nullptr) {
    CopyPendingResolve(texture);
  }
  CopyStartContent(texture);
  const bool clear = texture.content_undefined && texture.attachment != nullptr;
  if (texture.texture == nullptr || (!clear && texture.state.layout == kStateShaderRead.layout)) {
    return;
  }
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return;
  }
  if (clear) {
    ClearUndefinedContent(render.host, render.frames, *list, texture);
    owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  }
  list->Transition(texture, kStateShaderRead);
}

void TextureManager::Impl::PrepareForRendering(HostTexture& target, bool replaces_content) {
  if (IsReadyForRendering(target)) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  // GetAttachment can create the texture again at the resolution scale.
  GetAttachment(target);
  replaces_content = replaces_content && target.attachment != nullptr && target.info.levels == 1 &&
                     !target.volume && GetLayerCount(target.info) == 1;
  if (target.resolve_source != nullptr) {
    if (replaces_content && target.resolve_destinations.empty()) {
      std::erase(target.resolve_source->resolve_destinations, &target);
      target.resolve_source = nullptr;
      render.texture_generation.fetch_add(1, std::memory_order_relaxed);
    } else {
      CopyPendingResolve(target);
    }
  }
  if (!target.resolve_destinations.empty()) {
    CopyPendingResolvesFrom(target, replaces_content);
  }
  if (target.attachment == nullptr) {
    return;
  }
  if (replaces_content) {
    target.takes_content = false;
    target.content_source = nullptr;
    target.content_undefined = false;
    return;
  }
  CopyStartContent(target);
  if (target.content_undefined) {
    if (CommandList* list = render.GetCommandList()) {
      ClearUndefinedContent(render.host, render.frames, *list, target);
      owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
    }
  }
}

void TextureManager::Impl::CopyPendingResolve(HostTexture& destination) {
  HostTexture* source = destination.resolve_source;
  if (source == nullptr) {
    return;
  }
  auto& render = owner.GetRenderDevice().GetImpl();
  std::erase(source->resolve_destinations, &destination);
  destination.resolve_source = nullptr;
  render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  CopyPendingResolve(*source);
  if (source->texture == nullptr || destination.texture == nullptr || source->content_undefined) {
    return;
  }
  const u64 source_serial = source->write_serial;
  // A copy pass samples the source, which takes a later picture only after the copy.
  const bool takes_content = std::exchange(source->takes_content, false);
  const u32 level = std::min(destination.resolve_level, destination.info.levels - 1);
  const u32 layer = std::min(destination.resolve_layer, GetLayerCount(destination.info) - 1);
  const u32 width = std::min(source->title_width, GetLevelSize(destination.title_width, level));
  const u32 height = std::min(source->title_height, GetLevelSize(destination.title_height, level));
  CopyResolve({.destination = &destination,
               .level = level,
               .layer = layer,
               .destination_x = 0,
               .destination_y = 0,
               .source = source,
               .source_x = 0,
               .source_y = 0,
               .source_width = GetScaledSize(width, source->scale_x),
               .source_height = GetScaledSize(height, source->scale_y),
               .color_scale = destination.resolve_exponent_scale,
               .sample_mask = destination.resolve_sample_mask},
              destination.resolve_swaps_red_blue);
  source->takes_content = takes_content;
  SetLastWritten(destination);
  destination.copied_source_serial = source_serial;
  destination.copied_write_serial = destination.write_serial;
}

bool TextureManager::Impl::PrepareResolveDestination(HostTexture& texture,
                                                     const HostTexture& source, bool covered) {
  if (!CanResolve(source, texture)) {
    return false;
  }
  if (texture.from_title_header) {
    std::ignore = LoadTitleLevels(texture, 0, texture.first_level);
    const bool replaces_content =
        covered && texture.info.dimension == TextureDimension::k2D && texture.info.levels == 1;
    if (!IsDepth(texture.info.format) && !IsBlockCompressed(texture.info.format)) {
      bool reversed = false;
      std::ignore = GetHostFormat(texture.title_format, reversed);
      const bool bgra = replaces_content ? reversed : texture.bgra;
      if (!texture.volume && (texture.attachment == nullptr || texture.bgra != bgra)) {
        MakeRenderTarget(texture, bgra);
      }
    }
    if (replaces_content) {
      texture.memory_hash.reset();
    }
  } else if (!texture.surface && texture.title_address != 0) {
    if (const auto header = owner.GetRenderDevice().GetMemory().Load<kernel::xd3d::TextureHeader>(
            texture.title_address)) {
      std::ignore = ReadHeaderFormat(texture, *header);
    }
  }
  return HasExchangedColors(texture) != HasExchangedColors(source) && !IsDepth(source.info.format);
}

void TextureManager::Impl::QueueResolve(HostTexture& destination, u32 flags, u32 level, u32 layer,
                                        bool swap_red_blue) {
  auto& render = owner.GetRenderDevice().GetImpl();
  auto& states = owner.GetRenderDevice().GetStateManager().GetImpl();
  const u32 address = (flags & kResolveDepthStencil) != 0
                          ? states.depth
                          : states.targets[flags & kResolveTargetMask];
  HostTexture* source = owner.GetHostTexture(address);
  if (source == nullptr || source == &destination || source->texture == nullptr) {
    return;
  }
  CopyStartContent(*source);
  const bool smaller = source->title_width < GetLevelSize(destination.title_width, level) ||
                       source->title_height < GetLevelSize(destination.title_height, level);
  if (destination.resolve_source != nullptr &&
      (destination.resolve_level != level || destination.resolve_layer != layer ||
       (smaller && destination.resolve_source != source))) {
    CopyPendingResolve(destination);
  }
  CopyPendingResolvesFrom(destination);
  if (!FollowSourceScale(destination, *source)) {
    GetAttachment(destination, source);
  }
  if (destination.resolve_source != nullptr) {
    std::erase(destination.resolve_source->resolve_destinations, &destination);
  }
  HashTitleMemory(destination);
  const f32 exponent_scale = std::ldexp(1.0f, GetResolveExponent(flags, *source));
  const u32 sample_mask = GetResolveSampleMask(flags, *source);
  const bool same_copy = destination.resolve_level == level && destination.resolve_layer == layer &&
                         destination.resolve_swaps_red_blue == swap_red_blue &&
                         destination.resolve_sample_mask == sample_mask &&
                         destination.resolve_exponent_scale == exponent_scale;
  if (destination.resolve_source == nullptr && same_copy && source->write_serial != 0 &&
      destination.copied_source_serial == source->write_serial &&
      destination.copied_write_serial == destination.write_serial) {
    return;
  }
  const bool changed = destination.resolve_source != source || !same_copy;
  destination.resolve_source = source;
  source->resolve_destinations.push_back(&destination);
  destination.resolve_level = level;
  destination.resolve_layer = layer;
  destination.resolve_swaps_red_blue = swap_red_blue;
  destination.resolve_sample_mask = sample_mask;
  destination.resolve_exponent_scale = exponent_scale;
  if (changed) {
    render.texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

i32 TextureManager::Resolve(u32 flags, MappedPtr<const kernel::xd3d::Rect> source, u32 texture,
                            MappedPtr<const kernel::xd3d::Point> destination, u32 level, u32 slice,
                            MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil,
                            u32 parameters) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return 0;
  }
  Impl& impl = GetImpl();
  auto& states = GetRenderDevice().GetStateManager().GetImpl();
  auto& draw = GetRenderDevice().GetDrawManager().GetImpl();
  if (parameters != 0) {
    REXGPU_WARN_FIRST(1, "The clear of a resolve does not use the formats of its parameters");
  }

  const bool depth = (flags & kResolveDepthStencil) != 0;
  const bool clear_target = !depth && (flags & kResolveClearTarget) != 0;
  const bool clear_depth = (flags & kResolveClearDepthStencil) != 0;
  std::optional<kernel::xd3d::Rect> area;
  if (source) {
    area = *source;
  } else if (const HostTexture* sized = texture != 0 ? GetHostTexture(texture) : nullptr) {
    area = kernel::xd3d::Rect{.left = 0,
                              .top = 0,
                              .right = static_cast<i32>(GetLevelSize(sized->title_width, level)),
                              .bottom = static_cast<i32>(GetLevelSize(sized->title_height, level))};
  }
  if (area) {
    constexpr i32 kLastEdge = INT32_MAX - (kResolveAlignment - 1);
    area->right = AlignUp(std::min<i32>(area->right, kLastEdge), kResolveAlignment);
    area->bottom = AlignUp(std::min<i32>(area->bottom, kLastEdge), kResolveAlignment);
  }

  HostTexture* from =
      GetHostTexture(depth ? states.depth : states.targets[flags & kResolveTargetMask]);
  HostTexture* to =
      texture != 0 && (flags & kResolveSkipCopy) == 0 ? GetHostTexture(texture) : nullptr;
  if (from != nullptr && to != nullptr && from != to && from->texture != nullptr &&
      to->texture != nullptr) {
    const i32 left = source && area ? std::max<i32>(area->left, 0) : 0;
    const i32 top = source && area ? std::max<i32>(area->top, 0) : 0;
    const i32 right = source && area
                          ? std::min<i32>(area->right, static_cast<i32>(from->title_width))
                          : static_cast<i32>(from->title_width);
    const i32 bottom = source && area
                           ? std::min<i32>(area->bottom, static_cast<i32>(from->title_height))
                           : static_cast<i32>(from->title_height);
    const i32 x = destination ? std::max<i32>(destination->x, 0) : 0;
    const i32 y = destination ? std::max<i32>(destination->y, 0) : 0;
    const bool whole = left == 0 && top == 0 && x == 0 && y == 0 &&
                       right == static_cast<i32>(from->title_width) &&
                       bottom == static_cast<i32>(from->title_height);
    const bool swap_red_blue = impl.PrepareResolveDestination(
        *to, *from,
        whole && from->title_width >= to->title_width && from->title_height >= to->title_height);
    if (whole && !to->volume) {
      impl.QueueResolve(*to, flags, level, slice, swap_red_blue);
    } else if (right > left && bottom > top) {
      impl.GetAttachment(*to, from);
      impl.PrepareForRendering(*to);
      impl.PrepareForSampling(*from);
      const u32 mip = std::min(level, to->info.levels - 1);
      const i32 width =
          std::min(right - left, static_cast<i32>(GetLevelSize(to->title_width, mip)) - x);
      const i32 height =
          std::min(bottom - top, static_cast<i32>(GetLevelSize(to->title_height, mip)) - y);
      if (width > 0 && height > 0) {
        const f32 color_scale = std::ldexp(1.0f, GetResolveExponent(flags, *from));
        impl.CopyResolve({.destination = to,
                          .level = mip,
                          .layer = std::min(slice, GetSliceCount(to->info, mip) - 1),
                          .destination_x = GetScaledSize(static_cast<u32>(x), to->scale_x),
                          .destination_y = GetScaledSize(static_cast<u32>(y), to->scale_y),
                          .source = from,
                          .source_x = GetScaledSize(static_cast<u32>(left), from->scale_x),
                          .source_y = GetScaledSize(static_cast<u32>(top), from->scale_y),
                          .source_width = GetScaledSize(static_cast<u32>(width), from->scale_x),
                          .source_height = GetScaledSize(static_cast<u32>(height), from->scale_y),
                          .color_scale = color_scale,
                          .sample_mask = GetResolveSampleMask(flags, *from)},
                         swap_red_blue);
        impl.SetLastWritten(*to);
        render.texture_generation.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  if (!clear_target && !clear_depth) {
    return 0;
  }
  const auto clear = [&](u32 address, bool is_depth) {
    HostTexture* target = GetHostTexture(address);
    if (target == nullptr) {
      return;
    }
    // Can give the target its resolution scale, which the clear rectangle uses.
    impl.GetAttachment(*target);
    const i32 left = area ? ScaleCoordinate(area->left, target->scale_x, target->info.width) : 0;
    const i32 top = area ? ScaleCoordinate(area->top, target->scale_y, target->info.height) : 0;
    const i32 right = area ? ScaleCoordinate(area->right, target->scale_x, target->info.width)
                           : static_cast<i32>(target->info.width);
    const i32 bottom = area ? ScaleCoordinate(area->bottom, target->scale_y, target->info.height)
                            : static_cast<i32>(target->info.height);
    const bool whole = left == 0 && top == 0 && right == static_cast<i32>(target->info.width) &&
                       bottom == static_cast<i32>(target->info.height);
    impl.PrepareForRendering(*target, whole);
    const Attachment attachment = impl.GetAttachment(*target);
    CommandList* list = render.GetCommandList();
    if (!attachment || list == nullptr) {
      return;
    }
    nri::ClearAttachmentDesc value{};
    if (is_depth) {
      list->SetTargets(Attachment{}, attachment);
      value.value.depthStencil = {static_cast<f32>(clear_z), static_cast<u8>(clear_stencil)};
      value.planes = attachment.has_stencil ? nri::PlaneBits::DEPTH | nri::PlaneBits::STENCIL
                                            : nri::PlaneBits::DEPTH;
    } else {
      list->SetTargets(attachment, Attachment{});
      if (clear_color) {
        const be_f32* channels = clear_color;
        value.value.color.f = {channels[0], channels[1], channels[2], channels[3]};
      }
      value.planes = nri::PlaneBits::COLOR;
    }
    if (whole) {
      if (is_depth) {
        list->ClearDepthStencil(value.value.depthStencil.depth, value.value.depthStencil.stencil);
      } else {
        list->ClearColor(0, value.value.color.f);
      }
    } else if (right > left && bottom > top) {
      const nri::Rect cleared{.x = static_cast<i16>(left),
                              .y = static_cast<i16>(top),
                              .width = static_cast<nri::Dim_t>(right - left),
                              .height = static_cast<nri::Dim_t>(bottom - top)};
      list->ClearRects({&value, 1}, {&cleared, 1});
    }
    list->UnbindTargets();
    target->content_undefined = false;
    impl.SetLastWritten(*target);
  };
  if (clear_target) {
    clear(states.targets[flags & kResolveTargetMask], false);
  }
  if (clear_depth) {
    clear(states.depth, true);
  }
  draw.MarkAllDirty();
  return 0;
}

void TextureManager::ClearTexture(HostTexture& texture, const f32 (&color)[4]) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return;
  }
  Impl& impl = GetImpl();
  impl.PrepareForRendering(texture, true);
  CommandList* list = render.GetCommandList();
  if (texture.attachment == nullptr || list == nullptr) {
    REXGPU_WARN_FIRST(4, "ClearTexture requires a texture that can be drawn to");
    return;
  }
  ClearLevels(render.host, render.frames, *list, texture, {color[0], color[1], color[2], color[3]},
              color[0]);
  texture.content_undefined = false;
  SetLinearContent(texture, false, render.texture_generation);
  texture.first_level = 0;
  impl.SetLastWritten(texture);
  list->Transition(texture, kStateShaderRead);
  GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
}

void TextureManager::Impl::CopyPixels(const ResolveCopy& copy,
                                      const ColorConversion& conversion) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (!render.IsRunning() || copy.source == nullptr || copy.destination == nullptr) {
    return;
  }
  HostTexture& from = *copy.source;
  HostTexture& to = *copy.destination;
  if (from.texture == nullptr || to.texture == nullptr) {
    return;
  }
  if (to.info.sample_count != 1) {
    REXGPU_WARN_FIRST(4, "A resolve to a multisample texture is not supported");
    return;
  }
  const bool depth = IsDepth(from.info.format);
  if (!CanResolve(from, to)) {
    REXGPU_WARN_FIRST(1, "A resolve from title format {:08X} to format {:08X} is not supported",
                      from.title_format, to.title_format);
    return;
  }
  CommandList* list = render.GetCommandList();
  if (list == nullptr) {
    return;
  }
  const u32 level_width = GetLevelSize(to.info.width, copy.level);
  const u32 level_height = GetLevelSize(to.info.height, copy.level);
  const bool covers_level =
      copy.destination_x == 0 && copy.destination_y == 0 &&
      GetScaledSize(copy.source_width, to.scale_x / from.scale_x) >= level_width &&
      GetScaledSize(copy.source_height, to.scale_y / from.scale_y) >= level_height;
  // The copy leaves the other levels and layers and the pixels outside its rectangle undefined.
  if (to.content_undefined &&
      (!covers_level || to.volume || to.info.levels > 1 || GetLayerCount(to.info) > 1)) {
    if (to.volume) {
      ClearUndefinedVolume(to);
    } else {
      ClearUndefinedContent(render.host, render.frames, *list, to);
    }
    owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  }
  REX_PROFILE_GPU_SCOPE(render.profile_zones, "Resolve copy");

  const bool same_scale = from.scale_x == to.scale_x && from.scale_y == to.scale_y;
  const bool fits = copy.source_x + copy.source_width <= from.info.width &&
                    copy.source_y + copy.source_height <= from.info.height &&
                    copy.destination_x + copy.source_width <= level_width &&
                    copy.destination_y + copy.source_height <= level_height;
  const bool whole = copy.source_x == 0 && copy.source_y == 0 && copy.destination_x == 0 &&
                     copy.destination_y == 0 && copy.source_width == from.info.width &&
                     copy.source_height == from.info.height && copy.source_width == level_width &&
                     copy.source_height == level_height;
  const bool direct = from.info.sample_count == 1 && from.info.format == to.info.format &&
                      same_scale && fits && copy.color_scale == 1.0f && !conversion.clamp &&
                      !conversion.swap_red_blue && (!depth || whole);

  if (direct && whole && from.gives_image && to.copy_source == &from &&
      to.resolve_destinations.empty() && CanExchangeImages(from, to)) {
    ExchangeImages(from, to);
  } else if (direct) {
    list->Transition(from, kStateCopySource);
    list->Transition(to, kStateCopyDestination);
    const nri::TextureRegionDesc from_region{.x = static_cast<nri::Dim_t>(copy.source_x),
                                             .y = static_cast<nri::Dim_t>(copy.source_y),
                                             .z = {},
                                             .width = static_cast<nri::Dim_t>(copy.source_width),
                                             .height = static_cast<nri::Dim_t>(copy.source_height),
                                             .depth = 1,
                                             .mipOffset = {},
                                             .layerOffset = {},
                                             .planes = {}};
    const nri::TextureRegionDesc to_region{
        .x = static_cast<nri::Dim_t>(copy.destination_x),
        .y = static_cast<nri::Dim_t>(copy.destination_y),
        .z = static_cast<nri::Dim_t>(to.volume ? copy.layer : 0),
        .width = static_cast<nri::Dim_t>(copy.source_width),
        .height = static_cast<nri::Dim_t>(copy.source_height),
        .depth = 1,
        .mipOffset = static_cast<nri::Dim_t>(copy.level),
        .layerOffset = static_cast<nri::Dim_t>(to.volume ? 0 : copy.layer),
        .planes = {}};
    // A copy of whole textures copies both planes of a depth texture.
    if (whole && !to.volume && to.info.levels == 1 && from.info.levels == 1 &&
        GetLayerCount(to.info) == 1 && GetLayerCount(from.info) == 1) {
      list->CopyTexture(to.texture.get(), from.texture.get());
    } else {
      list->CopyTexture(to.texture.get(), from.texture.get(), &to_region, &from_region);
    }
    if (HostTexture* slice = to.first_slice.get();
        slice != nullptr && copy.layer == 0 && copy.level < slice->info.levels) {
      list->Transition(*slice, kStateCopyDestination);
      list->CopyTexture(slice->texture.get(), from.texture.get(), &to_region, &from_region);
      list->Transition(*slice, kStateShaderRead);
    }
  } else if (to.volume && !IsDepth(to.info.format)) {
    CopyPixelsToVolume(copy, conversion);
    return;
  } else {
    if (to.attachment == nullptr) {
      REXGPU_WARN_FIRST(
          4, "The resolve is skipped, its destination texture cannot be a render target");
      return;
    }
    list->Transition(from, kStateShaderRead);
    auto& draw = owner.GetRenderDevice().GetDrawManager().GetImpl();
    draw.RunCopyPass(*list, copy, conversion);
    draw.MarkAllDirty();
  }
  to.content_undefined = false;
  SetLinearContent(to, HasLinearValues(from), render.texture_generation);
  if (to.linear_content && to.linear_view == nullptr &&
      GetTitleFormat(to.title_format) == xenos::TextureFormat::k_8_8_8_8) {
    REXGPU_WARN_FIRST(1,
                      "A {}x{} texture of format {:08X} has the linear values of a gamma surface, "
                      "without the gamma curve",
                      to.title_width, to.title_height, to.title_format);
  }
  list->Transition(to, kStateShaderRead);
}

void TextureManager::Impl::CopyResolve(const ResolveCopy& copy, bool swap_red_blue) const {
  copy.destination->copy_swaps_red_blue = swap_red_blue;
  copy.destination->copy_source = copy.source;
  owner.CopyResolve(copy);
  copy.destination->copy_swaps_red_blue.reset();
  copy.destination->copy_source = nullptr;
  if (CanResolve(*copy.source, *copy.destination)) {
    // An override can write the destination from a texture of its own.
    SetLinearContent(*copy.destination, HasLinearValues(*copy.source),
                     owner.GetRenderDevice().GetImpl().texture_generation);
  }
}

void TextureManager::CopyResolve(const ResolveCopy& copy) {
  std::lock_guard lock(GetRenderDevice().GetImpl().mutex);
  if (copy.destination == nullptr || copy.source == nullptr) {
    return;
  }
  HostTexture& source = *copy.source;
  const Vec2 source_scale{source.scale_x, source.scale_y};
  const HostTexture* resolved = copy.destination->copy_source;
  if (resolved != nullptr && !HasTitleSize(source)) {
    // The texture has the picture of the resolved surface.
    source.scale_x = static_cast<f32>(source.info.width) / static_cast<f32>(resolved->title_width);
    source.scale_y =
        static_cast<f32>(source.info.height) / static_cast<f32>(resolved->title_height);
  }
  GetImpl().CopyPixels(
      copy, {.swap_red_blue = GetResolveSwap(*copy.destination, source).value_or(false),
             .clamp = resolved != nullptr && ClampsResolvedColor(*resolved, *copy.destination)});
  source.scale_x = source_scale.x;
  source.scale_y = source_scale.y;
}

void TextureManager::CopyTexture(HostTexture& destination, HostTexture& source) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || &destination == &source) {
    return;
  }
  Impl& impl = GetImpl();
  impl.PrepareForSampling(source);
  const bool whole = !HasTitleSize(destination) || !HasTitleSize(source);
  const std::optional<bool> resolve_swap = GetResolveSwap(destination, source);
  const bool swap_red_blue = resolve_swap
                                 ? *resolve_swap
                                 : impl.PrepareResolveDestination(
                                       destination, source,
                                       whole || (source.title_width >= destination.title_width &&
                                                 source.title_height >= destination.title_height));
  impl.PrepareForRendering(destination);
  const u32 width = std::min(destination.title_width, source.title_width);
  const u32 height = std::min(destination.title_height, source.title_height);
  ResolveCopy copy{.destination = &destination,
                   .level = 0,
                   .layer = 0,
                   .destination_x = 0,
                   .destination_y = 0,
                   .source = &source,
                   .source_x = 0,
                   .source_y = 0,
                   .source_width = std::max(GetScaledSize(width, source.scale_x), 1u),
                   .source_height = std::max(GetScaledSize(height, source.scale_y), 1u),
                   .color_scale = 1.0f,
                   .sample_mask = GetResolveSampleMask(0, source)};
  const Vec2 destination_scale{destination.scale_x, destination.scale_y};
  const Vec2 source_scale{source.scale_x, source.scale_y};
  if (whole) {
    copy.source_width = source.info.width;
    copy.source_height = source.info.height;
    // The copy stretches its region by the ratio of the scales.
    destination.scale_x = static_cast<f32>(destination.info.width);
    destination.scale_y = static_cast<f32>(destination.info.height);
    source.scale_x = static_cast<f32>(source.info.width);
    source.scale_y = static_cast<f32>(source.info.height);
  }
  // The caller can read the source again, as an override of CopyResolve does.
  const bool gives_image = std::exchange(source.gives_image, false);
  impl.CopyPixels(copy, {.swap_red_blue = swap_red_blue});
  source.gives_image = gives_image;
  destination.scale_x = destination_scale.x;
  destination.scale_y = destination_scale.y;
  source.scale_x = source_scale.x;
  source.scale_y = source_scale.y;
  if (destination.info.sample_count == 1) {
    impl.SetLastWritten(destination);
  }
}

}  // namespace rex::gpu::xd3d
