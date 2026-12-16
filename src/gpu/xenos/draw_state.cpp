/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/texture/cache.h"
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/guest_tessellation.h"
#include "gpu/xenos/physical_memory.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/bit.h>
#include <rex/memory.h>
#include "gpu/xenos/host/fixed_point.h"

namespace rex::gpu::draw_state {

bool IsRasterizationPotentiallyDone(const xenos::RegisterFile& regs, bool primitive_polygonal) {
  xenos::EDRAMMode edram_mode = regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EDRAMMode::kColorDepth && edram_mode != xenos::EDRAMMode::kDepthOnly) {
    return false;
  }
  if (regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().vs_export_mode ==
          xenos::VertexShaderExportMode::kMultipass ||
      !regs.Get<xenos::reg::RB_SURFACE_INFO>().surface_pitch) {
    return false;
  }
  // Quantization past 1 pixel, modes 5 to 7, rasterizes nothing at every rounding mode.
  if (regs.Get<xenos::reg::PA_SU_VTX_CNTL>().quant_mode > xenos::VertexQuantization::k_1) {
    return false;
  }
  if (primitive_polygonal) {
    auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
    if (pa_su_sc_mode_cntl.cull_front && pa_su_sc_mode_cntl.cull_back) {
      return false;
    }
  }
  return true;
}

bool IsDepthTestNeverPassing(const xenos::RegisterFile& regs) {
  xenos::EDRAMMode edram_mode = regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EDRAMMode::kColorDepth && edram_mode != xenos::EDRAMMode::kDepthOnly) {
    return false;
  }
  auto depthcontrol = regs.Get<xenos::reg::RB_DEPTHCONTROL>();
  return depthcontrol.z_enable && depthcontrol.zfunc == xenos::CompareFunction::kNever &&
         !depthcontrol.stencil_enable;
}

bool IsRasterizationDone(const xenos::RegisterFile& regs, bool primitive_polygonal,
                         bool pixel_shader_memexports) {
  return IsRasterizationPotentiallyDone(regs, primitive_polygonal) &&
         (pixel_shader_memexports || !IsDepthTestNeverPassing(regs));
}

xenos::reg::RB_DEPTHCONTROL GetNormalizedDepthControl(const xenos::RegisterFile& regs) {
  xenos::EDRAMMode edram_mode = regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EDRAMMode::kColorDepth && edram_mode != xenos::EDRAMMode::kDepthOnly) {
    xenos::reg::RB_DEPTHCONTROL disabled;
    disabled.value = 0;
    return disabled;
  }
  xenos::reg::RB_DEPTHCONTROL depthcontrol = regs.Get<xenos::reg::RB_DEPTHCONTROL>();
  if (depthcontrol.z_enable && !depthcontrol.z_write_enable &&
      depthcontrol.zfunc == xenos::CompareFunction::kAlways) {
    depthcontrol.z_enable = 0;
  }
  return depthcontrol;
}

const i8 kD3D10StandardSamplePositions2x[2][2] = {{4, 4}, {-4, -4}};
const i8 kD3D10StandardSamplePositions4x[4][2] = {{-2, -6}, {6, -2}, {-6, 2}, {2, 6}};

void ClampDecalPolygonOffset(f32 min_offset, f32& scale, f32& offset) {
  if (min_offset > 0.0f && offset > 0.0f && offset < min_offset) {
    offset = min_offset;
    if (scale < 0.0f) {
      scale = 0.0f;
    }
  }
}

void GetPreferredFacePolygonOffset(const xenos::RegisterFile& regs, bool primitive_polygonal,
                                   f32& scale_out, f32& offset_out, f32 decal_offset_clamp) {
  f32 scale = 0.0f, offset = 0.0f;
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  if (primitive_polygonal) {
    if (pa_su_sc_mode_cntl.poly_offset_front_enable && !pa_su_sc_mode_cntl.cull_front) {
      scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
    }
    if (pa_su_sc_mode_cntl.poly_offset_back_enable && !pa_su_sc_mode_cntl.cull_back &&
        scale == 0.0f && offset == 0.0f) {
      scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_SCALE);
      offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_OFFSET);
    }
  } else {
    if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
      scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
    }
  }
  ClampDecalPolygonOffset(decal_offset_clamp, scale, offset);
  scale_out = scale;
  offset_out = offset;
}

D3D10DepthBias GetD3D10DepthBias(const xenos::RegisterFile& regs, bool primitive_polygonal,
                                 f32 decal_offset_clamp) {
  f32 scale, offset;
  GetPreferredFacePolygonOffset(regs, primitive_polygonal, scale, offset, decal_offset_clamp);
  D3D10DepthBias bias;
  bias.constant =
      GetD3D10IntegerPolygonOffset(regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format, offset);
  bias.slope_scaled = scale * xenos::kPolygonOffsetScaleSubpixelUnit;
  return bias;
}

bool IsPixelShaderNeededWithRasterization(const Shader& shader, const xenos::RegisterFile& regs,
                                          bool include_memory_export) {
  REX_ASSERT(shader.GetType() == xenos::ShaderType::kPixel);
  REX_ASSERT(shader.IsUcodeAnalyzed());

  if (regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode != xenos::EDRAMMode::kColorDepth) {
    return false;
  }

  if (shader.DoesKillPixels() || shader.IsDepthWritten() ||
      (include_memory_export && shader.GetMemExportEMWritten()) ||
      (shader.IsColorTargetWritten(0) &&
       IsCoverageAlphaDependent(regs.Get<xenos::reg::RB_COLORCONTROL>()))) {
    return true;
  }

  u32 rb_color_mask = regs[std::to_underlying(xenos::Register::RB_COLOR_MASK)];
  u32 rts_remaining = shader.GetWritesColorTargets();
  u32 rt_index;
  while (rex::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(static_cast<u32>(1) << rt_index);
    u32 format_component_count = GetColorRenderTargetFormatComponentCount(
        regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[rt_index])
            .color_format);
    if ((rb_color_mask >> (rt_index * 4)) & ((static_cast<u32>(1) << format_component_count) - 1)) {
      return true;
    }
  }

  return false;
}

namespace {

void ComputeHostViewport(bool half_pixel_offset, const xenos::RegisterFile& regs,
                         u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                         bool origin_bottom_left, u32 x_max, u32 y_max, bool allow_reverse_z,
                         xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                         bool convert_z_to_float24, bool full_float24_in_0_to_1,
                         bool pixel_shader_writes_depth, HostViewport& viewport_info_out,
                         xenos::MSAASamples sample_positions_msaa, const DrawClipping& clipping,
                         bool window_offset_in_edram_base) {
  REX_ASSERT(draw_resolution_scale_x != 0);
  REX_ASSERT(draw_resolution_scale_y != 0);

  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  auto pa_su_vtx_cntl = regs.Get<xenos::reg::PA_SU_VTX_CNTL>();

  f32 scale_xy[] = {
      pa_cl_vte_cntl.vport_x_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XSCALE) : 1.0f,
      pa_cl_vte_cntl.vport_y_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YSCALE) : 1.0f,
  };
  f32 scale_z =
      pa_cl_vte_cntl.vport_z_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_ZSCALE) : 1.0f;
  f32 offset_base_xy[] = {
      pa_cl_vte_cntl.vport_x_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XOFFSET)
                                        : 0.0f,
      pa_cl_vte_cntl.vport_y_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YOFFSET)
                                        : 0.0f,
  };
  f32 offset_z = pa_cl_vte_cntl.vport_z_offset_ena
                     ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_ZOFFSET)
                     : 0.0f;
  f32 offset_add_xy[2] = {};
  if (pa_su_sc_mode_cntl.vtx_window_offset_enable && !window_offset_in_edram_base) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    offset_add_xy[0] += static_cast<f32>(pa_sc_window_offset.window_x_offset);
    offset_add_xy[1] += static_cast<f32>(pa_sc_window_offset.window_y_offset);
  }
  if (half_pixel_offset && pa_su_vtx_cntl.pix_center == xenos::PixelCenter::kD3DZero) {
    offset_add_xy[0] += 0.5f;
    offset_add_xy[1] += 0.5f;
  }
  // The guard band is around the offset in guest pixels, without the sample correction.
  const f32 clip_offset_add_xy[] = {offset_add_xy[0], offset_add_xy[1]};
  if (sample_positions_msaa != xenos::MSAASamples::k1X) {
    const f32 offset_xy[2] = {offset_base_xy[0] + offset_add_xy[0],
                              offset_base_xy[1] + offset_add_xy[1]};
    f32 correction_xy[2];
    GetXenosSampleViewportOffsetCorrection(sample_positions_msaa, draw_resolution_scale_x,
                                           draw_resolution_scale_y, offset_xy, correction_xy);
    offset_add_xy[0] += correction_xy[0];
    offset_add_xy[1] += correction_xy[1];
  }

  u32 xy_max_unscaled[] = {x_max / draw_resolution_scale_x, y_max / draw_resolution_scale_y};
  REX_ASSERT(xy_max_unscaled[0] != 0);
  REX_ASSERT(xy_max_unscaled[1] != 0);

  f32 z_min;
  f32 z_max;
  f32 ndc_scale[3];
  f32 ndc_offset[3];

  if (pa_cl_clip_cntl.clip_disable) {
    for (u32 i = 0; i < 2; ++i) {
      viewport_info_out.xy_offset[i] = 0;
      u32 extent_axis_unscaled = std::min(xenos::kTexture2DCubeMaxWidthHeight, xy_max_unscaled[i]);
      viewport_info_out.xy_extent[i] =
          extent_axis_unscaled * (i ? draw_resolution_scale_y : draw_resolution_scale_x);
      f32 extent_axis_unscaled_float = static_cast<f32>(extent_axis_unscaled);
      // One rounding, so matching guest and host bounds are an exact identity.
      ndc_scale[i] = scale_xy[i] * 2.0f / extent_axis_unscaled_float;
      ndc_offset[i] = (offset_base_xy[i] - extent_axis_unscaled_float * 0.5f + offset_add_xy[i]) *
                      2.0f / extent_axis_unscaled_float;
    }

    z_min = 0.0f;
    z_max = 1.0f;
    ndc_scale[2] = scale_z;
    ndc_offset[2] = offset_z;
  } else {
    for (u32 i = 0; i < 2; ++i) {
      u32 axis_resolution_scale = i ? draw_resolution_scale_y : draw_resolution_scale_x;
      f32 offset_axis = offset_base_xy[i] + offset_add_xy[i];
      f32 scale_axis = scale_xy[i];
      f32 scale_axis_abs = std::abs(scale_xy[i]);
      f32 axis_max_unscaled_float = static_cast<f32>(xy_max_unscaled[i]);
      i32 axis_1_int;
      i32 axis_0_int;
      if (clipping.xy_unclipped || clipping.guard_band_viewport) {
        // Keep the guest pixels whose centers are inside the guard band, or 8192 pixels each way.
        f32 clip_offset_axis = offset_base_xy[i] + clip_offset_add_xy[i];
        f32 clip_axis_abs = static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight);
        if (!clipping.xy_unclipped) {
          f32 guard_band_axis = regs.Get<f32>(i ? xenos::Register::PA_CL_GB_VERT_CLIP_ADJ
                                                : xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ);
          clip_axis_abs = rex::clamp_float(scale_axis_abs * guard_band_axis, 0.0f,
                                           static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight));
        }
        axis_1_int = static_cast<i32>(std::ceil(rex::clamp_float(
            clip_offset_axis + clip_axis_abs - 0.5f, 0.0f, axis_max_unscaled_float)));
        axis_0_int = static_cast<i32>(std::ceil(rex::clamp_float(
            clip_offset_axis - clip_axis_abs - 0.5f,
            static_cast<f32>(axis_1_int) - axis_max_unscaled_float, axis_max_unscaled_float)));
      } else {
        axis_1_int = static_cast<i32>(std::floor(
            rex::clamp_float(offset_axis + scale_axis_abs, 0.0f, axis_max_unscaled_float)));
        axis_0_int = static_cast<i32>(std::floor(rex::clamp_float(
            offset_axis - scale_axis_abs, static_cast<f32>(axis_1_int) - axis_max_unscaled_float,
            axis_max_unscaled_float)));
      }
      u32 axis_extent_int = axis_1_int > 0 ? static_cast<u32>(axis_1_int - axis_0_int) : 0;
      viewport_info_out.xy_offset[i] = axis_0_int * static_cast<i32>(axis_resolution_scale);
      viewport_info_out.xy_extent[i] = axis_extent_int * axis_resolution_scale;
      f32 ndc_scale_axis;
      f32 ndc_offset_axis;
      if (axis_extent_int) {
        f32 axis_extent_rounded = static_cast<f32>(axis_extent_int);
        ndc_scale_axis = scale_axis * 2.0f / axis_extent_rounded;
        ndc_offset_axis =
            (offset_axis - (static_cast<f32>(axis_0_int) + axis_extent_rounded * 0.5f)) * 2.0f /
            axis_extent_rounded;
      } else {
        ndc_scale_axis = 1.0f;
        ndc_offset_axis = 0.0f;
      }
      ndc_scale[i] = ndc_scale_axis;
      ndc_offset[i] = ndc_offset_axis;
    }

    if (clipping.depth_clamped) {
      // The depth is clamped to 0...1 after the viewport transform, not to the viewport's Z range.
      z_min = 0.0f;
      z_max = 1.0f;
      ndc_scale[2] = scale_z;
      ndc_offset[2] = offset_z;
    } else {
      f32 host_clip_offset_z;
      f32 host_clip_scale_z;
      if (pa_cl_clip_cntl.dx_clip_space_def) {
        host_clip_offset_z = offset_z;
        host_clip_scale_z = scale_z;
        ndc_scale[2] = 1.0f;
        ndc_offset[2] = 0.0f;
      } else {
        host_clip_offset_z = offset_z - scale_z;
        host_clip_scale_z = scale_z * 2.0f;
        ndc_scale[2] = 0.5f;
        ndc_offset[2] = 0.5f;
      }
      if (pixel_shader_writes_depth) {
        z_min = 0.0f;
        z_max = 1.0f;
      } else {
        z_min = rex::saturate(host_clip_offset_z);
        z_max = rex::saturate(host_clip_offset_z + host_clip_scale_z);
        if (!allow_reverse_z && z_min > z_max) {
          std::swap(z_min, z_max);
          ndc_scale[2] = -ndc_scale[2];
          ndc_offset[2] = 1.0f - ndc_offset[2];
        }
      }
    }
  }

  if (normalized_depth_control.z_enable && regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format ==
                                               xenos::DepthRenderTargetFormat::kD24FS8) {
    if (convert_z_to_float24) {
      z_min = xenos::Float20e4To32(xenos::Float32To20e4(z_min, true));
      z_max = xenos::Float20e4To32(xenos::Float32To20e4(z_max, true));
    }
    if (full_float24_in_0_to_1) {
      z_min *= 0.5f;
      z_max *= 0.5f;
    }
  }
  viewport_info_out.z_min = z_min;
  viewport_info_out.z_max = z_max;

  if (origin_bottom_left) {
    ndc_scale[1] = -ndc_scale[1];
    ndc_offset[1] = -ndc_offset[1];
  }
  for (u32 i = 0; i < 3; ++i) {
    viewport_info_out.ndc_scale[i] = ndc_scale[i];
    viewport_info_out.ndc_offset[i] = ndc_offset[i];
  }
}

}  // namespace

