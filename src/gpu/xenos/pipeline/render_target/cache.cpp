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
#include <cmath>
#include <cstring>
#include <iterator>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/render_target/cache.h"
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/logging/log_category.h>
#include <rex/bit.h>
#include <rex/math.h>
#include <rex/platform/perf.h>

namespace rex::gpu {

u32 RenderTargetCache::BuildTransferInvocations(
    RenderTargetKey dest_key, const RenderTarget* dest, std::span<const Transfer> transfers,
    bool stencil_bit_draws, std::vector<TransferInvocation>& invocations_out) const {
  invocations_out.clear();
  invocations_out.reserve(transfers.size() << static_cast<u32>(stencil_bit_draws));
  u32 rt_sort_index = 0;
  TransferShaderKey new_transfer_shader_key;
  new_transfer_shader_key.dest_msaa_samples = dest_key.msaa_samples;
  new_transfer_shader_key.dest_resource_format = dest_key.resource_format;
  u32 stencil_clear_rectangle_count = 0;
  for (u32 j = 0; j <= static_cast<u32>(stencil_bit_draws); ++j) {
    // j == 1 writes stencil bits, with their own binding layout and no host depth source.
    for (const Transfer& transfer : transfers) {
      if (!transfer.HasPart(j != 0)) {
        continue;
      }
      if (transfer.host_depth_source) {
        transfer.host_depth_source->SetTemporarySortIndex(UINT32_MAX);
      }
      REX_ASSERT(transfer.source != nullptr);
      transfer.source->SetTemporarySortIndex(UINT32_MAX);
    }
    for (const Transfer& transfer : transfers) {
      if (!transfer.HasPart(j != 0)) {
        continue;
      }
      REX_ASSERT(transfer.source != nullptr);
      RenderTarget& source = *transfer.source;
      RenderTarget* host_depth_source = j ? nullptr : transfer.host_depth_source;
      if (host_depth_source && host_depth_source->GetTemporarySortIndex() == UINT32_MAX) {
        host_depth_source->SetTemporarySortIndex(rt_sort_index++);
      }
      if (source.GetTemporarySortIndex() == UINT32_MAX) {
        source.SetTemporarySortIndex(rt_sort_index++);
      }
      RenderTargetKey source_key = source.GetKey();
      new_transfer_shader_key.source_msaa_samples = source_key.msaa_samples;
      new_transfer_shader_key.source_resource_format = source_key.resource_format;
      bool host_depth_source_is_copy = host_depth_source == dest;
      new_transfer_shader_key.host_depth_source_is_copy = host_depth_source_is_copy;
      // The host depth copy buffer has only raw samples.
      new_transfer_shader_key.host_depth_source_msaa_samples =
          (host_depth_source && !host_depth_source_is_copy)
              ? host_depth_source->GetKey().msaa_samples
              : xenos::MSAASamples::k1X;
      if (j) {
        new_transfer_shader_key.mode = source_key.is_depth ? TransferMode::kDepthToStencilBit
                                                           : TransferMode::kColorToStencilBit;
        stencil_clear_rectangle_count +=
            transfer.GetRectangles(dest_key.base_tiles, dest_key.GetPitchTiles(),
                                   dest_key.msaa_samples, dest_key.Is64bpp(), nullptr, true);
      } else if (!dest_key.is_depth) {
        new_transfer_shader_key.mode =
            source_key.is_depth ? TransferMode::kDepthToColor : TransferMode::kColorToColor;
      } else if (host_depth_source) {
        new_transfer_shader_key.mode = source_key.is_depth
                                           ? TransferMode::kDepthAndHostDepthToDepth
                                           : TransferMode::kColorAndHostDepthToDepth;
      } else {
        new_transfer_shader_key.mode =
            source_key.is_depth ? TransferMode::kDepthToDepth : TransferMode::kColorToDepth;
      }
      invocations_out.emplace_back(transfer, new_transfer_shader_key);
      if (j) {
        invocations_out.back().transfer.host_depth_source = nullptr;
      }
    }
  }
  std::sort(invocations_out.begin(), invocations_out.end());
  return stencil_clear_rectangle_count;
}

u32 RenderTargetCache::GetHostDepthStoreRenderTargetIndex(
    std::span<RenderTarget* const> render_targets,
    std::span<const std::vector<Transfer>> transfers) {
  for (size_t i = 0; i < render_targets.size(); ++i) {
    RenderTarget* dest = render_targets[i];
    if (!dest || !dest->GetKey().is_depth) {
      continue;
    }
    // Only one depth render target is bound.
    const bool reads_own_host_depth = std::ranges::any_of(
        transfers[i],
        [dest](const Transfer& transfer) { return transfer.host_depth_source == dest; });
    return reads_own_host_depth ? static_cast<u32>(i) : UINT32_MAX;
  }
  return UINT32_MAX;
}

size_t RenderTargetCache::GetTransferRunEnd(std::span<const TransferInvocation> invocations,
                                            size_t first, RenderTargetKey dest_key,
                                            u32& rectangle_count_out) {
  const TransferInvocation& first_invocation = invocations[first];
  const bool is_stencil_part =
      first_invocation.shader_key.mode == TransferMode::kColorToStencilBit ||
      first_invocation.shader_key.mode == TransferMode::kDepthToStencilBit;
  rectangle_count_out = 0;
  size_t end = first;
  do {
    rectangle_count_out += invocations[end].transfer.GetRectangles(
        dest_key.base_tiles, dest_key.GetPitchTiles(), dest_key.msaa_samples, dest_key.Is64bpp(),
        nullptr, is_stencil_part);
    ++end;
  } while (end < invocations.size() && first_invocation.CanBeMergedIntoOneDraw(invocations[end]));
  REX_ASSERT(rectangle_count_out != 0);
  return end;
}

f32* RenderTargetCache::WriteTransferRectangleVertices(const Transfer::Rectangle& rectangle,
                                                       f32 ndc_y_at_top, f32 ndc_per_pixel_x,
                                                       f32 ndc_per_pixel_y, f32* vertices_out) {
  const f32 x0 = -1.0f + static_cast<f32>(rectangle.x_pixels) * ndc_per_pixel_x;
  const f32 y0 = ndc_y_at_top + static_cast<f32>(rectangle.y_pixels) * ndc_per_pixel_y;
  const f32 x1 = x0 + static_cast<f32>(rectangle.width_pixels) * ndc_per_pixel_x;
  const f32 y1 = y0 + static_cast<f32>(rectangle.height_pixels) * ndc_per_pixel_y;
  for (const f32 value : {x0, y0, x1, y0, x0, y1, x0, y1, x1, y0, x1, y1}) {
    *vertices_out++ = value;
  }
  return vertices_out;
}

void RenderTargetCache::GetPSIColorClampsAndKeepMasks(xenos::ColorRenderTargetFormat format,
                                                      u32 write_mask, f32& clamp_rgb_low,
                                                      f32& clamp_alpha_low, f32& clamp_rgb_high,
                                                      f32& clamp_alpha_high, u32& keep_mask_low,
                                                      u32& keep_mask_high) {
  keep_mask_low = keep_mask_high = 0;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = clamp_alpha_high = 1.0f;
      for (u32 i = 0; i < 4; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= static_cast<u32>(0xFF) << (i * 8);
        }
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = clamp_alpha_high = 1.0f;
      for (u32 i = 0; i < 3; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= static_cast<u32>(0x3FF) << (i * 10);
        }
      }
      if (!(write_mask & 0b1000)) {
        keep_mask_low |= static_cast<u32>(3) << 30;
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = 31.875f;
      clamp_alpha_high = 1.0f;
      for (u32 i = 0; i < 3; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= static_cast<u32>(0x3FF) << (i * 10);
        }
      }
      if (!(write_mask & 0b1000)) {
        keep_mask_low |= static_cast<u32>(3) << 30;
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      clamp_rgb_low = clamp_alpha_low = -32.0f;
      clamp_rgb_high = clamp_alpha_high = 32.0f;
      if (!(write_mask & 0b0001)) {
        keep_mask_low |= 0xFFFFu;
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_low |= 0xFFFF0000u;
      }
      if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16) {
        if (!(write_mask & 0b0100)) {
          keep_mask_high |= 0xFFFFu;
        }
        if (!(write_mask & 0b1000)) {
          keep_mask_high |= 0xFFFF0000u;
        }
      } else {
        write_mask &= 0b0011;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      clamp_rgb_low = clamp_alpha_low = -65504.0f;
      clamp_rgb_high = clamp_alpha_high = 65504.0f;
      if (!(write_mask & 0b0001)) {
        keep_mask_low |= 0xFFFFu;
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_low |= 0xFFFF0000u;
      }
      if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT) {
        if (!(write_mask & 0b0100)) {
          keep_mask_high |= 0xFFFFu;
        }
        if (!(write_mask & 0b1000)) {
          keep_mask_high |= 0xFFFF0000u;
        }
      } else {
        write_mask &= 0b0011;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      clamp_rgb_low = clamp_alpha_low = clamp_rgb_high = clamp_alpha_high = std::nanf("");
      write_mask &= 0b0001;
      if (!(write_mask & 0b0001)) {
        keep_mask_low = ~static_cast<u32>(0);
      }
      break;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      clamp_rgb_low = clamp_alpha_low = clamp_rgb_high = clamp_alpha_high = std::nanf("");
      write_mask &= 0b0011;
      if (!(write_mask & 0b0001)) {
        keep_mask_low = ~static_cast<u32>(0);
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_high = ~static_cast<u32>(0);
      }
      break;
    default:
      REX_UNHANDLED_CASE(format);
      write_mask = 0;
      break;
  }
  if (!write_mask) {
    keep_mask_low = keep_mask_high = ~static_cast<u32>(0);
  }
}