void GetHostViewport(const XenosSettings& settings, const xenos::RegisterFile& regs,
                     u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                     bool origin_bottom_left, u32 x_max, u32 y_max, bool allow_reverse_z,
                     xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                     bool convert_z_to_float24, bool full_float24_in_0_to_1,
                     bool pixel_shader_writes_depth, HostViewport& viewport_info_out,
                     xenos::MSAASamples sample_positions_msaa, const DrawClippingHost& host,
                     bool window_offset_in_edram_base) {
  ComputeHostViewport(settings.half_pixel_offset.Get(), regs, draw_resolution_scale_x,
                      draw_resolution_scale_y, origin_bottom_left, x_max, y_max, allow_reverse_z,
                      normalized_depth_control, convert_z_to_float24, full_float24_in_0_to_1,
                      pixel_shader_writes_depth, viewport_info_out, sample_positions_msaa,
                      GetDrawClipping(regs, settings.guard_band.Get(), host, false),
                      window_offset_in_edram_base);
}

namespace {

HostViewportKey MakeHostViewportKeyWithClipping(
    bool half_pixel_offset, const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
    u32 draw_resolution_scale_y, bool origin_bottom_left, u32 x_max, u32 y_max,
    bool allow_reverse_z, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    bool convert_z_to_float24, bool full_float24_in_0_to_1, bool pixel_shader_writes_depth,
    xenos::MSAASamples sample_positions_msaa, bool guard_band, const DrawClipping& clipping,
    bool window_offset_in_edram_base) {
  HostViewportKey key{};
  key.pa_cl_clip_cntl = regs[xenos::Register::PA_CL_CLIP_CNTL];
  key.pa_cl_vte_cntl = regs[xenos::Register::PA_CL_VTE_CNTL];
  key.pa_su_sc_mode_cntl = regs[xenos::Register::PA_SU_SC_MODE_CNTL];
  key.pa_su_vtx_cntl = regs[xenos::Register::PA_SU_VTX_CNTL];
  key.pa_sc_window_offset =
      window_offset_in_edram_base ? 0 : regs[xenos::Register::PA_SC_WINDOW_OFFSET];
  std::memcpy(key.vport, &regs[xenos::Register::PA_CL_VPORT_XSCALE], sizeof(key.vport));
  key.depth_format = static_cast<u32>(regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format);
  key.draw_resolution_scale_x = draw_resolution_scale_x;
  key.draw_resolution_scale_y = draw_resolution_scale_y;
  key.x_max = x_max;
  key.y_max = y_max;
  key.flags =
      (half_pixel_offset ? HostViewportKey::kHalfPixelOffset : 0) |
      (origin_bottom_left ? HostViewportKey::kOriginBottomLeft : 0) |
      (allow_reverse_z ? HostViewportKey::kAllowReverseZ : 0) |
      (convert_z_to_float24 ? HostViewportKey::kConvertZToFloat24 : 0) |
      (full_float24_in_0_to_1 ? HostViewportKey::kFullFloat24In0To1 : 0) |
      (pixel_shader_writes_depth ? HostViewportKey::kPixelShaderWritesDepth : 0) |
      (normalized_depth_control.z_enable ? HostViewportKey::kZEnable : 0) |
      (sample_positions_msaa == xenos::MSAASamples::k2X ? HostViewportKey::kXenosSamplePositions2x
                                                        : 0) |
      (sample_positions_msaa >= xenos::MSAASamples::k4X ? HostViewportKey::kXenosSamplePositions4x
                                                        : 0) |
      (guard_band ? HostViewportKey::kGuardBand : 0);
  // Without the guard band PA_CL_CLIP_CNTL alone gives the clipping.
  if (guard_band) {
    key.flags |= (clipping.depth_clamped ? HostViewportKey::kDepthClamped : 0) |
                 (clipping.xy_unclipped ? HostViewportKey::kXYUnclipped : 0) |
                 (clipping.guard_band_viewport ? HostViewportKey::kGuardBandViewport : 0);
  }
  if (clipping.guard_band_viewport) {
    key.guard_band_clip_adj[0] = regs[xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ];
    key.guard_band_clip_adj[1] = regs[xenos::Register::PA_CL_GB_VERT_CLIP_ADJ];
  }
  return key;
}

}  // namespace

HostViewportKey MakeHostViewportKey(
    bool half_pixel_offset, const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
    u32 draw_resolution_scale_y, bool origin_bottom_left, u32 x_max, u32 y_max,
    bool allow_reverse_z, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    bool convert_z_to_float24, bool full_float24_in_0_to_1, bool pixel_shader_writes_depth,
    xenos::MSAASamples sample_positions_msaa, bool guard_band, const DrawClippingHost& host,
    bool window_offset_in_edram_base) {
  return MakeHostViewportKeyWithClipping(
      half_pixel_offset, regs, draw_resolution_scale_x, draw_resolution_scale_y, origin_bottom_left,
      x_max, y_max, allow_reverse_z, normalized_depth_control, convert_z_to_float24,
      full_float24_in_0_to_1, pixel_shader_writes_depth, sample_positions_msaa, guard_band,
      GetDrawClipping(regs, guard_band, host, false), window_offset_in_edram_base);
}

bool HostViewportCache::Get(const XenosSettings& settings, const xenos::RegisterFile& regs,
                            u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                            bool origin_bottom_left, u32 x_max, u32 y_max, bool allow_reverse_z,
                            xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                            bool convert_z_to_float24, bool full_float24_in_0_to_1,
                            bool pixel_shader_writes_depth, HostViewport& viewport_out,
                            xenos::MSAASamples sample_positions_msaa, const DrawClippingHost& host,
                            bool window_offset_in_edram_base) {
  // One read, so a concurrent write of a setting can't pair a key with another viewport.
  const bool half_pixel_offset = settings.half_pixel_offset.Get();
  const bool guard_band = settings.guard_band.Get();
  const DrawClipping clipping = GetDrawClipping(regs, guard_band, host, false);
  const HostViewportKey key = MakeHostViewportKeyWithClipping(
      half_pixel_offset, regs, draw_resolution_scale_x, draw_resolution_scale_y, origin_bottom_left,
      x_max, y_max, allow_reverse_z, normalized_depth_control, convert_z_to_float24,
      full_float24_in_0_to_1, pixel_shader_writes_depth, sample_positions_msaa, guard_band,
      clipping, window_offset_in_edram_base);
  if (valid_ && key == key_) {
    viewport_out = viewport_;
    return false;
  }
  ComputeHostViewport(half_pixel_offset, regs, draw_resolution_scale_x, draw_resolution_scale_y,
                      origin_bottom_left, x_max, y_max, allow_reverse_z, normalized_depth_control,
                      convert_z_to_float24, full_float24_in_0_to_1, pixel_shader_writes_depth,
                      viewport_, sample_positions_msaa, clipping, window_offset_in_edram_base);
  key_ = key;
  valid_ = true;
  viewport_out = viewport_;
  return true;
}

void GetScissor(const xenos::RegisterFile& regs, Scissor& scissor_out, bool clamp_to_surface_pitch,
                bool window_offset_in_edram_base) {
  auto pa_sc_window_scissor_tl = regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_TL>();
  i32 tl_x = static_cast<i32>(pa_sc_window_scissor_tl.tl_x);
  i32 tl_y = static_cast<i32>(pa_sc_window_scissor_tl.tl_y);
  auto pa_sc_window_scissor_br = regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_BR>();
  i32 br_x = static_cast<i32>(pa_sc_window_scissor_br.br_x);
  i32 br_y = static_cast<i32>(pa_sc_window_scissor_br.br_y);
  i32 window_x_offset = 0;
  i32 window_y_offset = 0;
  if (!pa_sc_window_scissor_tl.window_offset_disable) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    window_x_offset = pa_sc_window_offset.window_x_offset;
    window_y_offset = pa_sc_window_offset.window_y_offset;
    tl_x += window_x_offset;
    tl_y += window_y_offset;
    br_x += window_x_offset;
    br_y += window_y_offset;
  }
  auto pa_sc_screen_scissor_tl = regs.Get<xenos::reg::PA_SC_SCREEN_SCISSOR_TL>();
  tl_x = std::max(tl_x, static_cast<i32>(pa_sc_screen_scissor_tl.tl_x));
  tl_y = std::max(tl_y, static_cast<i32>(pa_sc_screen_scissor_tl.tl_y));
  auto pa_sc_screen_scissor_br = regs.Get<xenos::reg::PA_SC_SCREEN_SCISSOR_BR>();
  br_x = std::min(br_x, static_cast<i32>(pa_sc_screen_scissor_br.br_x));
  br_y = std::min(br_y, static_cast<i32>(pa_sc_screen_scissor_br.br_y));
  if (clamp_to_surface_pitch) {
    u32 surface_pitch = regs.Get<xenos::reg::RB_SURFACE_INFO>().surface_pitch;
    tl_x = std::min(tl_x, static_cast<i32>(surface_pitch));
    br_x = std::min(br_x, static_cast<i32>(surface_pitch));
  }
  tl_x = std::max(tl_x, static_cast<i32>(0));
  tl_y = std::max(tl_y, static_cast<i32>(0));
  br_x = std::max(br_x, tl_x);
  br_y = std::max(br_y, tl_y);
  if (window_offset_in_edram_base) {
    // Back over the vertices at window offset 0.
    tl_x -= window_x_offset;
    tl_y -= window_y_offset;
    br_x -= window_x_offset;
    br_y -= window_y_offset;
  }
  scissor_out.offset[0] = static_cast<u32>(tl_x);
  scissor_out.offset[1] = static_cast<u32>(tl_y);
  scissor_out.extent[0] = static_cast<u32>(br_x - tl_x);
  scissor_out.extent[1] = static_cast<u32>(br_y - tl_y);
}

i32 GetWindowOffsetTiles(const xenos::RegisterFile& regs,
                         xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                         u32 normalized_color_mask, bool host_render_targets_used,
                         bool& kept_in_viewport_out) {
  kept_in_viewport_out = false;

  auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
  i32 window_x_offset = pa_sc_window_offset.window_x_offset;
  i32 window_y_offset = pa_sc_window_offset.window_y_offset;
  if (!regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable || window_x_offset > 0 ||
      window_y_offset > 0 || !(window_x_offset | window_y_offset)) {
    return 0;
  }
  if (!normalized_depth_control.z_enable && !normalized_depth_control.stencil_enable &&
      !normalized_color_mask) {
    return 0;
  }

  // From here on, 0 keeps the offset in the viewport.
  kept_in_viewport_out = true;

  // A host render target is only the pitch wide.
  if (window_x_offset && host_render_targets_used) {
    return 0;
  }
  if (regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_TL>().window_offset_disable) {
    return 0;
  }
  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  u32 pitch_pixels = rb_surface_info.surface_pitch;
  if (!pitch_pixels) {
    return 0;
  }
  u32 msaa_samples_x_log2 =
      static_cast<u32>(rb_surface_info.msaa_samples >= xenos::MSAASamples::k4X);
  u32 msaa_samples_y_log2 =
      static_cast<u32>(rb_surface_info.msaa_samples >= xenos::MSAASamples::k2X);
  i32 tile_width_pixels = static_cast<i32>(xenos::kEDRAMTileWidthSamples >> msaa_samples_x_log2);
  i32 tile_height_pixels = static_cast<i32>(xenos::kEDRAMTileHeightSamples >> msaa_samples_y_log2);
  if (window_x_offset % tile_width_pixels || window_y_offset % tile_height_pixels) {
    return 0;
  }
  u32 pitch_tiles_at_32bpp =
      ((pitch_pixels << msaa_samples_x_log2) + (xenos::kEDRAMTileWidthSamples - 1)) /
      xenos::kEDRAMTileWidthSamples;
  i32 window_offset_tiles =
      (window_y_offset / tile_height_pixels) * static_cast<i32>(pitch_tiles_at_32bpp) +
      window_x_offset / tile_width_pixels;

  if (host_render_targets_used) {
    // A host render target holds one EDRAM addressing period of rows past its base.
    i32 scissor_bottom = std::min(
        static_cast<i32>(regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_BR>().br_y),
        static_cast<i32>(regs.Get<xenos::reg::PA_SC_SCREEN_SCISSOR_BR>().br_y) - window_y_offset);
    u32 rows_end_tiles_at_32bpp =
        static_cast<u32>((scissor_bottom + tile_height_pixels - 1) / tile_height_pixels) *
        pitch_tiles_at_32bpp;
    if (rows_end_tiles_at_32bpp > xenos::kEDRAMTileCount) {
      return 0;
    }
    // 64bpp color rows must be in the period the scissor top is in.
    u32 rows_end_tiles_at_64bpp = rows_end_tiles_at_32bpp * 2;
    if (rows_end_tiles_at_64bpp > xenos::kEDRAMTileCount) {
      i32 scissor_top = std::max(
          static_cast<i32>(regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_TL>().tl_y),
          static_cast<i32>(regs.Get<xenos::reg::PA_SC_SCREEN_SCISSOR_TL>().tl_y) - window_y_offset);
      u32 rows_start_tiles_at_64bpp =
          static_cast<u32>(scissor_top / tile_height_pixels) * pitch_tiles_at_32bpp * 2;
      if (rows_end_tiles_at_64bpp > xenos::kEDRAMTileCount * 2 ||
          rows_start_tiles_at_64bpp < xenos::kEDRAMTileCount) {
        for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
          if (!(normalized_color_mask & (static_cast<u32>(0b1111) << (4 * i)))) {
            continue;
          }
          if (xenos::IsColorRenderTargetFormat64bpp(
                  regs.Get<xenos::reg::RB_COLOR_INFO>(
                          xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
                      .color_format)) {
            return 0;
          }
        }
      }
    }
  }

  kept_in_viewport_out = false;
  return window_offset_tiles;
}

namespace {

/** Whether a primitive with every vertex past the discard band can cover a scissor pixel. */
bool IsDiscardBandNeeded(const xenos::RegisterFile& regs) {
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  if (!IsPrimitivePolygonal(regs) ||
      (pa_su_sc_mode_cntl.poly_mode == xenos::PolygonModeEnable::kDualMode &&
       (pa_su_sc_mode_cntl.polymode_front_ptype != xenos::PolygonType::kTriangles ||
        pa_su_sc_mode_cntl.polymode_back_ptype != xenos::PolygonType::kTriangles))) {
    // Points and lines, also polygons drawn as them, reach past their vertices.
    return true;
  }
  // A triangle with every vertex past one side of the band covers no pixel inside the band.
  Scissor scissor;
  GetScissor(regs, scissor, false);
  if (!scissor.extent[0] || !scissor.extent[1]) {
    return false;
  }
  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
  bool window_offset = pa_su_sc_mode_cntl.vtx_window_offset_enable;
  const f32 scale[] = {
      pa_cl_vte_cntl.vport_x_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XSCALE) : 1.0f,
      pa_cl_vte_cntl.vport_y_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YSCALE) : 1.0f,
  };
  const f32 offset[] = {
      (pa_cl_vte_cntl.vport_x_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XOFFSET)
                                         : 0.0f) +
          (window_offset ? static_cast<f32>(pa_sc_window_offset.window_x_offset) : 0.0f),
      (pa_cl_vte_cntl.vport_y_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YOFFSET)
                                         : 0.0f) +
          (window_offset ? static_cast<f32>(pa_sc_window_offset.window_y_offset) : 0.0f),
  };
  const f32 discard_adj[] = {
      regs.Get<f32>(xenos::Register::PA_CL_GB_HORZ_DISC_ADJ),
      regs.Get<f32>(xenos::Register::PA_CL_GB_VERT_DISC_ADJ),
  };
  for (u32 i = 0; i < 2; ++i) {
    f32 extent = std::abs(scale[i]) * discard_adj[i];
    // True for NaN.
    if (!(static_cast<f32>(scissor.offset[i]) >= offset[i] - extent &&
          static_cast<f32>(scissor.offset[i] + scissor.extent[i]) <= offset[i] + extent)) {
      return true;
    }
  }
  return false;
}

/** Point sprite corners divide by the host NDC scale to get their user clip plane distances. */
bool ArePointUserPlanesFromNdc(const xenos::RegisterFile& regs,
                               xenos::reg::PA_CL_CLIP_CNTL pa_cl_clip_cntl) {
  return pa_cl_clip_cntl.ucp_ena && pa_cl_clip_cntl.ps_ucp_mode >= 2 &&
         regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList;
}

bool IsViewportScaleZero(const xenos::RegisterFile& regs, bool enabled, xenos::Register scale) {
  return enabled && regs.Get<f32>(scale) == 0.0f;
}

}  // namespace

DrawClipping GetDrawClipping(const xenos::RegisterFile& regs, bool guard_band,
                             const DrawClippingHost& host, bool discard_band) {
  DrawClipping clipping;
  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  if (!guard_band) {
    clipping.primitives_clipped = !pa_cl_clip_cntl.clip_disable;
    clipping.depth_clamped = pa_cl_clip_cntl.clip_disable;
    clipping.xy_unclipped = pa_cl_clip_cntl.clip_disable;
    return clipping;
  }
  clipping.primitives_clipped =
      !pa_cl_clip_cntl.clip_disable &&
      regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type != xenos::PrimitiveType::kRectangleList;
  if (!clipping.primitives_clipped) {
    clipping.xy_unclipped = true;
    // Hosts without depth clamping clip rectangle lists at the Z planes.
    clipping.depth_clamped = pa_cl_clip_cntl.clip_disable || host.depth_clamp;
    return clipping;
  }
  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  // The user clip planes and the vertex kill cull distance come first.
  u32 distances_used = rex::BitCount(static_cast<u32>(pa_cl_clip_cntl.ucp_ena)) + 1;
  bool raw_clipping = host.clip_distances && host.depth_clamp;
  // Raw distances move the viewport scale into the NDC scale; keep a zero one out for the points.
  bool point_planes_from_ndc = ArePointUserPlanesFromNdc(regs, pa_cl_clip_cntl);
  bool z_scale_zero =
      point_planes_from_ndc && IsViewportScaleZero(regs, pa_cl_vte_cntl.vport_z_scale_ena,
                                                   xenos::Register::PA_CL_VPORT_ZSCALE);
  bool xy_scale_zero =
      point_planes_from_ndc && (IsViewportScaleZero(regs, pa_cl_vte_cntl.vport_x_scale_ena,
                                                    xenos::Register::PA_CL_VPORT_XSCALE) ||
                                IsViewportScaleZero(regs, pa_cl_vte_cntl.vport_y_scale_ena,
                                                    xenos::Register::PA_CL_VPORT_YSCALE));
  if (raw_clipping && !z_scale_zero && (pa_cl_vte_cntl.vtx_z_fmt || !pa_cl_vte_cntl.vtx_w0_fmt) &&
      distances_used + 2 <= kMaxHostClipAndCullDistances) {
    clipping.z_clip_distances = true;
    clipping.z_clip_near_at_minus_w = !pa_cl_clip_cntl.dx_clip_space_def;
    distances_used += 2;
  }
  bool xy_raw = pa_cl_vte_cntl.vtx_xy_fmt || !pa_cl_vte_cntl.vtx_w0_fmt;
  if (raw_clipping && !xy_scale_zero && xy_raw &&
      distances_used + 4 <= kMaxHostClipAndCullDistances) {
    clipping.guard_band_clip_distances = true;
    distances_used += 4;
  }
  clipping.depth_clamped = clipping.z_clip_distances;
  clipping.xy_unclipped = clipping.guard_band_clip_distances;
  clipping.guard_band_viewport = !clipping.xy_unclipped;
  clipping.discard_band_cull_distances = discard_band && host.cull_distances && !xy_raw &&
                                         distances_used + 4 <= kMaxHostClipAndCullDistances &&
                                         IsDiscardBandNeeded(regs);
  return clipping;
}

u32 GetNormalizedColorMask(const xenos::RegisterFile& regs, u32 pixel_shader_writes_color_targets) {
  if (regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode != xenos::EDRAMMode::kColorDepth) {
    return 0;
  }
  u32 normalized_color_mask = 0;
  u32 rb_color_mask = regs[std::to_underlying(xenos::Register::RB_COLOR_MASK)];
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!(pixel_shader_writes_color_targets & (static_cast<u32>(1) << i))) {
      continue;
    }
    u32 format_component_mask =
        (static_cast<u32>(1) << xenos::GetColorRenderTargetFormatComponentCount(
             regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
                 .color_format)) -
        1;
    u32 rt_write_mask = (rb_color_mask >> (4 * i)) & format_component_mask;
    if (!rt_write_mask) {
      continue;
    }
    rt_write_mask |= 0b1111 & ~format_component_mask;
    normalized_color_mask |= rt_write_mask << (4 * i);
  }
  return normalized_color_mask;
}

bool IsBlendConstantAlphaReplicated(const xenos::RegisterFile& regs, u32 normalized_color_mask,
                                    u32 bound_depth_and_color_render_target_bits) {
  bool uses_constant_color = false;
  bool uses_constant_alpha = false;
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!(bound_depth_and_color_render_target_bits & (static_cast<u32>(1) << (1 + i))) ||
        !((normalized_color_mask >> (4 * i)) & 0b0111)) {
      continue;
    }
    auto blend_control =
        regs.Get<xenos::reg::RB_BLENDCONTROL>(xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]);
    if (blend_control.color_comb_fcn == xenos::BlendOp::kMin ||
        blend_control.color_comb_fcn == xenos::BlendOp::kMax) {
      continue;
    }
    for (xenos::BlendFactor factor :
         {blend_control.color_srcblend, blend_control.color_destblend}) {
      switch (factor) {
        case xenos::BlendFactor::kConstantColor:
        case xenos::BlendFactor::kOneMinusConstantColor:
          uses_constant_color = true;
          break;
        case xenos::BlendFactor::kConstantAlpha:
        case xenos::BlendFactor::kOneMinusConstantAlpha:
          uses_constant_alpha = true;
          break;
        default:
          break;
      }
    }
  }
  return uses_constant_alpha && !uses_constant_color;
}