u32 RenderTargetCache::Transfer::GetRangeRectangles(u32 start_tiles, u32 end_tiles, u32 base_tiles,
                                                    u32 pitch_tiles,
                                                    xenos::MSAASamples msaa_samples, bool is_64bpp,
                                                    Rectangle* rectangles_out,
                                                    const Rectangle* cutout) {
  // EDRAM wrapping uses two clamped ranges, so start_tiles == end_tiles means an empty range.
  REX_ASSERT(start_tiles < xenos::kEDRAMTileCount);
  REX_ASSERT(end_tiles <= xenos::kEDRAMTileCount);
  REX_ASSERT(start_tiles <= end_tiles);
  // If start_tiles < base_tiles, this is the tail after EDRAM addressing wrapping.
  REX_ASSERT(start_tiles >= base_tiles || end_tiles <= base_tiles);
  REX_ASSERT(pitch_tiles != 0);
  if (start_tiles == end_tiles) {
    return 0;
  }
  u32 tile_width =
      xenos::kEDRAMTileWidthSamples >>
      (static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X) + static_cast<u32>(is_64bpp));
  u32 tile_height =
      xenos::kEDRAMTileHeightSamples >> static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X);
  u32 rectangle_count = 0;
  u32 local_offset = start_tiles < base_tiles ? xenos::kEDRAMTileCount : 0;
  u32 local_start = local_offset + start_tiles - base_tiles;
  u32 local_end = local_offset + end_tiles - base_tiles;
  // Inclusive.
  u32 rows_start = local_start / pitch_tiles;
  // Exclusive.
  u32 rows_end = (local_end + (pitch_tiles - 1)) / pitch_tiles;
  u32 row_first_start = local_start - rows_start * pitch_tiles;
  u32 row_last_end = pitch_tiles - (rows_end * pitch_tiles - local_end);
  u32 rows = rows_end - rows_start;
  if (rows == 1 || row_first_start) {
    Rectangle rectangle_first;
    rectangle_first.x_pixels = row_first_start * tile_width;
    rectangle_first.y_pixels = rows_start * tile_height;
    rectangle_first.width_pixels =
        ((rows == 1 ? row_last_end : pitch_tiles) - row_first_start) * tile_width;
    rectangle_first.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_first, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
    if (rows == 1) {
      return rectangle_count;
    }
  }
  u32 mid_rows_start = rows_start + 1;
  u32 mid_rows = rows - 2;
  if (!row_first_start) {
    --mid_rows_start;
    ++mid_rows;
  }
  if (row_last_end == pitch_tiles) {
    ++mid_rows;
  }
  if (mid_rows) {
    Rectangle rectangle_mid;
    rectangle_mid.x_pixels = 0;
    rectangle_mid.y_pixels = mid_rows_start * tile_height;
    rectangle_mid.width_pixels = pitch_tiles * tile_width;
    rectangle_mid.height_pixels = mid_rows * tile_height;
    rectangle_count += AddRectangle(
        rectangle_mid, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  if (row_last_end != pitch_tiles) {
    Rectangle rectangle_last;
    rectangle_last.x_pixels = 0;
    rectangle_last.y_pixels = (rows_end - 1) * tile_height;
    rectangle_last.width_pixels = row_last_end * tile_width;
    rectangle_last.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_last, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  REX_ASSERT(rectangle_count <= (cutout ? kMaxRectanglesWithCutout : kMaxRectanglesWithoutCutout));
  return rectangle_count;
}

u32 RenderTargetCache::Transfer::AddRectangle(const Rectangle& rectangle, Rectangle* rectangles_out,
                                              const Rectangle* cutout) {
  u32 rectangle_right = rectangle.x_pixels + rectangle.width_pixels;
  u32 rectangle_bottom = rectangle.y_pixels + rectangle.height_pixels;
  if (!cutout || !cutout->width_pixels || !cutout->height_pixels ||
      cutout->x_pixels >= rectangle_right ||
      cutout->x_pixels + cutout->width_pixels <= rectangle.x_pixels ||
      cutout->y_pixels >= rectangle_bottom ||
      cutout->y_pixels + cutout->height_pixels <= rectangle.y_pixels) {
    if (rectangles_out) {
      rectangles_out[0] = rectangle;
    }
    return 1;
  }
  u32 rectangle_count = 0;
  u32 cutout_right = cutout->x_pixels + cutout->width_pixels;
  u32 cutout_bottom = cutout->y_pixels + cutout->height_pixels;
  if (cutout->y_pixels > rectangle.y_pixels) {
    REX_ASSERT(cutout->y_pixels < rectangle_bottom);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = rectangle.y_pixels;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      rectangle_upper.height_pixels = cutout->y_pixels - rectangle.y_pixels;
    }
    ++rectangle_count;
  }
  u32 middle_top = std::max(cutout->y_pixels, rectangle.y_pixels);
  u32 middle_height = std::min(cutout_bottom, rectangle_bottom) - middle_top;
  if (cutout->x_pixels > rectangle.x_pixels) {
    REX_ASSERT(cutout->x_pixels < rectangle_right);
    if (rectangles_out) {
      Rectangle& rectangle_middle_left = rectangles_out[rectangle_count];
      rectangle_middle_left.x_pixels = rectangle.x_pixels;
      rectangle_middle_left.y_pixels = middle_top;
      rectangle_middle_left.width_pixels = cutout->x_pixels - rectangle.x_pixels;
      rectangle_middle_left.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  if (cutout_right < rectangle_right) {
    REX_ASSERT(cutout_right > rectangle.x_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_middle_right = rectangles_out[rectangle_count];
      rectangle_middle_right.x_pixels = cutout_right;
      rectangle_middle_right.y_pixels = middle_top;
      rectangle_middle_right.width_pixels = rectangle_right - cutout_right;
      rectangle_middle_right.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  if (cutout_bottom < rectangle_bottom) {
    REX_ASSERT(cutout_bottom > rectangle.y_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = cutout_bottom;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      rectangle_upper.height_pixels = rectangle_bottom - cutout_bottom;
    }
    ++rectangle_count;
  }
  REX_ASSERT(rectangle_count <= kMaxCutoutBorderRectangles);
  return rectangle_count;
}

namespace {

constexpr u32 kOverwrittenDepth = 1;
constexpr u32 kOverwrittenStencil = 1 << (1 + xenos::kMaxColorRenderTargets);

/**
 * Returns what gets new contents independent of the old ones in every pixel the draw covers, as
 * kOverwrittenDepth, bits 1 and up for the color render targets and kOverwrittenStencil.
 */
u32 GetOverwrittenRenderTargets(const xenos::RegisterFile& regs,
                                xenos::reg::RB_DEPTHCONTROL depth_control,
                                u32 normalized_color_mask, const Shader* pixel_shader) {
  auto viz_query = regs.Get<xenos::reg::PA_SC_VIZ_QUERY>();
  if (viz_query.viz_query_ena && viz_query.kill_pix_post_hi_z) {
    return 0;
  }
  if (pixel_shader &&
      (pixel_shader->DoesKillPixels() || pixel_shader->IsDepthWritten() ||
       draw_state::IsCoverageAlphaDependent(regs.Get<xenos::reg::RB_COLORCONTROL>()))) {
    return 0;
  }
  const bool stencil_always =
      !depth_control.stencil_enable || depth_control.stencilfunc == xenos::CompareFunction::kAlways;
  const bool depth_always =
      !depth_control.z_enable || depth_control.zfunc == xenos::CompareFunction::kAlways;
  if (!stencil_always || !depth_always) {
    return 0;
  }

  u32 overwritten = 0;
  // Only the front face state applies, as rectangles have no back faces.
  if (depth_control.z_enable && depth_control.z_write_enable) {
    overwritten |= kOverwrittenDepth;
  }
  if (depth_control.stencil_enable &&
      (depth_control.stencilzpass == xenos::StencilOp::kReplace ||
       depth_control.stencilzpass == xenos::StencilOp::kZero) &&
      regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK)
              .stencilwritemask == 0xFF) {
    overwritten |= kOverwrittenStencil;
  }
  for (u32 i = 0; pixel_shader && i < xenos::kMaxColorRenderTargets; ++i) {
    if (((normalized_color_mask >> (4 * i)) & 0b1111) != 0b1111) {
      continue;
    }
    auto blend =
        regs.Get<xenos::reg::RB_BLENDCONTROL>(xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]);
    if (blend.color_srcblend == xenos::BlendFactor::kOne &&
        blend.color_destblend == xenos::BlendFactor::kZero &&
        blend.color_comb_fcn == xenos::BlendOp::kAdd &&
        blend.alpha_srcblend == xenos::BlendFactor::kOne &&
        blend.alpha_destblend == xenos::BlendFactor::kZero &&
        blend.alpha_comb_fcn == xenos::BlendOp::kAdd) {
      overwritten |= UINT32_C(1) << (1 + i);
    }
  }
  return overwritten;
}

}  // namespace

RenderTargetCache::~RenderTargetCache() {
  ShutdownCommon();
}

void RenderTargetCache::InitializeCommon() {
  REX_ASSERT(ownership_ranges_.empty());
  ownership_ranges_.emplace(std::piecewise_construct, std::forward_as_tuple(static_cast<u32>(0)),
                            std::forward_as_tuple(xenos::kEDRAMTileCount, RenderTargetKey(),
                                                  RenderTargetKey(), RenderTargetKey()));
}

void RenderTargetCache::DestroyAllRenderTargets() noexcept {
  ownership_ranges_.clear();
  render_targets_.clear();
  render_targets_host_memory_usage_ = 0;
  REX_PERF_SET("render_targets_live", 0);
  REX_PERF_SET("render_target_memory_bytes", 0);
}

void RenderTargetCache::ShutdownCommon() noexcept {
  DestroyAllRenderTargets();
}

void RenderTargetCache::ClearCache() {
  if (!render_targets_.empty()) {
    std::unordered_set<RenderTargetKey, RenderTargetKey::Hasher> used_render_targets;
    ForEachEDRAMOwner([&](RenderTargetKey owner) { used_render_targets.emplace(owner); });
    if (render_targets_.size() != used_render_targets.size()) {
      decltype(render_targets_)::iterator it_next;
      for (auto it = render_targets_.begin(); it != render_targets_.end(); it = it_next) {
        it_next = std::next(it);
        if (!it->second) {
          render_targets_.erase(it);
          continue;
        }
        if (used_render_targets.find(it->second->GetKey()) == used_render_targets.end()) {
          render_targets_host_memory_usage_ -= it->second->GetHostMemoryUsage();
          render_targets_.erase(it);
        }
      }
      REX_PERF_SET("render_targets_live", static_cast<i64>(render_targets_.size()));
      REX_PERF_SET("render_target_memory_bytes",
                   static_cast<i64>(render_targets_host_memory_usage_));
    }
  }
}

void RenderTargetCache::BeginFrame() {
  ResetAccumulatedRenderTargets();
}

bool RenderTargetCache::Update(bool is_rasterization_done,
                               xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                               u32 normalized_color_mask, const Shader& vertex_shader,
                               const Shader* pixel_shader) {
  const xenos::RegisterFile& regs = GetRegisterFile();
  bool interlock_barrier_only = GetPath() == Path::kPixelShaderInterlock;
  last_update_transfer_skipped_ = false;
  ResetStencilRestores();

  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  xenos::MSAASamples msaa_samples = rb_surface_info.msaa_samples;
  REX_ASSERT(msaa_samples <= xenos::MSAASamples::k4X);
  if (msaa_samples > xenos::MSAASamples::k4X) {
    REX_ASSERT_ALWAYS();
    REXGPU_FAIL(false, "{}x MSAA requested by the guest, Xenos only supports up to 4x",
                static_cast<u32>(1) << static_cast<u32>(msaa_samples));
  }
  u32 msaa_samples_x_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X);
  u32 pitch_pixels = rb_surface_info.surface_pitch;
  REX_ASSERT(pitch_pixels || !is_rasterization_done);
  if (!pitch_pixels) {
    is_rasterization_done = false;
  } else if (pitch_pixels > xenos::kTexture2DCubeMaxWidthHeight) {
    REXGPU_FAIL(false,
                "Surface pitch {} larger than the maximum texture width {} specified "
                "by the guest",
                pitch_pixels, xenos::kTexture2DCubeMaxWidthHeight);
  }
  u32 pitch_tiles_at_32bpp =
      ((pitch_pixels << msaa_samples_x_log2) + (xenos::kEDRAMTileWidthSamples - 1)) /
      xenos::kEDRAMTileWidthSamples;
  if (!interlock_barrier_only) {
    u32 pitch_pixels_tile_aligned_scaled = pitch_tiles_at_32bpp *
                                           (xenos::kEDRAMTileWidthSamples >> msaa_samples_x_log2) *
                                           GetDrawResolutionScaleX();
    u32 max_render_target_width = GetMaxRenderTargetWidth();
    if (pitch_pixels_tile_aligned_scaled > max_render_target_width) {
      REXGPU_FAIL(false,
                  "Surface pitch aligned to EDRAM tiles and resolution scaled {} "
                  "larger than the maximum host render target width {}",
                  pitch_pixels_tile_aligned_scaled, max_render_target_width);
    }
  }

  // Index 0 is depth and stencil, 1 to 4 are color. Depth and stencil precede color.
  u32 depth_and_color_rts_used_bits = 0;
  u32 edram_bases[1 + xenos::kMaxColorRenderTargets];
  u32 resource_formats[1 + xenos::kMaxColorRenderTargets];
  u32 rts_are_64bpp = 0;
  if (is_rasterization_done) {
    if (normalized_depth_control.z_enable || normalized_depth_control.stencil_enable) {
      depth_and_color_rts_used_bits |= 1;
      auto rb_depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
      edram_bases[0] = rb_depth_info.depth_base;
      // With pixel shader interlock the addressing is the same regardless of the format.
      resource_formats[0] =
          interlock_barrier_only ? 0 : static_cast<u32>(rb_depth_info.depth_format);
    }
    for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (!(normalized_color_mask & (static_cast<u32>(0b1111) << (4 * i)))) {
        continue;
      }
      auto color_info =
          regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i]);
      u32 rt_bit_index = 1 + i;
      depth_and_color_rts_used_bits |= static_cast<u32>(1) << rt_bit_index;
      edram_bases[rt_bit_index] = color_info.color_base;
      xenos::ColorRenderTargetFormat color_format =
          regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
              .color_format;
      bool is_64bpp = xenos::IsColorRenderTargetFormat64bpp(color_format);
      if (is_64bpp) {
        rts_are_64bpp |= static_cast<u32>(1) << rt_bit_index;
      }
      xenos::ColorRenderTargetFormat color_resource_format;
      if (interlock_barrier_only) {
        // Only address mapping and access overlap between draws matter, so only pixel size does.
        color_resource_format = is_64bpp ? xenos::ColorRenderTargetFormat::k_16_16_16_16
                                         : xenos::ColorRenderTargetFormat::k_8_8_8_8;
      } else {
        color_resource_format = GetColorResourceFormat(xenos::GetStorageColorFormat(color_format));
      }
      resource_formats[rt_bit_index] = static_cast<u32>(color_resource_format);
    }
  }

  u32 rts_remaining;
  u32 rt_index;

  rts_remaining = depth_and_color_rts_used_bits & ~(static_cast<u32>(1));
  while (rex::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(static_cast<u32>(1) << rt_index);
    u32 edram_base = edram_bases[rt_index];
    u32 rts_other_remaining =
        depth_and_color_rts_used_bits &
        (~((static_cast<u32>(1) << (rt_index + 1)) - 1) | static_cast<u32>(1));
    u32 rt_other_index;
    while (rex::bit_scan_forward(rts_other_remaining, &rt_other_index)) {
      rts_other_remaining &= ~(static_cast<u32>(1) << rt_other_index);
      if (edram_bases[rt_other_index] == edram_base) {
        depth_and_color_rts_used_bits &= ~(static_cast<u32>(1) << rt_other_index);
      }
    }
  }

  if (!interlock_barrier_only) {
    for (auto& transfers : last_update_transfers_) {
      transfers.clear();
    }
  }

  if (!depth_and_color_rts_used_bits) {
    std::ranges::fill(last_update_used_render_targets_, nullptr);
    if (are_accumulated_render_targets_valid_) {
      for (const RenderTarget* render_target : last_update_accumulated_render_targets_) {
        if (!render_target) {
          continue;
        }
        RenderTargetKey rt_key = render_target->GetKey();
        if (rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            rt_key.msaa_samples != msaa_samples) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    if (!are_accumulated_render_targets_valid_) {
      std::ranges::fill(last_update_accumulated_render_targets_, nullptr);
    }
    return true;
  }

  u32 height_used =
      std::min(GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples),
               draw_extent_estimator_.EstimateMaxY(
                   interlock_barrier_only
                       ? settings_.execute_unclipped_draw_vs_on_cpu_for_psi_render_backend.Get()
                       : true,
                   vertex_shader));

  std::pair<u32, u32> edram_bases_sorted[1 + xenos::kMaxColorRenderTargets];
  u32 edram_bases_sorted_count = 0;
  rts_remaining = depth_and_color_rts_used_bits;
  while (rex::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(static_cast<u32>(1) << rt_index);
    edram_bases_sorted[edram_bases_sorted_count++] =
        std::make_pair(edram_bases[rt_index], rt_index);
  }
  std::sort(edram_bases_sorted, edram_bases_sorted + edram_bases_sorted_count);
  u32 rt_max_distance_tiles_at_64bpp = xenos::kEDRAMTileCount * 2;
  if (settings_.mrt_edram_used_range_clamp_to_min.Get() && edram_bases_sorted_count >= 2) {
    for (u32 i = 1; i < edram_bases_sorted_count; ++i) {
      const std::pair<u32, u32>& rt_base_prev = edram_bases_sorted[i - 1];
      rt_max_distance_tiles_at_64bpp =
          std::min(rt_max_distance_tiles_at_64bpp,
                   (edram_bases_sorted[i].first - rt_base_prev.first)
                       << (((rts_are_64bpp >> rt_base_prev.second) & 1) ^ 1));
    }
    const std::pair<u32, u32>& rt_base_last = edram_bases_sorted[edram_bases_sorted_count - 1];
    rt_max_distance_tiles_at_64bpp =
        std::min(rt_max_distance_tiles_at_64bpp,
                 (xenos::kEDRAMTileCount + edram_bases_sorted[0].first - rt_base_last.first)
                     << (((rts_are_64bpp >> rt_base_last.second) & 1) ^ 1));
  }

  RenderTargetKey rt_keys[1 + xenos::kMaxColorRenderTargets];
  RenderTarget* rts[1 + xenos::kMaxColorRenderTargets];
  u32 rt_lengths_tiles[1 + xenos::kMaxColorRenderTargets];
  u32 length_used_tiles_at_32bpp =
      ((height_used << static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X)) +
       (xenos::kEDRAMTileHeightSamples - 1)) /
      xenos::kEDRAMTileHeightSamples * pitch_tiles_at_32bpp;
  for (u32 i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<u32, u32>& rt_base_index = edram_bases_sorted[i];
    u32 rt_base = rt_base_index.first;
    u32 rt_bit_index = rt_base_index.second;
    RenderTargetKey& rt_key = rt_keys[rt_bit_index];
    rt_key.base_tiles = rt_base;
    rt_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    rt_key.msaa_samples = msaa_samples;
    rt_key.is_depth = rt_bit_index == 0;
    rt_key.resource_format = resource_formats[rt_bit_index];
    if (!interlock_barrier_only) {
      RenderTarget* render_target = GetOrCreateRenderTarget(rt_key);
      if (!render_target) {
        return false;
      }
      rts[rt_bit_index] = render_target;
    }
    u32 rt_is_64bpp = (rts_are_64bpp >> rt_bit_index) & 1;
    // The last target can extend to the first one's base (itself if alone), wrapping in EDRAM.
    rt_lengths_tiles[i] = std::min(std::min(length_used_tiles_at_32bpp << rt_is_64bpp,
                                            rt_max_distance_tiles_at_64bpp >> (rt_is_64bpp ^ 1)),
                                   ((i + 1 < edram_bases_sorted_count)
                                        ? edram_bases_sorted[i + 1].first
                                        : (xenos::kEDRAMTileCount + edram_bases_sorted[0].first)) -
                                       rt_base);
  }

  if (interlock_barrier_only) {
    // The full barrier may clear the ownership map, so check for an overlap needing it first.
    bool interlock_barrier_needed = false;
    for (u32 i = 0; i < edram_bases_sorted_count; ++i) {
      const std::pair<u32, u32>& rt_base_index = edram_bases_sorted[i];
      if (WouldOwnershipChangeRequireTransfers(rt_keys[rt_base_index.second], 0,
                                               rt_lengths_tiles[i], false)) {
        interlock_barrier_needed = true;
        break;
      }
    }
    if (interlock_barrier_needed) {
      RequestPixelShaderInterlockBarrier();
    }
  }

  // Transfers are assumed to succeed from here on, even if the implementation fails them.

  u32 overwritten_rts = interlock_barrier_only
                            ? 0
                            : GetOverwrittenRenderTargets(regs, normalized_depth_control,
                                                          normalized_color_mask, pixel_shader);
  // One draw writes depth and stencil in a transfer, so both are cut or neither.
  constexpr u32 kOverwrittenDepthStencil = kOverwrittenDepth | kOverwrittenStencil;
  if (!IsStencilDeferred() &&
      (overwritten_rts & kOverwrittenDepthStencil) != kOverwrittenDepthStencil) {
    overwritten_rts &= ~kOverwrittenDepthStencil;
  }
  std::optional<Transfer::Rectangle> overwritten_area;
  bool is_area_estimated = false;

  for (u32 i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<u32, u32>& rt_base_index = edram_bases_sorted[i];
    u32 rt_bit_index = rt_base_index.second;
    const RenderTargetKey rt_key = rt_keys[rt_bit_index];
    const bool stencil_used = rt_key.is_depth && normalized_depth_control.stencil_enable;
    const bool is_overwritten = (overwritten_rts >> rt_bit_index) & 1;
    const bool is_stencil_overwritten = rt_key.is_depth && (overwritten_rts & kOverwrittenStencil);
    const Transfer::Rectangle* cutout = nullptr;
    if ((is_overwritten || is_stencil_overwritten) &&
        WouldOwnershipChangeRequireTransfers(rt_key, 0, rt_lengths_tiles[i], stencil_used)) {
      if (!is_area_estimated) {
        is_area_estimated = true;
        if (const auto covered = draw_extent_estimator_.EstimateCoveredRectangle(
                vertex_shader, IsDrawResolutionScaled(), shared_memory_)) {
          // The host depth store works on whole 8x8 pixel blocks, so the area shrinks to them.
          constexpr u32 kAlignment = xenos::kResolveAlignmentPixels;
          const u32 left = rex::RoundUpPow2(covered->x, kAlignment);
          const u32 top = rex::RoundUpPow2(covered->y, kAlignment);
          const u32 right = (covered->x + covered->width) & ~(kAlignment - 1);
          const u32 bottom = (covered->y + covered->height) & ~(kAlignment - 1);
          if (left < right && top < bottom) {
            overwritten_area = Transfer::Rectangle{.x_pixels = left,
                                                   .y_pixels = top,
                                                   .width_pixels = right - left,
                                                   .height_pixels = bottom - top};
          }
        }
      }
      if (overwritten_area) {
        cutout = &*overwritten_area;
      }
    }
    if (!interlock_barrier_only && !rt_key.is_depth) {
      CollectStencilRestores(rt_key.base_tiles, rt_lengths_tiles[i]);
    }
    last_update_transfer_skipped_ |= ChangeOwnership(
        rt_key, 0, rt_lengths_tiles[i],
        interlock_barrier_only ? nullptr : &last_update_transfers_[rt_bit_index], stencil_used,
        is_overwritten ? cutout : nullptr, is_stencil_overwritten ? cutout : nullptr);
  }

  if (interlock_barrier_only) {
    return true;
  }

  for (u32 i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    last_update_used_render_targets_[i] =
        (depth_and_color_rts_used_bits & (static_cast<u32>(1) << i)) ? rts[i] : nullptr;
  }
  if (are_accumulated_render_targets_valid_) {
    for (u32 i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      RenderTarget* current_rt =
          (depth_and_color_rts_used_bits & (static_cast<u32>(1) << i)) ? rts[i] : nullptr;
      const RenderTarget* accumulated_rt = last_update_accumulated_render_targets_[i];
      if (!accumulated_rt) {
        if (current_rt) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
        last_update_accumulated_render_targets_[i] = current_rt;
        continue;
      }
      if (current_rt) {
        if (current_rt != accumulated_rt) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      } else {
        RenderTargetKey accumulated_rt_key = accumulated_rt->GetKey();
        if (accumulated_rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            accumulated_rt_key.msaa_samples != msaa_samples) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    for (u32 i = 1; are_accumulated_render_targets_valid_ && i < 1 + xenos::kMaxColorRenderTargets;
         ++i) {
      const RenderTarget* render_target = last_update_accumulated_render_targets_[i];
      if (!render_target) {
        continue;
      }
      for (u32 j = 0; j < i; ++j) {
        if (last_update_accumulated_render_targets_[j] == render_target) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
  }
  if (!are_accumulated_render_targets_valid_) {
    std::ranges::copy(last_update_used_render_targets_,
                      std::begin(last_update_accumulated_render_targets_));
    are_accumulated_render_targets_valid_ = true;
  }

  // Depth left out for a base shared with color stays bound and its stencil is read and written.
  if (normalized_depth_control.stencil_enable && !(depth_and_color_rts_used_bits & 1) &&
      last_update_accumulated_render_targets_[0]) {
    CollectStencilRestores(0, xenos::kEDRAMTileCount,
                           last_update_accumulated_render_targets_[0]->GetKey());
  }

  return true;
}

u32 RenderTargetCache::GetLastUpdateBoundRenderTargets(u32* depth_and_color_formats_out) const {
  if (GetPath() != Path::kHostRenderTargets) {
    if (depth_and_color_formats_out) {
      std::memset(depth_and_color_formats_out, 0,
                  sizeof(u32) * (1 + xenos::kMaxColorRenderTargets));
    }
    return 0;
  }
  u32 rts_used = 0;
  for (u32 i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    const RenderTarget* render_target = last_update_accumulated_render_targets_[i];
    if (!render_target) {
      if (depth_and_color_formats_out) {
        depth_and_color_formats_out[i] = 0;
      }
      continue;
    }
    rts_used |= static_cast<u32>(1) << i;
    if (depth_and_color_formats_out) {
      depth_and_color_formats_out[i] = render_target->GetKey().resource_format;
    }
  }
  return rts_used;
}

void RenderTargetCache::UnbindRenderTargetsAfterRT0() {
  if (!draw_state::IsRT0DualSourceBlendBindable(GetLastUpdateBoundRenderTargets() >> 1)) {
    ResetAccumulatedRenderTargets();
  }
}

u32 RenderTargetCache::GetRenderTargetHeight(u32 pitch_tiles_at_32bpp,
                                             xenos::MSAASamples msaa_samples) const {
  if (!pitch_tiles_at_32bpp) {
    return 0;
  }
  // Down to the beginning of the render target in the next 11 bit EDRAM addressing period.
  u32 tile_rows = (xenos::kEDRAMTileCount + (pitch_tiles_at_32bpp - 1)) / pitch_tiles_at_32bpp;
  // Clamp to the guest limit (tile padding should exceed it) and host limit (padding must not).
  static_assert(!(xenos::kTexture2DCubeMaxWidthHeight % xenos::kEDRAMTileHeightSamples),
                "Maximum guest render target height is assumed to always be a multiple "
                "of an EDRAM tile height");
  u32 max_height_scaled = std::min(xenos::kTexture2DCubeMaxWidthHeight * GetDrawResolutionScaleY(),
                                   GetMaxRenderTargetHeight());
  u32 msaa_samples_y_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X);
  u32 tile_height_samples_scaled = xenos::kEDRAMTileHeightSamples * GetDrawResolutionScaleY();
  tile_rows =
      std::min(tile_rows, (max_height_scaled << msaa_samples_y_log2) / tile_height_samples_scaled);
  REX_ASSERT(tile_rows != 0);
  return tile_rows * (xenos::kEDRAMTileHeightSamples >> msaa_samples_y_log2);
}

void RenderTargetCache::GetHostDepthStoreRectangleDispatch(
    const Transfer::Rectangle& transfer_rectangle, xenos::MSAASamples msaa_samples,
    HostDepthStoreRectangleConstant& rectangle_constant_out, u32& group_count_x_out,
    u32& group_count_y_out) const {
  HostDepthStoreRectangleConstant rectangle_constant;
  // The resolve granularity is 8 pixels, so clearing and tile size are aligned to 8.
  REX_ASSERT((transfer_rectangle.x_pixels & 7) == 0);
  REX_ASSERT((transfer_rectangle.y_pixels & 7) == 0);
  REX_ASSERT((transfer_rectangle.width_pixels & 7) == 0);
  REX_ASSERT((transfer_rectangle.height_pixels & 7) == 0);
  REX_ASSERT(transfer_rectangle.width_pixels != 0);
  rectangle_constant.x_pixels_div_8 = transfer_rectangle.x_pixels >> 3;
  rectangle_constant.y_pixels_div_8 = transfer_rectangle.y_pixels >> 3;
  rectangle_constant.width_pixels_div_8_minus_1 = (transfer_rectangle.width_pixels >> 3) - 1;
  rectangle_constant_out = rectangle_constant;
  // 1 thread group = 64x8 host samples.
  u32 pixel_size_x = GetDrawResolutionScaleX()
                     << static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X);
  u32 pixel_size_y = GetDrawResolutionScaleY()
                     << static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X);
  group_count_x_out = (transfer_rectangle.width_pixels * pixel_size_x + 63) >> 6;
  group_count_y_out = (transfer_rectangle.height_pixels * pixel_size_y) >> 3;
}