void GetHostBlendConstant(const xenos::RegisterFile& regs, u32 normalized_color_mask,
                          u32 bound_depth_and_color_render_target_bits,
                          bool constant_alpha_color_factors, f32 constant_out[4]) {
  constant_out[0] = regs.Get<f32>(xenos::Register::RB_BLEND_RED);
  constant_out[1] = regs.Get<f32>(xenos::Register::RB_BLEND_GREEN);
  constant_out[2] = regs.Get<f32>(xenos::Register::RB_BLEND_BLUE);
  constant_out[3] = regs.Get<f32>(xenos::Register::RB_BLEND_ALPHA);
  if (!constant_alpha_color_factors &&
      IsBlendConstantAlphaReplicated(regs, normalized_color_mask,
                                     bound_depth_and_color_render_target_bits)) {
    constant_out[0] = constant_out[3];
    constant_out[1] = constant_out[3];
    constant_out[2] = constant_out[3];
  }
}

HostTessellationFactorRange GetHostTessellationFactorRange(const xenos::RegisterFile& regs,
                                                           xenos::TessellationMode mode) {
  const f32 min_level = regs.Get<f32>(xenos::Register::VGT_HOS_MIN_TESS_LEVEL);
  const f32 max_level = regs.Get<f32>(xenos::Register::VGT_HOS_MAX_TESS_LEVEL);
  switch (mode) {
    case xenos::TessellationMode::kDiscrete:
      return {guest_tessellation::GetDiscreteStep(max_level),
              static_cast<f32>(guest_tessellation::GetDiscreteSegments(max_level))};
    case xenos::TessellationMode::kContinuous:
      return {guest_tessellation::GetContinuousStep(max_level),
              static_cast<f32>(guest_tessellation::GetContinuousSegments(max_level))};
    default:
      return {min_level + 1.0f, max_level + 1.0f};
  }
}

PointSizeConstants GetPointSizeConstants(const xenos::RegisterFile& regs,
                                         bool point_size_by_export_mode) {
  PointSizeConstants constants;
  if (point_size_by_export_mode &&
      !IsPointSizeExported(regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().vs_export_mode)) {
    constants.vertex_diameter_min = -1.0f;
    constants.vertex_diameter_max = -1.0f;
  } else {
    auto pa_su_point_minmax = regs.Get<xenos::reg::PA_SU_POINT_MINMAX>();
    constants.vertex_diameter_min = static_cast<f32>(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
    constants.vertex_diameter_max = static_cast<f32>(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
  }
  auto pa_su_point_size = regs.Get<xenos::reg::PA_SU_POINT_SIZE>();
  constants.constant_diameter[0] = static_cast<f32>(pa_su_point_size.width) * (2.0f / 16.0f);
  constants.constant_diameter[1] = static_cast<f32>(pa_su_point_size.height) * (2.0f / 16.0f);
  return constants;
}

InterlockPixelShaderSpecialization GetInterlockPixelShaderSpecialization(
    const xenos::RegisterFile& regs, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    u32 normalized_color_mask) {
  InterlockPixelShaderSpecialization specialization;
  specialization.depth_stencil_disabled =
      !normalized_depth_control.z_enable && !normalized_depth_control.stencil_enable;
  const xenos::MSAASamples msaa_samples = regs.Get<xenos::reg::RB_SURFACE_INFO>().msaa_samples;
  if (msaa_samples <= xenos::MSAASamples::k4X) {
    specialization.msaa_samples = msaa_samples;
  }
  // The shader skips render targets without written components at run time.
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!((normalized_color_mask >> (4 * i)) & 0b1111)) {
      continue;
    }
    const xenos::ColorRenderTargetFormat format =
        regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
            .color_format;
    if (xenos::IsColorRenderTargetFormatValid(format)) {
      specialization.color_formats[i] = format;
    }
    if ((regs[xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] & kBlendControlFactorsOpsMask) !=
        kBlendControlNoBlend) {
      specialization.no_blend = false;
    }
  }
  return specialization;
}

MinMaxSourceAlphaPremultiply GetMinMaxSourceAlphaPremultiply(const xenos::RegisterFile& regs,
                                                             u32 rt_index) {
  REX_ASSERT(rt_index < xenos::kMaxColorRenderTargets);
  auto blend_control = regs.Get<xenos::reg::RB_BLENDCONTROL>(
      xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[rt_index]);
  auto is_min_max = [](xenos::BlendOp op) {
    return op == xenos::BlendOp::kMin || op == xenos::BlendOp::kMax;
  };
  auto reads_source_alpha = [](xenos::BlendFactor factor) {
    return factor == xenos::BlendFactor::kSrcAlpha ||
           factor == xenos::BlendFactor::kOneMinusSrcAlpha ||
           factor == xenos::BlendFactor::kSrcAlphaSaturate;
  };
  MinMaxSourceAlphaPremultiply premultiply;
  premultiply.color = is_min_max(blend_control.color_comb_fcn) &&
                      blend_control.color_srcblend == xenos::BlendFactor::kSrcAlpha &&
                      blend_control.color_destblend == xenos::BlendFactor::kOne;
  // In the alpha slot, SRC_COLOR reads the source alpha, as SRC_ALPHA does.
  premultiply.alpha = is_min_max(blend_control.alpha_comb_fcn) &&
                      (blend_control.alpha_srcblend == xenos::BlendFactor::kSrcAlpha ||
                       blend_control.alpha_srcblend == xenos::BlendFactor::kSrcColor) &&
                      blend_control.alpha_destblend == xenos::BlendFactor::kOne &&
                      (is_min_max(blend_control.color_comb_fcn) ||
                       !(reads_source_alpha(blend_control.color_srcblend) ||
                         reads_source_alpha(blend_control.color_destblend)));
  return premultiply;
}

namespace {

/**
 * The address validation of the SPIR-V and DXBC memory export, and a nonzero index count. Y is not
 * checked, as it holds the index the shader adds at run time.
 */
bool IsMemExportStreamAddressValid(const xenos::MemExportStream& stream) {
  using xenos::kMemExportAddressCheckShifts;
  using xenos::kMemExportAddressCheckValues;
  return (stream.dword_0 >> kMemExportAddressCheckShifts[0]) == kMemExportAddressCheckValues[0] &&
         (stream.dword_2 >> kMemExportAddressCheckShifts[2]) == kMemExportAddressCheckValues[2] &&
         (stream.dword_3 >> kMemExportAddressCheckShifts[3]) == kMemExportAddressCheckValues[3] &&
         stream.index_count;
}

}  // namespace

bool IsMemExportStreamWritten(const xenos::MemExportStream& stream) {
  return IsMemExportStreamAddressValid(stream) &&
         xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(stream.format))->type ==
             xenos::FormatType::kResolvable;
}

Fixed16RemappedOutputs GetFixed16RemappedOutputs(xenos::reg::RB_BLENDCONTROL blend_control,
                                                 bool has_alpha, bool alpha_written) {
  const bool blending = (blend_control.value & 0x1FFF1FFF) != 0x00010001;
  auto takes_destination = [&](xenos::BlendOp op, xenos::BlendFactor factor, bool alpha_slot) {
    if (!blending || op == xenos::BlendOp::kMin || op == xenos::BlendOp::kMax) {
      return false;
    }
    // In the alpha slot, DST_COLOR is the destination alpha.
    if (factor == xenos::BlendFactor::kDstAlpha ||
        (alpha_slot && factor == xenos::BlendFactor::kDstColor)) {
      return has_alpha;
    }
    return factor == xenos::BlendFactor::kDstColor;
  };
  Fixed16RemappedOutputs remapped;
  remapped.color =
      !takes_destination(blend_control.color_comb_fcn, blend_control.color_srcblend, false);
  remapped.alpha =
      has_alpha && alpha_written &&
      !takes_destination(blend_control.alpha_comb_fcn, blend_control.alpha_srcblend, true);
  return remapped;
}

MinMaxSourceAlphaPremultiplyMasks GetMinMaxSourceAlphaPremultiplyMasks(
    const xenos::RegisterFile& regs, u32 normalized_color_mask, bool rg16_remapped,
    bool rgba16_remapped, bool remap_per_channel) {
  MinMaxSourceAlphaPremultiplyMasks masks;
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    const u32 rt_write_mask = (normalized_color_mask >> (4 * i)) & 0b1111;
    if (!rt_write_mask) {
      continue;
    }
    const MinMaxSourceAlphaPremultiply premultiply = GetMinMaxSourceAlphaPremultiply(regs, i);
    // Only the written components need the factor.
    const bool color = premultiply.color && (rt_write_mask & 0b0111) != 0;
    const bool alpha = premultiply.alpha && (rt_write_mask & 0b1000) != 0;
    masks.color |= u32{color} << i;
    masks.alpha |= u32{alpha} << i;
    if (color || alpha) {
      const xenos::ColorRenderTargetFormat format =
          regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
              .color_format;
      bool fixed16_scaled =
          (format == xenos::ColorRenderTargetFormat::k_16_16 && rg16_remapped) ||
          (format == xenos::ColorRenderTargetFormat::k_16_16_16_16 && rgba16_remapped);
      if (fixed16_scaled && remap_per_channel) {
        fixed16_scaled =
            GetFixed16RemappedOutputs(regs.Get<xenos::reg::RB_BLENDCONTROL>(
                                          xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]),
                                      format == xenos::ColorRenderTargetFormat::k_16_16_16_16,
                                      (rt_write_mask >> 3) & 1)
                .alpha;
      }
      masks.fixed16_scaled |= u32{fixed16_scaled} << i;
    }
  }
  return masks;
}

bool IsRT0DualSourceBlendNeeded(const xenos::RegisterFile& regs,
                                u32 pixel_shader_writes_color_targets, bool rg16_remapped,
                                bool rgba16_remapped, bool remap_per_channel) {
  const u32 rt0_write_mask =
      GetNormalizedColorMask(regs, pixel_shader_writes_color_targets) & 0b1111;
  if (pixel_shader_writes_color_targets != 0b1 || !rt0_write_mask) {
    return false;
  }
  const xenos::ColorRenderTargetFormat format =
      regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[0])
          .color_format;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16:
      if (!rg16_remapped) {
        return false;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      if (!rgba16_remapped) {
        return false;
      }
      break;
    default:
      return false;
  }
  auto blend_control =
      regs.Get<xenos::reg::RB_BLENDCONTROL>(xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[0]);
  if (remap_per_channel) {
    const Fixed16RemappedOutputs remapped = GetFixed16RemappedOutputs(
        blend_control, format == xenos::ColorRenderTargetFormat::k_16_16_16_16,
        (rt0_write_mask >> 3) & 1);
    auto is_source_color = [](xenos::BlendFactor factor) {
      return factor == xenos::BlendFactor::kSrcColor ||
             factor == xenos::BlendFactor::kOneMinusSrcColor;
    };
    auto is_source_alpha = [](xenos::BlendFactor factor) {
      return factor == xenos::BlendFactor::kSrcAlpha ||
             factor == xenos::BlendFactor::kOneMinusSrcAlpha;
    };
    const bool color_min_max = IsBlendMinMax(blend_control.color_comb_fcn);
    const bool alpha_min_max = IsBlendMinMax(blend_control.alpha_comb_fcn);
    const bool reads_color = !color_min_max && (is_source_color(blend_control.color_srcblend) ||
                                                is_source_color(blend_control.color_destblend));
    // In the alpha slot, the color factors read the alpha.
    const bool reads_alpha =
        (!color_min_max && (is_source_alpha(blend_control.color_srcblend) ||
                            is_source_alpha(blend_control.color_destblend))) ||
        (!alpha_min_max && (IsSourceBlendFactor(blend_control.alpha_srcblend) ||
                            IsSourceBlendFactor(blend_control.alpha_destblend)));
    return remapped.color && (reads_color || (reads_alpha && remapped.alpha));
  }
  return (!IsBlendMinMax(blend_control.color_comb_fcn) &&
          (IsSourceBlendFactor(blend_control.color_srcblend) ||
           IsSourceBlendFactor(blend_control.color_destblend))) ||
         (!IsBlendMinMax(blend_control.alpha_comb_fcn) &&
          (IsSourceBlendFactor(blend_control.alpha_srcblend) ||
           IsSourceBlendFactor(blend_control.alpha_destblend)));
}

namespace {

/** Both ends of the values a register component may hold, infinite if unknown. */
struct ShaderValueRange {
  float low = -std::numeric_limits<float>::infinity();
  float high = std::numeric_limits<float>::infinity();
  bool IsKnown() const { return std::isfinite(low) && std::isfinite(high); }
};

/** Whether the sum of two floats is exact as a double. */
bool IsDoubleSumExact(float a, float b) {
  const double a_abs = std::abs(double{a});
  const double b_abs = std::abs(double{b});
  return a_abs == 0.0 || b_abs == 0.0 || std::max(a_abs, b_abs) < std::min(a_abs, b_abs) * 0x1p28;
}

/**
 * The values the host may store for a result between two bounds, rounding to nearest or toward
 * zero and flushing denormals.
 */
ShaderValueRange RoundShaderValueRange(double low, bool is_low_exact, double high,
                                       bool is_high_exact) {
  if (!(low <= high) || !(low >= -FLT_MAX) || !(high <= FLT_MAX)) {
    return {};
  }
  ShaderValueRange range;
  range.low = static_cast<float>(low);
  if (!is_low_exact || double{range.low} != low) {
    range.low = std::nextafter(range.low, -std::numeric_limits<float>::infinity());
  }
  if (range.low > 0.0f && range.low < FLT_MIN) {
    range.low = 0.0f;
  }
  range.high = static_cast<float>(high);
  if (!is_high_exact || double{range.high} != high) {
    range.high = std::nextafter(range.high, std::numeric_limits<float>::infinity());
  }
  if (range.high < 0.0f && range.high > -FLT_MIN) {
    range.high = 0.0f;
  }
  return range;
}

ShaderValueRange NegateShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  range.low = -a.high;
  range.high = -a.low;
  return range;
}

ShaderValueRange AddShaderValueRanges(const ShaderValueRange& a, const ShaderValueRange& b) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return {};
  }
  return RoundShaderValueRange(double{a.low} + double{b.low}, IsDoubleSumExact(a.low, b.low),
                               double{a.high} + double{b.high}, IsDoubleSumExact(a.high, b.high));
}

ShaderValueRange MultiplyShaderValueRanges(const ShaderValueRange& a, const ShaderValueRange& b) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return {};
  }
  // Products of two floats are exact as doubles.
  const double products[] = {double{a.low} * double{b.low}, double{a.low} * double{b.high},
                             double{a.high} * double{b.low}, double{a.high} * double{b.high}};
  const auto [low, high] = std::minmax_element(std::begin(products), std::end(products));
  return RoundShaderValueRange(*low, true, *high, true);
}

/** For an operation that keeps the order of the values and does not round. */
template <typename Operation>
ShaderValueRange MapShaderValueRange(const ShaderValueRange& a, Operation operation) {
  ShaderValueRange range;
  if (a.IsKnown()) {
    range.low = operation(a.low);
    range.high = operation(a.high);
  }
  return range;
}

/** For choosing one of two values in a way that keeps their order. */
template <typename Operation>
ShaderValueRange MapShaderValueRanges(const ShaderValueRange& a, const ShaderValueRange& b,
                                      Operation operation) {
  ShaderValueRange range;
  if (a.IsKnown() && b.IsKnown()) {
    range.low = operation(a.low, b.low);
    range.high = operation(a.high, b.high);
  }
  return range;
}

ShaderValueRange FractionShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  if (a.IsKnown()) {
    range.low = 0.0f;
    range.high = 1.0f;
  }
  return range;
}

ShaderValueRange SaturateShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  range.low = a.IsKnown() ? std::clamp(a.low, 0.0f, 1.0f) : 0.0f;
  range.high = a.IsKnown() ? std::clamp(a.high, 0.0f, 1.0f) : 1.0f;
  return range;
}

struct MemExportAddressState {
  ShaderValueRange registers[xenos::kMaxShaderTempRegisters][4];
  ShaderValueRange previous_scalar;
};

ShaderValueRange GetOperandValueRange(const xenos::RegisterFile& regs, u32 float_constants_base,
                                      const MemExportAddressState& state,
                                      const InstructionOperand& operand, u32 component_index) {
  const SwizzleSource component = operand.GetComponent(component_index);
  if (operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      component > SwizzleSource::kW) {
    return {};
  }
  const u32 component_offset =
      std::to_underlying(component) - std::to_underlying(SwizzleSource::kX);
  ShaderValueRange range;
  if (operand.storage_source == InstructionStorageSource::kRegister) {
    range = state.registers[operand.storage_index][component_offset];
  } else if (operand.storage_source == InstructionStorageSource::kConstantFloat) {
    const u32 constant_index = float_constants_base + operand.storage_index;
    if (constant_index >= 512) {
      return {};
    }
    const float value =
        std::bit_cast<float>(regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) +
                                  4 * constant_index + component_offset]);
    // The host may flush a denormal.
    const bool is_denormal = std::abs(value) < FLT_MIN;
    range.low = is_denormal ? std::min(value, 0.0f) : value;
    range.high = is_denormal ? std::max(value, 0.0f) : value;
  }
  if (!range.IsKnown()) {
    return {};
  }
  if (operand.is_absolute_value) {
    if (range.high <= 0.0f) {
      range = NegateShaderValueRange(range);
    } else if (range.low < 0.0f) {
      range.high = std::max(-range.low, range.high);
      range.low = 0.0f;
    }
  }
  if (operand.is_negated) {
    range = NegateShaderValueRange(range);
  }
  return range;
}

ShaderValueRange GetAluVectorResultRange(const xenos::RegisterFile& regs, u32 float_constants_base,
                                         const MemExportAddressState& state,
                                         const ParsedALUInstruction& alu, u32 component_index) {
  const auto operand = [&](u32 operand_index) {
    return GetOperandValueRange(regs, float_constants_base, state,
                                alu.vector_operands[operand_index], component_index);
  };
  switch (alu.vector_opcode) {
    case xenos::ucode::AluVectorOpcode::kAdd:
      return AddShaderValueRanges(operand(0), operand(1));
    case xenos::ucode::AluVectorOpcode::kMul:
      return MultiplyShaderValueRanges(operand(0), operand(1));
    case xenos::ucode::AluVectorOpcode::kMad:
      // Covers both a rounded and an exact product.
      return AddShaderValueRanges(MultiplyShaderValueRanges(operand(0), operand(1)), operand(2));
    case xenos::ucode::AluVectorOpcode::kMax:
      return MapShaderValueRanges(operand(0), operand(1),
                                  [](float a, float b) { return std::max(a, b); });
    case xenos::ucode::AluVectorOpcode::kMin:
      return MapShaderValueRanges(operand(0), operand(1),
                                  [](float a, float b) { return std::min(a, b); });
    case xenos::ucode::AluVectorOpcode::kFrc:
      return FractionShaderValueRange(operand(0));
    case xenos::ucode::AluVectorOpcode::kTrunc:
      return MapShaderValueRange(operand(0), [](float a) { return std::trunc(a); });
    case xenos::ucode::AluVectorOpcode::kFloor:
      return MapShaderValueRange(operand(0), [](float a) { return std::floor(a); });
    default:
      return {};
  }
}

ShaderValueRange GetAluScalarResultRange(const xenos::RegisterFile& regs, u32 float_constants_base,
                                         const MemExportAddressState& state,
                                         const ParsedALUInstruction& alu) {
  const auto operand = [&](u32 operand_index, u32 component_index) {
    return GetOperandValueRange(regs, float_constants_base, state,
                                alu.scalar_operands[operand_index], component_index);
  };
  switch (alu.scalar_opcode) {
    case xenos::ucode::AluScalarOpcode::kAdds:
      return AddShaderValueRanges(operand(0, 0), operand(0, 1));
    case xenos::ucode::AluScalarOpcode::kSubs:
      return AddShaderValueRanges(operand(0, 0), NegateShaderValueRange(operand(0, 1)));
    case xenos::ucode::AluScalarOpcode::kMuls:
      return MultiplyShaderValueRanges(operand(0, 0), operand(0, 1));
    case xenos::ucode::AluScalarOpcode::kMaxs:
      return MapShaderValueRanges(operand(0, 0), operand(0, 1),
                                  [](float a, float b) { return std::max(a, b); });
    case xenos::ucode::AluScalarOpcode::kMins:
      return MapShaderValueRanges(operand(0, 0), operand(0, 1),
                                  [](float a, float b) { return std::min(a, b); });
    case xenos::ucode::AluScalarOpcode::kFrcs:
      return FractionShaderValueRange(operand(0, 0));
    case xenos::ucode::AluScalarOpcode::kTruncs:
      return MapShaderValueRange(operand(0, 0), [](float a) { return std::trunc(a); });
    case xenos::ucode::AluScalarOpcode::kFloors:
      return MapShaderValueRange(operand(0, 0), [](float a) { return std::floor(a); });
    case xenos::ucode::AluScalarOpcode::kMulsc0:
    case xenos::ucode::AluScalarOpcode::kMulsc1:
      return MultiplyShaderValueRanges(operand(0, 0), operand(1, 0));
    case xenos::ucode::AluScalarOpcode::kAddsc0:
    case xenos::ucode::AluScalarOpcode::kAddsc1:
      return AddShaderValueRanges(operand(0, 0), operand(1, 0));
    case xenos::ucode::AluScalarOpcode::kSubsc0:
    case xenos::ucode::AluScalarOpcode::kSubsc1:
      return AddShaderValueRanges(operand(0, 0), NegateShaderValueRange(operand(1, 0)));
    case xenos::ucode::AluScalarOpcode::kRetainPrev:
      return state.previous_scalar;
    default:
      return {};
  }
}

/**
 * Adds the elements first_element to last_element of the stream in a float constant, as far as
 * the stream has them, merged with the ranges it overlaps or touches.
 */
void AddMemExportElementRange(const xenos::RegisterFile& regs, u32 float_constant_index,
                              u32 first_element, u32 last_element,
                              std::vector<MemExportRange>& ranges_out) {
  const xenos::MemExportStream stream = regs.GetMemExportStream(float_constant_index);
  if (!IsMemExportStreamAddressValid(stream)) {
    return;
  }
  const xenos::FormatInfo& format_info =
      *xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(stream.format));
  if (format_info.type != xenos::FormatType::kResolvable) {
    REXGPU_ERROR("Unsupported memexport format {}", format_info.name);
    return;
  }
  last_element = std::min(last_element, static_cast<u32>(stream.index_count) - 1);
  if (first_element > last_element) {
    return;
  }
  const u32 element_size_bytes = format_info.bits_per_pixel >> 3;
  // The shaders mask the base too.
  const u32 stream_base_bytes = ToPhysicalAddressDwords(stream.base_address) << 2;
  u32 range_start = (stream_base_bytes + first_element * element_size_bytes) & ~u32{3};
  u32 range_end = stream_base_bytes + (last_element + 1) * element_size_bytes;
  for (auto it = ranges_out.begin(); it != ranges_out.end();) {
    const u32 other_start = it->base_address_dwords << 2;
    const u32 other_end = other_start + it->size_bytes;
    if (range_start > other_end || other_start > range_end) {
      ++it;
      continue;
    }
    range_start = std::min(range_start, other_start);
    range_end = std::max(range_end, other_end);
    // The grown range may now reach the ones checked before.
    ranges_out.erase(it);
    it = ranges_out.begin();
  }
  ranges_out.emplace_back(range_start >> 2, range_end - range_start);
}