void RenderTargetCache::GetResolveCopyRectanglesToDump(
    u32 base, u32 row_length, u32 rows, u32 pitch,
    std::vector<ResolveCopyDumpRectangle>& rectangles_out) const {
  rectangles_out.clear();
  REX_ASSERT(row_length <= pitch);
  row_length = std::min(row_length, pitch);
  if (!row_length || !rows) {
    return;
  }
  auto get_rectangles_in_extent = [&](u32 extent_start, u32 extent_end, u32 range_local_offset) {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.cbegin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.cend(); ++it) {
      u32 range_global_start = std::max(it->first, extent_start);
      if (range_global_start >= extent_end) {
        break;
      }
      RenderTargetKey rt_key = it->second.render_target;
      if (rt_key.IsEmpty()) {
        continue;
      }
      while (it != ownership_ranges_.cend()) {
        auto it_next = std::next(it);
        if (it_next == ownership_ranges_.cend() || it_next->first >= extent_end ||
            it_next->second.render_target != rt_key) {
          break;
        }
        it = it_next;
      }

      u32 range_local_start =
          range_local_offset + std::max(range_global_start, extent_start) - base;
      u32 range_local_end = range_local_offset + std::min(it->second.end_tiles, extent_end) - base;
      REX_ASSERT(range_local_start < range_local_end);

      u32 rows_start = range_local_start / pitch;
      u32 rows_end = (range_local_end + (pitch - 1)) / pitch;
      u32 row_first_start = range_local_start - rows_start * pitch;
      if (row_first_start >= row_length) {
        if (rows_start + 1 < rows_end) {
          ++rows_start;
          row_first_start = 0;
        } else {
          continue;
        }
      }

      auto it_rt = render_targets_.find(rt_key);
      REX_ASSERT(it_rt != render_targets_.cend());
      REX_ASSERT(it_rt->second != nullptr);
      rectangles_out.emplace_back(
          it_rt->second.get(), rows_start, rows_end - rows_start, row_first_start,
          std::min(pitch - (rows_end * pitch - range_local_end), row_length));
    }
  };
  u32 resolve_area_end = base + (rows - 1) * pitch + row_length;
  get_rectangles_in_extent(base, std::min(resolve_area_end, xenos::kEDRAMTileCount), 0);
  if (resolve_area_end > xenos::kEDRAMTileCount) {
    get_rectangles_in_extent(0, std::min(resolve_area_end & (xenos::kEDRAMTileCount - 1), base),
                             xenos::kEDRAMTileCount);
  }
}