/** Follows eA Y through the memexport address steps of a vertex shader from its vertex indices. */
void AddVertexIndexMemExportRanges(const xenos::RegisterFile& regs, const Shader& shader,
                                   const VertexIndexRange& vertex_indices,
                                   std::vector<MemExportRange>& ranges_out) {
  const u32 float_constants_base = GetHostFloatConstantBase(shader.GetType());
  MemExportAddressState state;
  state.registers[0][0].low = static_cast<float>(vertex_indices.first);
  state.registers[0][0].high = static_cast<float>(vertex_indices.last);
  // eM# is written to the element # after the one at the index.
  const u32 em_written = shader.GetMemExportEMWritten();
  const u32 em_first = static_cast<u32>(std::countr_zero(em_written));
  const u32 em_last = static_cast<u32>(std::bit_width(em_written)) - 1;
  for (const Shader::MemExportAddressStep& step : shader.GetMemExportAddressSteps()) {
    if (!step.is_alu) {
      const auto set_unknown = [&](u32 register_index) {
        for (u32 i = 0; i < 4; ++i) {
          if (step.unknown_components & (u32{1} << i)) {
            state.registers[register_index][i] = {};
          }
        }
      };
      if (step.unknown_loop_constant == UINT32_MAX) {
        set_unknown(step.unknown_register);
        continue;
      }
      xenos::LoopConstant loop_constant;
      loop_constant.value = regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_LOOP_00) +
                                 step.unknown_loop_constant];
      // The SPIR-V shaders wrap the index to the register file and drop writes past the registers
      // they have, which absolute reads do not reach.
      i32 loop_address = static_cast<i32>(loop_constant.start);
      for (u32 i = 0; i < loop_constant.count; ++i, loop_address += loop_constant.step) {
        set_unknown(static_cast<u32>(static_cast<i32>(step.unknown_register) + loop_address) &
                    (xenos::kMaxShaderTempRegisters - 1));
      }
      continue;
    }
    // Both operations read their operands before either result is stored.
    const ParsedALUInstruction& alu = step.alu;
    const InstructionResult& vector_result = alu.vector_and_constant_result;
    ShaderValueRange vector_values[4];
    for (u32 i = 0; i < 4; ++i) {
      if (!(step.alu_vector_components & (u32{1} << i))) {
        continue;
      }
      ShaderValueRange& value = vector_values[i];
      if (vector_result.components[i] > SwizzleSource::kW) {
        value.low = value.high = vector_result.components[i] == SwizzleSource::k1 ? 1.0f : 0.0f;
        continue;
      }
      value = GetAluVectorResultRange(regs, float_constants_base, state, alu, i);
      if (vector_result.is_clamped) {
        value = SaturateShaderValueRange(value);
      }
    }
    ShaderValueRange scalar_value;
    if (step.alu_scalar) {
      scalar_value = GetAluScalarResultRange(regs, float_constants_base, state, alu);
    }

    if (step.stream_constant != UINT32_MAX) {
      // The host exports for a Y of 2^23 plus a 23 bit index.
      const ShaderValueRange& index_value = vector_values[1];
      float first_value = 0x1p23f;
      float last_value = 0x1p24f - 1.0f;
      if (index_value.IsKnown()) {
        first_value = std::max(std::ceil(index_value.low), first_value);
        last_value = std::min(std::floor(index_value.high), last_value);
      }
      if (first_value <= last_value) {
        AddMemExportElementRange(regs, float_constants_base + step.stream_constant,
                                 static_cast<u32>(first_value) - (u32{1} << 23) + em_first,
                                 static_cast<u32>(last_value) - (u32{1} << 23) + em_last,
                                 ranges_out);
      }
    } else if (vector_result.storage_target == InstructionStorageTarget::kRegister) {
      for (u32 i = 0; i < 4; ++i) {
        if (step.alu_vector_components & (u32{1} << i)) {
          state.registers[vector_result.storage_index][i] = vector_values[i];
        }
      }
    }
    if (step.alu_scalar) {
      // The previous scalar is the result before saturation.
      if (alu.scalar_opcode != xenos::ucode::AluScalarOpcode::kRetainPrev) {
        state.previous_scalar = scalar_value;
      }
      const InstructionResult& scalar_result = alu.scalar_result;
      if (scalar_result.storage_target == InstructionStorageTarget::kRegister) {
        if (scalar_result.is_clamped) {
          scalar_value = SaturateShaderValueRange(scalar_value);
        }
        const u32 scalar_write_mask = scalar_result.GetUsedWriteMask();
        for (u32 i = 0; i < 4; ++i) {
          if (scalar_write_mask & (u32{1} << i)) {
            state.registers[scalar_result.storage_index][i] = scalar_value;
          }
        }
      }
    }
  }
}

/** Whether the values multiplied into eA change only the index of the streams. */
bool AreMemExportStreamsConstant(const xenos::RegisterFile& regs, const Shader& shader) {
  if (shader.HasUnknownMemExportMultiplier()) {
    return false;
  }
  const u32 float_constants_first = std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) +
                                    4 * GetHostFloatConstantBase(shader.GetType());
  for (const auto& [constant_index, marker_components] : shader.GetMemExportMultiplierConstants()) {
    for (u32 i = 0; i < 4; ++i) {
      // +-0 times anything is +0 with the Shader Model 3 multiplication the shaders emulate.
      if ((marker_components & (u32{1} << i)) &&
          (regs[float_constants_first + 4 * constant_index + i] & 0x7FFFFFFF)) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

void AddMemExportRanges(const xenos::RegisterFile& regs, const Shader& shader,
                        std::vector<MemExportRange>& ranges_out,
                        const VertexIndexRange* vertex_indices) {
  if (!shader.GetMemExportEMWritten()) {
    return;
  }
  if (vertex_indices && !shader.GetMemExportAddressSteps().empty() &&
      AreMemExportStreamsConstant(regs, shader)) {
    AddVertexIndexMemExportRanges(regs, shader, *vertex_indices, ranges_out);
    return;
  }
  const u32 float_constants_base = GetHostFloatConstantBase(shader.GetType());
  for (u32 constant_index : shader.GetMemExportStreamConstants()) {
    xenos::MemExportStream stream = regs.GetMemExportStream(float_constants_base + constant_index);
    if (!IsMemExportStreamAddressValid(stream)) {
      continue;
    }
    const xenos::FormatInfo& format_info =
        *xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(stream.format));
    if (format_info.type != xenos::FormatType::kResolvable) {
      REXGPU_ERROR("Unsupported memexport format {}", format_info.name);
      continue;
    }
    u32 stream_size_bytes = stream.index_count * (format_info.bits_per_pixel >> 3);
    // The shaders mask the base too.
    const u32 stream_base_address_dwords = ToPhysicalAddressDwords(stream.base_address);
    bool range_reused = false;
    for (MemExportRange& range : ranges_out) {
      if (range.base_address_dwords == stream_base_address_dwords) {
        range.size_bytes = std::max(range.size_bytes, stream_size_bytes);
        range_reused = true;
        break;
      }
    }
    if (!range_reused) {
      ranges_out.emplace_back(stream_base_address_dwords, stream_size_bytes);
    }
  }
}

bool AreMemExportRangesComplete(const xenos::RegisterFile& regs, const Shader& shader) {
  if (!shader.GetMemExportEMWritten()) {
    return true;
  }
  const u32 float_constants_base = GetHostFloatConstantBase(shader.GetType());
  bool all_streams_written = true;
  for (u32 constant_index : shader.GetMemExportStreamConstants()) {
    if (!IsMemExportStreamWritten(regs.GetMemExportStream(float_constants_base + constant_index))) {
      all_streams_written = false;
      break;
    }
  }
  return all_streams_written || AreMemExportStreamsConstant(regs, shader);
}

xenos::CopySampleSelect SanitizeCopySampleSelect(xenos::CopySampleSelect copy_sample_select,
                                                 xenos::MSAASamples msaa_samples, bool is_depth) {
  if (msaa_samples >= xenos::MSAASamples::k4X) {
    if (copy_sample_select > xenos::CopySampleSelect::k0123) {
      copy_sample_select = xenos::CopySampleSelect::k0123;
    }
    if (is_depth) {
      switch (copy_sample_select) {
        case xenos::CopySampleSelect::k01:
        case xenos::CopySampleSelect::k0123:
          copy_sample_select = xenos::CopySampleSelect::k0;
          break;
        case xenos::CopySampleSelect::k23:
          copy_sample_select = xenos::CopySampleSelect::k2;
          break;
        default:
          break;
      }
    }
  } else if (msaa_samples >= xenos::MSAASamples::k2X) {
    switch (copy_sample_select) {
      case xenos::CopySampleSelect::k2:
        copy_sample_select = xenos::CopySampleSelect::k0;
        break;
      case xenos::CopySampleSelect::k3:
        copy_sample_select = xenos::CopySampleSelect::k1;
        break;
      default:
        if (copy_sample_select > xenos::CopySampleSelect::k01) {
          copy_sample_select = xenos::CopySampleSelect::k01;
        }
    }
    if (is_depth && copy_sample_select == xenos::CopySampleSelect::k01) {
      copy_sample_select = xenos::CopySampleSelect::k0;
    }
  } else {
    copy_sample_select = xenos::CopySampleSelect::k0;
  }
  return copy_sample_select;
}

void GetResolveEDRAMTileSpan(ResolveEDRAMLayout edram_info, ResolveCoordinates coordinate_info,
                             u32 height_div_8, u32& base_out, u32& row_length_used_out,
                             u32& rows_out) {
  u32 x_scale_log2 = 3 + static_cast<u32>(edram_info.msaa_samples >= xenos::MSAASamples::k4X) +
                     edram_info.format_is_64bpp;
  u32 x0 = (coordinate_info.edram_offset_x_div_8 << x_scale_log2) / xenos::kEDRAMTileWidthSamples;
  u32 x1 = (((coordinate_info.edram_offset_x_div_8 + coordinate_info.width_div_8) << x_scale_log2) +
            (xenos::kEDRAMTileWidthSamples - 1)) /
           xenos::kEDRAMTileWidthSamples;
  u32 y_scale_log2 = 3 + static_cast<u32>(edram_info.msaa_samples >= xenos::MSAASamples::k2X);
  u32 y0 = (coordinate_info.edram_offset_y_div_8 << y_scale_log2) / xenos::kEDRAMTileHeightSamples;
  u32 y1 = (((coordinate_info.edram_offset_y_div_8 + height_div_8) << y_scale_log2) +
            (xenos::kEDRAMTileHeightSamples - 1)) /
           xenos::kEDRAMTileHeightSamples;
  base_out = edram_info.base_tiles + y0 * edram_info.pitch_tiles + x0;
  row_length_used_out = x1 - x0;
  rows_out = y1 - y0;
}

const ResolveCopyShaderTraits
    kResolveCopyShaderInfo[static_cast<size_t>(ResolveCopyShaderIndex::kCount)] = {
        {"Resolve Copy Fast 32bpp 1x/2xMSAA", 4, 6, 3},
        {"Resolve Copy Fast 32bpp 4xMSAA", 4, 6, 3},
        {"Resolve Copy Fast 64bpp 1x/2xMSAA", 4, 5, 3},
        {"Resolve Copy Fast 64bpp 4xMSAA", 4, 5, 3},
        {"Resolve Copy Full 8bpp", 3, 6, 3},
        {"Resolve Copy Full 16bpp", 3, 5, 3},
        {"Resolve Copy Full 32bpp", 4, 5, 3},
        {"Resolve Copy Full 64bpp", 4, 5, 3},
        {"Resolve Copy Full 128bpp", 4, 4, 3},
        {"Resolve Copy Compare", 3, 7, 3},
};

bool GetResolveInfo(const XenosSettings& settings, const xenos::RegisterFile& regs,
                    IPhysicalMemory& memory, u32 draw_resolution_scale_x,
                    u32 draw_resolution_scale_y, bool fixed_rg16_truncated_to_minus_1_to_1,
                    bool fixed_rgba16_truncated_to_minus_1_to_1, ResolveRequest& info_out) {
  info_out.coordinate_info.packed = 0;
  info_out.height_div_8 = 0;

  auto rb_copy_control = regs.Get<xenos::reg::RB_COPY_CONTROL>();
  info_out.rb_copy_control = rb_copy_control;

  // The null command only clears, with no write to memory.
  const bool copy_null = rb_copy_control.copy_command == xenos::CopyCommand::kNull;
  const bool copy_compare = rb_copy_control.copy_command == xenos::CopyCommand::kConstantOne;

  xenos::VertexFetch fetch = regs.GetVertexFetch(0);
  if (fetch.type != xenos::FetchConstantType::kVertex || fetch.size != 3 * 2) {
    REXGPU_ERROR("Unsupported resolve vertex buffer format");
    REX_ASSERT_ALWAYS();
    return false;
  }
  const f32* vertices_guest =
      GetPhysicalForRead<f32>(memory, fetch.address * sizeof(u32), 6 * sizeof(f32));
  if (!vertices_guest) {
    REXGPU_ERROR("Resolve vertex buffer is outside physical memory");
    return false;
  }
  f32 half_pixel_offset =
      regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero ? 0.5f
                                                                                        : 0.0f;
  i32 vertices_fixed[6];
  for (size_t i = 0; i < rex::CountOf(vertices_fixed); ++i) {
    vertices_fixed[i] = gpu::FloatToD3D11Fixed16p8(xenos::GPUSwap(vertices_guest[i], fetch.endian) +
                                                   half_pixel_offset);
  }
  // Inclusive.
  i32 x0 = std::min(std::min(vertices_fixed[0], vertices_fixed[2]), vertices_fixed[4]);
  i32 y0 = std::min(std::min(vertices_fixed[1], vertices_fixed[3]), vertices_fixed[5]);
  // Exclusive.
  i32 x1 = std::max(std::max(vertices_fixed[0], vertices_fixed[2]), vertices_fixed[4]);
  i32 y1 = std::max(std::max(vertices_fixed[1], vertices_fixed[3]), vertices_fixed[5]);
  // Top left includes 0.5, so 0.128 covers pixel 0 and 0.129 does not.
  x0 = (x0 + 127) >> 8;
  y0 = (y0 + 127) >> 8;
  // Bottom right excludes 0.5.
  x1 = (x1 + 127) >> 8;
  y1 = (y1 + 127) >> 8;

  auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();

  if (regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
    x0 += pa_sc_window_offset.window_x_offset;
    y0 += pa_sc_window_offset.window_y_offset;
    x1 += pa_sc_window_offset.window_x_offset;
    y1 += pa_sc_window_offset.window_y_offset;
  }

  Scissor scissor;
  // Pitch is clamped later after alignment, as it may not be a multiple of 8.
  GetScissor(regs, scissor, false);
  i32 scissor_right = static_cast<i32>(scissor.offset[0] + scissor.extent[0]);
  i32 scissor_bottom = static_cast<i32>(scissor.offset[1] + scissor.extent[1]);
  x0 = std::clamp(x0, static_cast<i32>(scissor.offset[0]), scissor_right);
  y0 = std::clamp(y0, static_cast<i32>(scissor.offset[1]), scissor_bottom);
  x1 = std::clamp(x1, static_cast<i32>(scissor.offset[0]), scissor_right);
  y1 = std::clamp(y1, static_cast<i32>(scissor.offset[1]), scissor_bottom);

  REX_ASSERT(x0 <= x1 && y0 <= y1);

  x0 &= ~static_cast<i32>(xenos::kResolveAlignmentPixels - 1);
  y0 &= ~static_cast<i32>(xenos::kResolveAlignmentPixels - 1);
  x1 = rex::RoundUpPow2(x1, static_cast<i32>(xenos::kResolveAlignmentPixels));
  y1 = rex::RoundUpPow2(y1, static_cast<i32>(xenos::kResolveAlignmentPixels));

  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  if (rb_surface_info.msaa_samples > xenos::MSAASamples::k4X) {
    REX_ASSERT_ALWAYS();
    REXGPU_FAIL(false,
                "{}x MSAA requested by the guest in a resolve, Xenos only supports up "
                "to 4x",
                static_cast<u32>(1) << static_cast<u32>(rb_surface_info.msaa_samples));
  }

  // The maximum surface pitch is assumed to be the largest resolvable size.
  i32 surface_pitch_aligned = static_cast<i32>(
      rb_surface_info.surface_pitch & ~static_cast<u32>(xenos::kResolveAlignmentPixels - 1));
  if (x1 > surface_pitch_aligned) {
    REXGPU_ERROR("Resolve region {} <= x < {} is outside the surface pitch {}", x0, x1,
                 surface_pitch_aligned);
    x0 = std::min(x0, surface_pitch_aligned);
    x1 = std::min(x1, surface_pitch_aligned);
  }
  REX_ASSERT(x1 - x0 <= static_cast<i32>(xenos::kMaxResolveSize));

  // The height must fit in the packed shader constant.
  if (y1 - y0 > static_cast<i32>(xenos::kMaxResolveSize)) {
    REXGPU_ERROR("Resolve region {} <= y < {} is taller than {}", y0, y1, xenos::kMaxResolveSize);
    y1 = y0 + static_cast<i32>(xenos::kMaxResolveSize);
  }

  REX_ASSERT(x0 < x1 && y0 < y1);
  if (x0 >= x1 || y0 >= y1) {
    REXGPU_FAIL(false, "Resolve region is empty");
  }

  info_out.coordinate_info.width_div_8 =
      static_cast<u32>(x1 - x0) >> xenos::kResolveAlignmentPixelsLog2;
  info_out.height_div_8 = static_cast<u32>(y1 - y0) >> xenos::kResolveAlignmentPixelsLog2;
  REX_ASSERT(draw_resolution_scale_x <= 7);
  REX_ASSERT(draw_resolution_scale_y <= 7);
  info_out.coordinate_info.draw_resolution_scale_x = draw_resolution_scale_x;
  info_out.coordinate_info.draw_resolution_scale_y = draw_resolution_scale_y;

  bool is_depth = rb_copy_control.copy_src_select >= xenos::kMaxColorRenderTargets;
  xenos::CopySampleSelect sample_select = SanitizeCopySampleSelect(
      rb_copy_control.copy_sample_select, rb_surface_info.msaa_samples, is_depth);
  if (rb_copy_control.copy_sample_select != sample_select) {
    REXGPU_WARN(
        "Incorrect resolve sample selected for {}-sample {} ({}), treating like "
        "{}",
        1 << static_cast<u32>(rb_surface_info.msaa_samples), is_depth ? "depth" : "color",
        static_cast<u32>(rb_copy_control.copy_sample_select), static_cast<u32>(sample_select));
  }
  info_out.copy_dest_coordinate_info.copy_sample_select = sample_select;
  auto rb_copy_dest_info = regs.Get<xenos::reg::RB_COPY_DEST_INFO>();
  xenos::TextureFormat dest_format;
  auto rb_depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
  if (is_depth) {
    dest_format = DepthRenderTargetToTextureFormat(rb_depth_info.depth_format);
  } else {
    dest_format = xenos::GetAliasBaseFormat(
        static_cast<xenos::TextureFormat>(rb_copy_dest_info.copy_dest_format));
  }

  u32 rb_copy_dest_base = regs[std::to_underlying(xenos::Register::RB_COPY_DEST_BASE)];
  u32 copy_dest_base_adjusted = rb_copy_dest_base;
  u32 copy_dest_extent_start, copy_dest_extent_end;
  auto rb_copy_dest_pitch = regs.Get<xenos::reg::RB_COPY_DEST_PITCH>();
  u32 copy_dest_pitch_aligned_div_32 =
      (rb_copy_dest_pitch.copy_dest_pitch + (xenos::kTextureTileWidthHeight - 1)) >>
      xenos::kTextureTileWidthHeightLog2;
  info_out.copy_dest_coordinate_info.pitch_aligned_div_32 = copy_dest_pitch_aligned_div_32;
  u32 copy_dest_height = GetResolveCopyDestSliceHeight(
      rb_copy_dest_info, rb_copy_dest_pitch,
      regs[std::to_underlying(xenos::Register::RB_COPY_SURFACE_SLICE)]);
  info_out.copy_dest_coordinate_info.height_aligned_div_32 =
      (copy_dest_height + (xenos::kTextureTileWidthHeight - 1)) >>
      xenos::kTextureTileWidthHeightLog2;
  const xenos::FormatInfo& dest_format_info = *xenos::FormatInfo::Get(dest_format);
  bool copy_compare_supported = false;
  if (copy_compare && !is_depth) {
    const auto source_format =
        regs.Get<xenos::reg::RB_COLOR_INFO>(
                xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[rb_copy_control.copy_src_select])
            .color_format;
    copy_compare_supported = dest_format == xenos::TextureFormat::k_DXT3A_AS_1_1_1_1 &&
                             !rb_copy_dest_info.copy_dest_array &&
                             (source_format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
                              source_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA);
  }
  if (copy_null) {
    copy_dest_extent_start = copy_dest_base_adjusted;
    copy_dest_extent_end = copy_dest_base_adjusted;
  } else if (copy_compare ? copy_compare_supported
                          : (is_depth || dest_format_info.type == xenos::FormatType::kResolvable)) {
    // The destination is addressed in blocks, of 4x4 pixels if comparing.
    const u32 dest_block_size_log2 = copy_compare ? 2 : 0;
    u32 bpp_log2 = rex::log2_floor(dest_format_info.GetBytesPerBlock());
    u32 dest_base_relative_x_mask =
        (UINT32_C(1) << xenos::GetTextureTiledXBaseGranularityLog2(
             static_cast<bool>(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    u32 dest_base_relative_y_mask =
        (UINT32_C(1) << xenos::GetTextureTiledYBaseGranularityLog2(
             static_cast<bool>(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    u32 dest_addr_base = rb_copy_dest_base;
    u32 dest_addr_x0 = static_cast<u32>(x0) >> dest_block_size_log2;
    u32 dest_addr_y0 = static_cast<u32>(y0) >> dest_block_size_log2;
    if (!rb_copy_dest_info.copy_dest_array) {
      u32 dest_macro_tile_bytes_log2 = 2 * xenos::kTextureTileWidthHeightLog2 + bpp_log2;
      u32 dest_macro_phase = (rb_copy_dest_base & (xenos::kTextureSubresourceAlignmentBytes - 1)) >>
                             dest_macro_tile_bytes_log2;
      dest_addr_base -= dest_macro_phase << dest_macro_tile_bytes_log2;
      dest_addr_x0 += dest_macro_phase << xenos::kTextureTileWidthHeightLog2;
    }
    u32 dest_addr_x1 = dest_addr_x0 + (static_cast<u32>(x1 - x0) >> dest_block_size_log2);
    u32 dest_addr_y1 = dest_addr_y0 + (static_cast<u32>(y1 - y0) >> dest_block_size_log2);
    copy_dest_base_adjusted = dest_addr_base;
    info_out.copy_dest_coordinate_info.offset_x_div_8 =
        ((dest_addr_x0 & dest_base_relative_x_mask) << dest_block_size_log2) >>
        xenos::kResolveAlignmentPixelsLog2;
    info_out.copy_dest_coordinate_info.offset_y_div_8 =
        ((dest_addr_y0 & dest_base_relative_y_mask) << dest_block_size_log2) >>
        xenos::kResolveAlignmentPixelsLog2;
    u32 dest_base_x = dest_addr_x0 & ~dest_base_relative_x_mask;
    u32 dest_base_y = dest_addr_y0 & ~dest_base_relative_y_mask;
    if (rb_copy_dest_info.copy_dest_array) {
      copy_dest_base_adjusted +=
          xenos::GetTiledOffset3D(static_cast<i32>(dest_base_x), static_cast<i32>(dest_base_y), 0,
                                  rb_copy_dest_pitch.copy_dest_pitch, copy_dest_height, bpp_log2);
      copy_dest_extent_start =
          dest_addr_base + xenos::GetTiledAddressLowerBound3D(
                               dest_addr_x0, dest_addr_y0, rb_copy_dest_info.copy_dest_layer,
                               rb_copy_dest_pitch.copy_dest_pitch, copy_dest_height, bpp_log2);
      copy_dest_extent_end =
          dest_addr_base + xenos::GetTiledAddressUpperBound3D(
                               dest_addr_x1, dest_addr_y1, rb_copy_dest_info.copy_dest_layer + 1,
                               rb_copy_dest_pitch.copy_dest_pitch, copy_dest_height, bpp_log2);
    } else {
      copy_dest_base_adjusted +=
          xenos::GetTiledOffset2D(static_cast<i32>(dest_base_x), static_cast<i32>(dest_base_y),
                                  rb_copy_dest_pitch.copy_dest_pitch, bpp_log2);
      copy_dest_extent_start = dest_addr_base + xenos::GetTiledAddressLowerBound2D(
                                                    dest_addr_x0, dest_addr_y0,
                                                    rb_copy_dest_pitch.copy_dest_pitch, bpp_log2);
      copy_dest_extent_end = dest_addr_base + xenos::GetTiledAddressUpperBound2D(
                                                  dest_addr_x1, dest_addr_y1,
                                                  rb_copy_dest_pitch.copy_dest_pitch, bpp_log2);
    }
  } else {
    if (copy_compare) {
      REXGPU_ERROR("Unsupported resolve comparing with a reference to format {}",
                   dest_format_info.name);
    } else {
      REXGPU_ERROR("Tried to resolve to format {}, which is not a ColorFormat",
                   dest_format_info.name);
    }
    copy_dest_extent_start = copy_dest_base_adjusted;
    copy_dest_extent_end = copy_dest_base_adjusted;
  }
  REX_ASSERT(copy_dest_extent_start >= copy_dest_base_adjusted);
  REX_ASSERT(copy_dest_extent_end >= copy_dest_base_adjusted);
  REX_ASSERT(copy_dest_extent_end >= copy_dest_extent_start);
  info_out.copy_dest_base = copy_dest_base_adjusted;
  info_out.copy_dest_extent_start = copy_dest_extent_start;
  info_out.copy_dest_extent_length = copy_dest_extent_end - copy_dest_extent_start;

  u32 sample_count_log2_x =
      static_cast<u32>(rb_surface_info.msaa_samples >= xenos::MSAASamples::k4X);
  u32 sample_count_log2_y =
      static_cast<u32>(rb_surface_info.msaa_samples >= xenos::MSAASamples::k2X);
  u32 x0_samples = static_cast<u32>(x0) << sample_count_log2_x;
  u32 y0_samples = static_cast<u32>(y0) << sample_count_log2_y;
  u32 base_offset_x_tiles = x0_samples / xenos::kEDRAMTileWidthSamples;
  u32 base_offset_y_tiles = y0_samples / xenos::kEDRAMTileHeightSamples;
  info_out.coordinate_info.edram_offset_x_div_8 =
      (x0_samples % xenos::kEDRAMTileWidthSamples) >> (sample_count_log2_x + 3);
  info_out.coordinate_info.edram_offset_y_div_8 =
      (y0_samples % xenos::kEDRAMTileHeightSamples) >> (sample_count_log2_y + 3);
  u32 surface_pitch_tiles = xenos::GetSurfacePitchTiles(rb_surface_info.surface_pitch,
                                                        rb_surface_info.msaa_samples, false);
  u32 edram_base_offset_tiles = base_offset_y_tiles * surface_pitch_tiles + base_offset_x_tiles;

  bool fill_half_pixel_offset =
      (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) &&
      !settings.cover_whole_guest_pixels.Get() &&
      settings.resolve_resolution_scale_fill_half_pixel_offset.Get() &&
      settings.half_pixel_offset.Get() &&
      regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero;
  i32 exp_bias = is_depth ? 0 : rb_copy_dest_info.copy_dest_exp_bias;
  ResolveEDRAMLayout depth_edram_info;
  depth_edram_info.packed = 0;
  if (is_depth || rb_copy_control.depth_clear_enable) {
    depth_edram_info.pitch_tiles = surface_pitch_tiles;
    depth_edram_info.msaa_samples = rb_surface_info.msaa_samples;
    depth_edram_info.is_depth = 1;
    depth_edram_info.base_tiles = rb_depth_info.depth_base + edram_base_offset_tiles;
    depth_edram_info.format = static_cast<u32>(rb_depth_info.depth_format);
    depth_edram_info.format_is_64bpp = 0;
    depth_edram_info.fill_half_pixel_offset = static_cast<u32>(fill_half_pixel_offset);
    info_out.depth_original_base = rb_depth_info.depth_base;
  } else {
    info_out.depth_original_base = 0;
  }
  info_out.depth_edram_info = depth_edram_info;
  ResolveEDRAMLayout color_edram_info;
  color_edram_info.packed = 0;
  if (!is_depth) {
    auto color_info = regs.Get<xenos::reg::RB_COLOR_INFO>(
        xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[rb_copy_control.copy_src_select]);
    u32 is_64bpp = static_cast<u32>(xenos::IsColorRenderTargetFormat64bpp(color_info.color_format));
    color_edram_info.pitch_tiles = surface_pitch_tiles << is_64bpp;
    color_edram_info.msaa_samples = rb_surface_info.msaa_samples;
    color_edram_info.is_depth = 0;
    color_edram_info.base_tiles = color_info.color_base + (edram_base_offset_tiles << is_64bpp);
    color_edram_info.format = static_cast<u32>(color_info.color_format);
    color_edram_info.format_is_64bpp = is_64bpp;
    color_edram_info.fill_half_pixel_offset = static_cast<u32>(fill_half_pixel_offset);
    if ((fixed_rg16_truncated_to_minus_1_to_1 &&
         color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16) ||
        (fixed_rgba16_truncated_to_minus_1_to_1 &&
         color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16)) {
      exp_bias = std::min(exp_bias + static_cast<i32>(5), static_cast<i32>(31));
    }
    info_out.color_original_base = color_info.color_base;
  } else {
    info_out.color_original_base = 0;
  }
  info_out.color_edram_info = color_edram_info;
  info_out.decode_pwl_gamma =
      !is_depth && settings.resolve_pwl_gamma_decode.Get() &&
      static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format) ==
          xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA;
  info_out.fixed16_s5_10 = settings.fixed16_render_target_s5_10.Get();
  info_out.integer_average = settings.resolve_integer_average.Get();

  info_out.copy_dest_info = rb_copy_dest_info;
  info_out.copy_dest_info.copy_dest_format = static_cast<xenos::ColorFormat>(dest_format);
  info_out.copy_dest_info.copy_dest_exp_bias = exp_bias;
  if (is_depth) {
    info_out.copy_dest_info.copy_dest_swap = false;
  }

  info_out.rb_copy_func = regs[std::to_underlying(xenos::Register::RB_COPY_FUNC)];
  info_out.rb_copy_ref = regs[std::to_underlying(xenos::Register::RB_COPY_REF)];
  info_out.rb_copy_mask = regs[std::to_underlying(xenos::Register::RB_COPY_MASK)];

  info_out.rb_depth_clear = regs[std::to_underlying(xenos::Register::RB_DEPTH_CLEAR)];
  info_out.rb_color_clear = regs[std::to_underlying(xenos::Register::RB_COLOR_CLEAR)];
  info_out.rb_color_clear_lo = regs[std::to_underlying(xenos::Register::RB_COLOR_CLEAR_LO)];

  REXGPU_TRACE(
      "Resolve {},{} <= x,y < {},{}, {} -> {} at 0x{:08X} (potentially "
      "modified memory range 0x{:08X} to 0x{:08X})",
      x0, y0, x1, y1,
      is_depth ? xenos::GetDepthRenderTargetFormatName(
                     static_cast<xenos::DepthRenderTargetFormat>(depth_edram_info.format))
               : xenos::GetColorRenderTargetFormatName(
                     static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format)),
      dest_format_info.name, rb_copy_dest_base, copy_dest_extent_start, copy_dest_extent_end);

  return true;
}

u32 ResolveRequest::GetCopyDestPixelSizeLog2() const {
  return rex::log2_floor(
      xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(copy_dest_info.copy_dest_format))
          ->GetBytesPerBlock());
}

bool ResolveRequest::IsCopyingBits() const {
  if (IsComparing()) {
    return false;
  }
  if (IsCopyingDepth()) {
    return true;
  }
  if (!xenos::IsSingleCopySampleSelected(copy_dest_coordinate_info.copy_sample_select)) {
    return false;
  }
  if (rb_copy_control.copy_command == xenos::CopyCommand::kRaw) {
    return GetCopyDestPixelSizeLog2() == (color_edram_info.format_is_64bpp ? 3 : 2);
  }
  // Decoding and encoding back a single gamma sample is a copy, but a linear destination is not.
  return !copy_dest_info.copy_dest_exp_bias &&
         xenos::IsColorResolveFormatBitwiseEquivalent(
             static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format),
             static_cast<xenos::ColorFormat>(copy_dest_info.copy_dest_format)) &&
         xenos::IsColorResolveNumberFormatBitwiseEquivalent(copy_dest_info.copy_dest_format,
                                                            copy_dest_info.copy_dest_number) &&
         (!decode_pwl_gamma || IsResolvePWLGammaDestination(copy_dest_info.copy_dest_format,
                                                            copy_dest_info.copy_dest_number));
}

ResolveCopyShaderIndex ResolveRequest::GetCopyShader(u32 draw_resolution_scale_x,
                                                     u32 draw_resolution_scale_y,
                                                     ResolveCopyShaderConstants& constants_out,
                                                     u32& group_count_x_out,
                                                     u32& group_count_y_out) const {
  ResolveCopyShaderIndex shader = ResolveCopyShaderIndex::kUnknown;
  bool is_depth = IsCopyingDepth();
  ResolveEDRAMLayout edram_info = is_depth ? depth_edram_info : color_edram_info;
  bool source_is_64bpp = !is_depth && color_edram_info.format_is_64bpp != 0;
  if (IsComparing()) {
    shader = ResolveCopyShaderIndex::kCompare;
  } else if (IsCopyingBits()) {
    if (edram_info.msaa_samples >= xenos::MSAASamples::k4X) {
      shader = source_is_64bpp ? ResolveCopyShaderIndex::kFast64bpp4xMSAA
                               : ResolveCopyShaderIndex::kFast32bpp4xMSAA;
    } else {
      shader = source_is_64bpp ? ResolveCopyShaderIndex::kFast64bpp1x2xMSAA
                               : ResolveCopyShaderIndex::kFast32bpp1x2xMSAA;
    }
  } else {
    const xenos::FormatInfo& dest_format_info =
        *xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(copy_dest_info.copy_dest_format));
    switch (dest_format_info.bits_per_pixel) {
      case 8:
        shader = ResolveCopyShaderIndex::kFull8bpp;
        break;
      case 16:
        shader = ResolveCopyShaderIndex::kFull16bpp;
        break;
      case 32:
        shader = ResolveCopyShaderIndex::kFull32bpp;
        break;
      case 64:
        shader = ResolveCopyShaderIndex::kFull64bpp;
        break;
      case 128:
        shader = ResolveCopyShaderIndex::kFull128bpp;
        break;
      default:
        REX_UNHANDLED_CASE(dest_format_info.bits_per_pixel);
    }
    edram_info.decode_pwl_gamma = static_cast<u32>(!is_depth && decode_pwl_gamma);
    edram_info.fixed16_s5_10 = static_cast<u32>(fixed16_s5_10);
  }

  constants_out.dest_relative.edram_info = edram_info;
  constants_out.dest_relative.coordinate_info = coordinate_info;
  constants_out.dest_relative.coordinate_info.average_integers =
      integer_average && !is_depth &&
      CanAverageResolveAsIntegers(
          static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format),
          color_edram_info.msaa_samples, copy_dest_coordinate_info.copy_sample_select,
          copy_dest_info);
  constants_out.dest_relative.dest_info = copy_dest_info;
  constants_out.dest_relative.dest_coordinate_info = copy_dest_coordinate_info;
  constants_out.dest_base = copy_dest_base;
  constants_out.compare_functions = rb_copy_func;
  constants_out.compare_references = rb_copy_ref;
  constants_out.compare_mask = rb_copy_mask;

  if (shader != ResolveCopyShaderIndex::kUnknown) {
    const bool scaled = !IsResolveCopyDestUnscaled(shader);
    u32 width = (coordinate_info.width_div_8 << xenos::kResolveAlignmentPixelsLog2) *
                (scaled ? draw_resolution_scale_x : 1);
    u32 height = (height_div_8 << xenos::kResolveAlignmentPixelsLog2) *
                 (scaled ? draw_resolution_scale_y : 1);
    const ResolveCopyShaderTraits& shader_info =
        kResolveCopyShaderInfo[static_cast<size_t>(shader)];
    group_count_x_out =
        (width + ((1 << shader_info.group_size_x_log2) - 1)) >> shader_info.group_size_x_log2;
    group_count_y_out =
        (height + ((1 << shader_info.group_size_y_log2) - 1)) >> shader_info.group_size_y_log2;
  } else {
    REXGPU_ERROR("No resolve copy compute shader for the provided configuration");
    REX_ASSERT_ALWAYS();
    group_count_x_out = 0;
    group_count_y_out = 0;
  }

  return shader;
}

void CopyFloatConstants(const xenos::RegisterFile& regs, xenos::ShaderType shader_type,
                        const u64 (&float_bitmap)[4], void* destination) {
  constexpr size_t kConstantSize = sizeof(f32) * 4;
  const u32 file_start = std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X);
  const u32 shader_start = shader_type == xenos::ShaderType::kVertex
                               ? file_start
                               : std::to_underlying(xenos::Register::SHADER_CONSTANT_256_X);
  u8* constants = static_cast<u8*>(destination);
  if (Shader::ConstantRegisterMap::HasOutOfRangeFloatConstant(float_bitmap)) {
    std::memcpy(constants, &regs[shader_start], kConstantSize * 256);
    std::memcpy(constants + kConstantSize * Shader::ConstantRegisterMap::kOutOfRangeFloatConstant,
                &regs[file_start], kConstantSize);
    return;
  }
  for (u32 i = 0; i < 4; ++i) {
    u64 remaining = float_bitmap[i];
    u32 index;
    while (rex::bit_scan_forward(remaining, &index)) {
      remaining &= remaining - 1;
      std::memcpy(constants, &regs[shader_start + (i << 8) + (index << 2)], kConstantSize);
      constants += kConstantSize;
    }
  }
}

}  // namespace rex::gpu::draw_state