DirectResolveEligibility RenderTargetCache::GetDirectResolveEligibility(
    const draw_state::ResolveRequest& resolve_info, draw_state::ResolveCopyShaderIndex copy_shader,
    std::vector<ResolveCopyDumpRectangle>& rectangles_out) const {
  rectangles_out.clear();
  bool host_render_targets = GetPath() == Path::kHostRenderTargets;
  bool resolution_scaled = IsDrawResolutionScaled();
  bool is_depth = resolve_info.IsCopyingDepth();
  draw_state::ResolveEDRAMLayout edram_info =
      is_depth ? resolve_info.depth_edram_info : resolve_info.color_edram_info;
  DirectResolveEligibility eligibility = ClassifyDirectResolve(
      host_render_targets, copy_shader, resolution_scaled, is_depth, edram_info, 0, {});
  if (eligibility != DirectResolveEligibility::kNoOwnership) {
    return eligibility;
  }
  u32 base, row_length_used, rows, pitch;
  resolve_info.GetCopyEDRAMTileSpan(base, row_length_used, rows, pitch);
  GetResolveCopyRectanglesToDump(base, row_length_used, rows, pitch, rectangles_out);
  std::vector<DirectResolveSource> sources;
  sources.reserve(rectangles_out.size());
  for (const ResolveCopyDumpRectangle& rectangle : rectangles_out) {
    REX_ASSERT(rectangle.render_target != nullptr);
    RenderTargetKey rt_key = rectangle.render_target->GetKey();
    DirectResolveSource& source = sources.emplace_back();
    source.is_depth = rt_key.is_depth != 0;
    source.msaa_samples = rt_key.msaa_samples;
    source.is_64bpp = rt_key.Is64bpp();
    source.tile_count = rectangle.GetTileCount(row_length_used);
  }
  return ClassifyDirectResolve(host_render_targets, copy_shader, resolution_scaled, is_depth,
                               edram_info, static_cast<u64>(row_length_used) * rows, sources);
}

bool RenderTargetCache::PrepareHostRenderTargetsResolveClear(
    const draw_state::ResolveRequest& resolve_info, Transfer::Rectangle& clear_rectangle_out,
    RenderTarget*& depth_render_target_out, std::vector<Transfer>& depth_transfers_out,
    RenderTarget*& color_render_target_out, std::vector<Transfer>& color_transfers_out) {
  REX_ASSERT(GetPath() == Path::kHostRenderTargets);
  ResetStencilRestores();

  u32 pitch_tiles_at_32bpp;
  u32 base_offset_tiles_at_32bpp;
  xenos::MSAASamples msaa_samples;
  if (resolve_info.IsClearingDepth()) {
    pitch_tiles_at_32bpp = resolve_info.depth_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp =
        resolve_info.depth_edram_info.base_tiles - resolve_info.depth_original_base;
    msaa_samples = resolve_info.depth_edram_info.msaa_samples;
  } else if (resolve_info.IsClearingColor()) {
    pitch_tiles_at_32bpp = resolve_info.color_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp =
        resolve_info.color_edram_info.base_tiles - resolve_info.color_original_base;
    if (resolve_info.color_edram_info.format_is_64bpp) {
      REX_ASSERT((pitch_tiles_at_32bpp & 1) == 0);
      pitch_tiles_at_32bpp >>= 1;
      REX_ASSERT((base_offset_tiles_at_32bpp & 1) == 0);
      base_offset_tiles_at_32bpp >>= 1;
    }
    msaa_samples = resolve_info.color_edram_info.msaa_samples;
  } else {
    return false;
  }
  REX_ASSERT(msaa_samples <= xenos::MSAASamples::k4X);
  if (!pitch_tiles_at_32bpp) {
    return false;
  }
  u32 msaa_samples_x_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X);
  u32 msaa_samples_y_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X);
  if (pitch_tiles_at_32bpp > ((xenos::kTexture2DCubeMaxWidthHeight << msaa_samples_x_log2) +
                              (xenos::kEDRAMTileWidthSamples - 1)) /
                                 xenos::kEDRAMTileWidthSamples) {
    REXGPU_FAIL(false,
                "Surface pitch in 80-sample groups {} at {}x MSAA larger than the "
                "maximum texture width {} specified by the guest in a resolve",
                pitch_tiles_at_32bpp, static_cast<u32>(1) << static_cast<u32>(msaa_samples),
                xenos::kTexture2DCubeMaxWidthHeight);
  }
  u32 pitch_pixels = pitch_tiles_at_32bpp * (xenos::kEDRAMTileWidthSamples >> msaa_samples_x_log2);
  u32 pitch_pixels_scaled = pitch_pixels * GetDrawResolutionScaleX();
  u32 max_render_target_width = GetMaxRenderTargetWidth();
  if (pitch_pixels_scaled > max_render_target_width) {
    REXGPU_FAIL(false,
                "Surface pitch aligned to EDRAM tiles and resolution scaled {} larger "
                "than the maximum host render target width {} in a resolve",
                pitch_pixels_scaled, max_render_target_width);
  }

  u32 render_target_height_pixels = GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples);
  u32 base_offset_rows_at_32bpp = base_offset_tiles_at_32bpp / pitch_tiles_at_32bpp;
  Transfer::Rectangle clear_rectangle;
  clear_rectangle.x_pixels =
      std::min((base_offset_tiles_at_32bpp - base_offset_rows_at_32bpp * pitch_tiles_at_32bpp) *
                       (xenos::kEDRAMTileWidthSamples >> msaa_samples_x_log2) +
                   (static_cast<u32>(resolve_info.coordinate_info.edram_offset_x_div_8) << 3),
               pitch_pixels);
  clear_rectangle.y_pixels =
      std::min(base_offset_rows_at_32bpp * (xenos::kEDRAMTileHeightSamples >> msaa_samples_y_log2) +
                   (static_cast<u32>(resolve_info.coordinate_info.edram_offset_y_div_8) << 3),
               render_target_height_pixels);
  clear_rectangle.width_pixels =
      std::min(static_cast<u32>(resolve_info.coordinate_info.width_div_8) << 3,
               pitch_pixels - clear_rectangle.x_pixels);
  clear_rectangle.height_pixels = std::min(static_cast<u32>(resolve_info.height_div_8) << 3,
                                           render_target_height_pixels - clear_rectangle.y_pixels);
  if (!clear_rectangle.width_pixels || !clear_rectangle.height_pixels) {
    return false;
  }

  u32 clear_start_tiles_at_32bpp =
      ((clear_rectangle.y_pixels << msaa_samples_y_log2) / xenos::kEDRAMTileHeightSamples) *
          pitch_tiles_at_32bpp +
      (clear_rectangle.x_pixels << msaa_samples_x_log2) / xenos::kEDRAMTileWidthSamples;
  u32 clear_length_tiles_at_32bpp =
      (((clear_rectangle.y_pixels + clear_rectangle.height_pixels - 1) << msaa_samples_y_log2) /
       xenos::kEDRAMTileHeightSamples) *
          pitch_tiles_at_32bpp +
      ((clear_rectangle.x_pixels + clear_rectangle.width_pixels - 1) << msaa_samples_x_log2) /
          xenos::kEDRAMTileWidthSamples +
      1 - clear_start_tiles_at_32bpp;
  // The cleared range can reach from the base in the current 11 tile index bits to the next 11.
  u32 depth_clear_start_tiles_base_relative = 0;
  u32 depth_clear_length_tiles = 0;
  if (resolve_info.IsClearingDepth()) {
    depth_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp, xenos::kEDRAMTileCount);
    depth_clear_length_tiles =
        std::min(clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp, xenos::kEDRAMTileCount) -
        depth_clear_start_tiles_base_relative;
  }
  u32 color_clear_start_tiles_base_relative = 0;
  u32 color_clear_length_tiles = 0;
  if (resolve_info.IsClearingColor()) {
    color_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp << resolve_info.color_edram_info.format_is_64bpp,
                 xenos::kEDRAMTileCount);
    color_clear_length_tiles = std::min((clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp)
                                            << resolve_info.color_edram_info.format_is_64bpp,
                                        xenos::kEDRAMTileCount) -
                               color_clear_start_tiles_base_relative;
  }
  if (depth_clear_length_tiles && color_clear_length_tiles) {
    u32 depth_clear_start_tiles_wrapped =
        (resolve_info.depth_original_base + depth_clear_start_tiles_base_relative) &
        (xenos::kEDRAMTileCount - 1);
    u32 color_clear_start_tiles_wrapped =
        (resolve_info.color_original_base + color_clear_start_tiles_base_relative) &
        (xenos::kEDRAMTileCount - 1);
    depth_clear_length_tiles =
        std::min(depth_clear_length_tiles,
                 ((color_clear_start_tiles_wrapped < depth_clear_start_tiles_wrapped)
                      ? xenos::kEDRAMTileCount
                      : 0) +
                     color_clear_start_tiles_wrapped - depth_clear_start_tiles_wrapped);
    color_clear_length_tiles =
        std::min(color_clear_length_tiles,
                 ((depth_clear_start_tiles_wrapped < color_clear_start_tiles_wrapped)
                      ? xenos::kEDRAMTileCount
                      : 0) +
                     depth_clear_start_tiles_wrapped - color_clear_start_tiles_wrapped);
  }

  RenderTargetKey depth_render_target_key;
  RenderTarget* depth_render_target = nullptr;
  if (depth_clear_length_tiles) {
    depth_render_target_key.base_tiles = resolve_info.depth_original_base;
    depth_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    depth_render_target_key.msaa_samples = msaa_samples;
    depth_render_target_key.is_depth = 1;
    depth_render_target_key.resource_format = resolve_info.depth_edram_info.format;
    depth_render_target = GetOrCreateRenderTarget(depth_render_target_key);
    if (!depth_render_target) {
      depth_render_target_key = RenderTargetKey();
      depth_clear_length_tiles = 0;
    }
  }
  RenderTargetKey color_render_target_key;
  RenderTarget* color_render_target = nullptr;
  if (color_clear_length_tiles) {
    color_render_target_key.base_tiles = resolve_info.color_original_base;
    color_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    color_render_target_key.msaa_samples = msaa_samples;
    color_render_target_key.is_depth = 0;
    color_render_target_key.resource_format = static_cast<u32>(GetColorResourceFormat(
        static_cast<xenos::ColorRenderTargetFormat>(resolve_info.color_edram_info.format)));
    color_render_target = GetOrCreateRenderTarget(color_render_target_key);
    if (!color_render_target) {
      color_render_target_key = RenderTargetKey();
      color_clear_length_tiles = 0;
    }
  }
  if (!depth_clear_length_tiles && !color_clear_length_tiles) {
    return false;
  }

  clear_rectangle_out = clear_rectangle;
  depth_render_target_out = depth_render_target;
  depth_transfers_out.clear();
  if (depth_render_target) {
    ChangeOwnership(depth_render_target_key, depth_clear_start_tiles_base_relative,
                    depth_clear_length_tiles, &depth_transfers_out, true, &clear_rectangle,
                    &clear_rectangle);
  }
  color_render_target_out = color_render_target;
  color_transfers_out.clear();
  if (color_render_target) {
    CollectStencilRestores(
        color_render_target_key.base_tiles + color_clear_start_tiles_base_relative,
        color_clear_length_tiles);
    ChangeOwnership(color_render_target_key, color_clear_start_tiles_base_relative,
                    color_clear_length_tiles, &color_transfers_out, false, &clear_rectangle);
  }
  return true;
}

void RenderTargetCache::PixelShaderInterlockFullEDRAMBarrierPlaced() {
  REX_ASSERT(GetPath() == Path::kPixelShaderInterlock);
  OwnershipRange empty_range(xenos::kEDRAMTileCount, RenderTargetKey(), RenderTargetKey(),
                             RenderTargetKey());
  if (ownership_ranges_.size() == 1) {
    REX_ASSERT(!ownership_ranges_.begin()->first);
    OwnershipRange& all_edram_range = ownership_ranges_.begin()->second;
    REX_ASSERT(all_edram_range.end_tiles == xenos::kEDRAMTileCount);
    all_edram_range = empty_range;
    return;
  }
  ownership_ranges_.clear();
  ownership_ranges_.emplace(0, empty_range);
}

RenderTargetCache::RenderTarget* RenderTargetCache::GetOrCreateRenderTarget(RenderTargetKey key) {
  REX_ASSERT(GetPath() == Path::kHostRenderTargets);
  auto it_rt = render_targets_.find(key);
  RenderTarget* render_target;
  if (it_rt != render_targets_.end()) {
    render_target = it_rt->second.get();
  } else if (RenderTarget* reused = ReuseRenderTarget(key)) {
    render_target = reused;
  } else {
    std::unique_ptr<RenderTarget> created = CreateRenderTarget(key);
    render_target = created.get();
    u32 width = key.GetWidth();
    u32 height = GetRenderTargetHeight(key.pitch_tiles_at_32bpp, key.msaa_samples);
    if (render_target) {
      REXGPU_DEBUG(
          "Created a {}x{} {}xMSAA {} render target with guest format {} at "
          "EDRAM base {}",
          width, height, static_cast<u32>(1) << static_cast<u32>(key.msaa_samples),
          key.is_depth ? "depth" : "color", static_cast<u32>(key.resource_format),
          static_cast<u32>(key.base_tiles));
      REX_PERF_INC("render_targets_created");
      render_targets_host_memory_usage_ += render_target->GetHostMemoryUsage();
      REX_PERF_SET("render_target_memory_bytes",
                   static_cast<i64>(render_targets_host_memory_usage_));
    } else {
      REXGPU_ERROR(
          "Failed to create a {}x{} {}xMSAA {} render target with guest format "
          "{} at EDRAM base {}",
          width, height, static_cast<u32>(1) << static_cast<u32>(key.msaa_samples),
          key.is_depth ? "depth" : "color", static_cast<u32>(key.resource_format),
          static_cast<u32>(key.base_tiles));
    }
    render_targets_.emplace(key, std::move(created));
    REX_PERF_SET("render_targets_live", static_cast<i64>(render_targets_.size()));
  }
  if (render_target) {
    render_target->SetLastUseFrame(GetRenderTargetUseFrame());
  }
  return render_target;
}

RenderTargetCache::RenderTarget* RenderTargetCache::ReuseRenderTarget(RenderTargetKey key) {
  const u64 frame = GetRenderTargetUseFrame();
  if (!frame) {
    return nullptr;
  }
  RenderTargetKey shape = key;
  shape.base_tiles = 0;
  auto is_bound = [this](const RenderTarget* render_target) {
    return std::ranges::find(last_update_used_render_targets_, render_target) !=
               std::end(last_update_used_render_targets_) ||
           std::ranges::find(last_update_accumulated_render_targets_, render_target) !=
               std::end(last_update_accumulated_render_targets_);
  };
  bool owners_gathered = false;
  auto it_reused = render_targets_.end();
  u64 reused_last_use_frame = 0;
  for (auto it = render_targets_.begin(); it != render_targets_.end(); ++it) {
    const RenderTarget* render_target = it->second.get();
    if (!render_target) {
      continue;
    }
    RenderTargetKey candidate_shape = it->first;
    candidate_shape.base_tiles = 0;
    if (candidate_shape != shape) {
      continue;
    }
    u64 last_use_frame = render_target->GetLastUseFrame();
    if (frame < last_use_frame + kRenderTargetReuseUnusedFrames ||
        (it_reused != render_targets_.end() && last_use_frame >= reused_last_use_frame) ||
        is_bound(render_target)) {
      continue;
    }
    if (!owners_gathered) {
      reuse_owners_.clear();
      ForEachEDRAMOwner([this](RenderTargetKey owner) { reuse_owners_.push_back(owner); });
      owners_gathered = true;
    }
    if (std::ranges::find(reuse_owners_, it->first) != reuse_owners_.end()) {
      continue;
    }
    it_reused = it;
    reused_last_use_frame = last_use_frame;
  }
  if (it_reused == render_targets_.end()) {
    return nullptr;
  }
  RenderTargetKey old_key = it_reused->first;
  auto node = render_targets_.extract(it_reused);
  node.key() = key;
  RenderTarget* render_target = node.mapped().get();
  render_target->SetKey(key);
  render_targets_.insert(std::move(node));
  REXGPU_DEBUG("Reusing render target {} as {}", old_key.GetDebugName(), key.GetDebugName());
  REX_PERF_INC("render_targets_reused");
  RenderTargetReused(*render_target, old_key);
  return render_target;
}

bool RenderTargetCache::WouldOwnershipChangeRequireTransfers(RenderTargetKey dest,
                                                             u32 start_tiles_base_relative,
                                                             u32 length_tiles,
                                                             bool stencil_used) const {
  // xenos::kEDRAMTileCount with length 0 is valid when both start and end are clamped to it.
  REX_ASSERT(start_tiles_base_relative <=
             (xenos::kEDRAMTileCount - static_cast<u32>(length_tiles != 0)));
  REX_ASSERT(length_tiles <= xenos::kEDRAMTileCount);
  if (length_tiles == 0) {
    return false;
  }
  bool host_depth_encoding_different = dest.is_depth && GetPath() == Path::kHostRenderTargets &&
                                       IsHostDepthEncodingDifferent(dest.GetDepthFormat());
  auto would_require_transfers_in_extent = [&](u32 extent_start, u32 extent_end) -> bool {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.end(); ++it) {
      if (it->first >= extent_end) {
        break;
      }
      if (it->second.IsOwnedBy(dest, host_depth_encoding_different, stencil_used)) {
        continue;
      }
      RenderTargetKey transfer_source = it->second.render_target;
      if (!transfer_source.IsEmpty() &&
          (transfer_source != dest || (stencil_used && it->second.stencil_render_target != dest))) {
        return true;
      }
    }
    return false;
  };
  // start_tiles_base_relative may be in the next 11 bit period, so wrap the start tile.
  u32 start_tiles = (dest.base_tiles + start_tiles_base_relative) & (xenos::kEDRAMTileCount - 1);
  u32 end_tiles = start_tiles + length_tiles;
  if (would_require_transfers_in_extent(start_tiles, std::min(end_tiles, xenos::kEDRAMTileCount))) {
    return true;
  }
  if (end_tiles > xenos::kEDRAMTileCount) {
    if (would_require_transfers_in_extent(
            0, std::min(end_tiles & (xenos::kEDRAMTileCount - 1), start_tiles))) {
      return true;
    }
  }
  return false;
}

bool RenderTargetCache::ChangeOwnership(RenderTargetKey dest, u32 start_tiles_base_relative,
                                        u32 length_tiles,
                                        std::vector<Transfer>* transfers_append_out,
                                        bool stencil_used,
                                        const Transfer::Rectangle* overwritten_area,
                                        const Transfer::Rectangle* overwritten_stencil_area) {
  // xenos::kEDRAMTileCount with length 0 is valid when both start and end are clamped to it.
  REX_ASSERT(start_tiles_base_relative <=
             (xenos::kEDRAMTileCount - static_cast<u32>(length_tiles != 0)));
  REX_ASSERT(length_tiles <= xenos::kEDRAMTileCount);
  if (length_tiles == 0) {
    return false;
  }
  bool transfer_skipped = false;
  u32 dest_pitch_tiles = dest.GetPitchTiles();
  bool dest_is_64bpp = dest.Is64bpp();
  bool host_depth_encoding_different = dest.is_depth && GetPath() == Path::kHostRenderTargets &&
                                       IsHostDepthEncodingDifferent(dest.GetDepthFormat());
  // Without deferral a depth owner always holds its stencil, so it moves with the depth.
  const bool takes_stencil = dest.is_depth && (stencil_used || !IsStencilDeferred());

  auto add_transfer = [&](u32 start_tiles, u32 end_tiles, RenderTargetKey source,
                          RenderTargetKey host_depth_source, bool has_depth_or_color,
                          bool has_stencil) {
    // True when the part has rectangles left outside the area overwritten by the caller.
    auto keep_part = [&](const Transfer::Rectangle* area) {
      if (!area) {
        return true;
      }
      Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithCutout];
      u32 rectangle_count =
          Transfer::GetRangeRectangles(start_tiles, end_tiles, dest.base_tiles, dest_pitch_tiles,
                                       dest.msaa_samples, dest_is_64bpp, rectangles, area);
      u64 area_left = 0;
      for (u32 i = 0; i < rectangle_count; ++i) {
        area_left += u64{rectangles[i].width_pixels} * rectangles[i].height_pixels;
      }
      rectangle_count =
          Transfer::GetRangeRectangles(start_tiles, end_tiles, dest.base_tiles, dest_pitch_tiles,
                                       dest.msaa_samples, dest_is_64bpp, rectangles);
      u64 area_full = 0;
      for (u32 i = 0; i < rectangle_count; ++i) {
        area_full += u64{rectangles[i].width_pixels} * rectangles[i].height_pixels;
      }
      transfer_skipped |= area_left != area_full;
      return area_left != 0;
    };
    has_depth_or_color = has_depth_or_color && keep_part(overwritten_area);
    has_stencil = has_stencil && keep_part(overwritten_stencil_area);
    if (!has_depth_or_color && !has_stencil) {
      return;
    }
    if (!has_depth_or_color || host_depth_source == source) {
      host_depth_source = RenderTargetKey();
    }
    auto source_it = render_targets_.find(source);
    if (source_it == render_targets_.end()) {
      return;
    }
    REX_ASSERT(source_it->second != nullptr);
    RenderTarget* host_depth_source_rt = nullptr;
    if (!host_depth_source.IsEmpty()) {
      auto host_depth_source_it = render_targets_.find(host_depth_source);
      if (host_depth_source_it == render_targets_.end()) {
        return;
      }
      REX_ASSERT(host_depth_source_it->second != nullptr);
      host_depth_source_rt = host_depth_source_it->second.get();
    }
    Transfer transfer(start_tiles, end_tiles, source_it->second.get(), host_depth_source_rt);
    transfer.has_depth_or_color = has_depth_or_color;
    transfer.has_stencil = has_stencil;
    if (has_depth_or_color && overwritten_area) {
      transfer.cutout = *overwritten_area;
    }
    if (has_stencil && overwritten_stencil_area) {
      transfer.stencil_cutout = *overwritten_stencil_area;
    }
    // A range may add a depth and a stencil transfer, so the one to extend can be the second last.
    for (size_t i = 0; i < 2 && i < transfers_append_out->size(); ++i) {
      Transfer& previous = (*transfers_append_out)[transfers_append_out->size() - 1 - i];
      if (previous.end_tiles == start_tiles && previous.AreSourcesSame(transfer) &&
          previous.has_depth_or_color == has_depth_or_color &&
          previous.has_stencil == has_stencil) {
        previous.end_tiles = end_tiles;
        return;
      }
    }
    transfers_append_out->push_back(transfer);
  };

  auto change_ownership_in_extent = [&](u32 extent_start, u32 extent_end) {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start &&
          !it_pre->second.IsOwnedBy(dest, host_depth_encoding_different, stencil_used)) {
        ownership_ranges_.emplace(extent_start, it_pre->second);
        it_pre->second.end_tiles = extent_start;
        it = std::next(it_pre);
      }
    }
    while (it != ownership_ranges_.end()) {
      if (it->first >= extent_end) {
        break;
      }
      if (it->second.IsOwnedBy(dest, host_depth_encoding_different, stencil_used)) {
        ++it;
        continue;
      }
      if (it->second.end_tiles > extent_end) {
        ownership_ranges_.emplace(extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      const RenderTargetKey owner = it->second.render_target;
      const RenderTargetKey stencil_holder = it->second.stencil_render_target;
      // Color takes a depth range only after CollectStencilRestores.
      REX_ASSERT(dest.is_depth || owner == dest || stencil_holder == RenderTargetKey() ||
                 stencil_holder == owner);
      if (transfers_append_out && !owner.IsEmpty()) {
        u32 transfer_end_tiles = std::min(it->second.end_tiles, extent_end);
        if (owner != dest) {
          // A color source holds the stencil in its bits, so both always move from it.
          const bool stencil_with_owner =
              dest.is_depth && (!owner.is_depth || (takes_stencil && stencil_holder == owner));
          add_transfer(it->first, transfer_end_tiles, owner,
                       host_depth_encoding_different
                           ? it->second.GetHostDepthRenderTarget(dest.GetDepthFormat())
                           : RenderTargetKey(),
                       true, stencil_with_owner);
        }
        if (takes_stencil && owner.is_depth && stencil_holder != dest &&
            (owner == dest || stencil_holder != owner)) {
          add_transfer(it->first, transfer_end_tiles, stencil_holder, RenderTargetKey(), false,
                       true);
        }
      }
      it->second.render_target = dest;
      if (!dest.is_depth) {
        it->second.stencil_render_target = RenderTargetKey();
      } else if (takes_stencil || owner.IsEmpty() || !owner.is_depth) {
        it->second.stencil_render_target = dest;
      }
      if (host_depth_encoding_different) {
        it->second.GetHostDepthRenderTarget(dest.GetDepthFormat()) = dest;
      }
      it = MergeOwnershipRange(it);
    }
  };
  // start_tiles_base_relative may be in the next 11 bit period, so wrap the start tile.
  u32 start_tiles = (dest.base_tiles + start_tiles_base_relative) & (xenos::kEDRAMTileCount - 1);
  u32 end_tiles = start_tiles + length_tiles;
  change_ownership_in_extent(start_tiles, std::min(end_tiles, xenos::kEDRAMTileCount));
  if (end_tiles > xenos::kEDRAMTileCount) {
    change_ownership_in_extent(0, std::min(end_tiles & (xenos::kEDRAMTileCount - 1), start_tiles));
  }
  return transfer_skipped;
}

RenderTargetCache::OwnershipRanges::iterator RenderTargetCache::MergeOwnershipRange(
    const OwnershipRanges::iterator& it) {
  auto it_next = std::next(it);
  if (it_next != ownership_ranges_.end() && it_next->second.AreOwnersSame(it->second)) {
    it->second.end_tiles = it_next->second.end_tiles;
    it_next = ownership_ranges_.erase(it_next);
  }
  // Merge with the previous range only after merging with the next, to get the correct end.
  if (it != ownership_ranges_.begin()) {
    auto it_prev = std::prev(it);
    if (it_prev->second.AreOwnersSame(it->second)) {
      it_prev->second.end_tiles = it->second.end_tiles;
      ownership_ranges_.erase(it);
    }
  }
  return it_next;
}

void RenderTargetCache::CollectStencilRestores(u32 start_tiles, u32 length_tiles,
                                               RenderTargetKey render_target) {
  if (length_tiles == 0) {
    return;
  }
  auto add_restore = [this](RenderTargetKey dest, RenderTargetKey source, u32 start, u32 end) {
    auto dest_it = render_targets_.find(dest);
    auto source_it = render_targets_.find(source);
    if (dest_it == render_targets_.end() || source_it == render_targets_.end()) {
      return;
    }
    const auto found = std::ranges::find(stencil_restore_render_targets_, dest_it->second.get());
    const auto index = static_cast<size_t>(found - stencil_restore_render_targets_.begin());
    if (index == stencil_restore_render_targets_.size()) {
      stencil_restore_render_targets_.push_back(dest_it->second.get());
      stencil_restore_transfers_.emplace_back();
    }
    Transfer& transfer = stencil_restore_transfers_[index].emplace_back(
        start, end, source_it->second.get(), nullptr);
    transfer.has_depth_or_color = false;
    transfer.has_stencil = true;
  };
  auto collect_in_extent = [&](u32 extent_start, u32 extent_end) {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    while (it != ownership_ranges_.end() && it->first < extent_end) {
      const RenderTargetKey dest = it->second.render_target;
      const RenderTargetKey source = it->second.stencil_render_target;
      if (dest.IsEmpty() || !dest.is_depth || source == dest ||
          (!render_target.IsEmpty() && dest != render_target && source != render_target)) {
        ++it;
        continue;
      }
      if (it->first < extent_start) {
        auto it_split = ownership_ranges_.emplace(extent_start, it->second).first;
        it->second.end_tiles = extent_start;
        it = it_split;
      }
      if (it->second.end_tiles > extent_end) {
        ownership_ranges_.emplace(extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      // A transfer cannot cross the base of its destination.
      u32 base_tiles = dest.base_tiles;
      if (it->first < base_tiles && it->second.end_tiles > base_tiles) {
        add_restore(dest, source, it->first, base_tiles);
        add_restore(dest, source, base_tiles, it->second.end_tiles);
      } else {
        add_restore(dest, source, it->first, it->second.end_tiles);
      }
      it->second.stencil_render_target = dest;
      it = MergeOwnershipRange(it);
    }
  };
  start_tiles &= xenos::kEDRAMTileCount - 1;
  u32 end_tiles = start_tiles + std::min(length_tiles, xenos::kEDRAMTileCount);
  collect_in_extent(start_tiles, std::min(end_tiles, xenos::kEDRAMTileCount));
  if (end_tiles > xenos::kEDRAMTileCount) {
    collect_in_extent(0, std::min(end_tiles & (xenos::kEDRAMTileCount - 1), start_tiles));
  }
}

void RenderTargetCache::PrepareResolveCopyStencilRestores(u32 base, u32 row_length, u32 rows,
                                                          u32 pitch) {
  ResetStencilRestores();
  row_length = std::min(row_length, pitch);
  if (!row_length || !rows) {
    return;
  }
  CollectStencilRestores(base, (rows - 1) * pitch + row_length);
}

}  // namespace rex::gpu
