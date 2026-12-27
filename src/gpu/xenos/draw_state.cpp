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
#include <cmath>
#include <cstring>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/texture_border_color.h"
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include "xenos/physical_memory.h"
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

DepthStencilState GetDepthStencilState(xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                       bool primitive_polygonal) {
  DepthStencilState state{};
  state.depth_func = xenos::CompareFunction::kAlways;
  if (normalized_depth_control.z_enable) {
    state.depth_func = normalized_depth_control.zfunc;
    state.depth_write = normalized_depth_control.z_write_enable != 0;
  }
  if (!normalized_depth_control.stencil_enable) {
    return state;
  }
  state.stencil_enable = true;
  state.front = {normalized_depth_control.stencilfunc, normalized_depth_control.stencilfail,
                 normalized_depth_control.stencilzfail, normalized_depth_control.stencilzpass};
  state.back = state.front;
  if (primitive_polygonal && normalized_depth_control.backface_enable) {
    state.back = {normalized_depth_control.stencilfunc_bf, normalized_depth_control.stencilfail_bf,
                  normalized_depth_control.stencilzfail_bf,
                  normalized_depth_control.stencilzpass_bf};
  }
  return state;
}

StencilReferenceMasks GetStencilReferenceMasks(const xenos::RegisterFile& regs,
                                               bool primitive_polygonal,
                                               xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                               bool separate_back_face) {
  auto front = regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK);
  StencilReferenceMasks masks{front, front};
  if (!primitive_polygonal || !normalized_depth_control.backface_enable) {
    return masks;
  }
  auto back = regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK_BF);
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  if (pa_su_sc_mode_cntl.cull_front) {
    masks = {back, back};
  } else if (!pa_su_sc_mode_cntl.cull_back && separate_back_face) {
    masks.back = back;
  }
  return masks;
}

RasterizerState GetRasterizerState(const xenos::RegisterFile& regs, bool primitive_polygonal) {
  RasterizerState state{};
  state.front_polygon_type = xenos::PolygonType::kTriangles;
  state.back_polygon_type = xenos::PolygonType::kTriangles;
  if (!primitive_polygonal) {
    return state;
  }
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  state.cull_front = pa_su_sc_mode_cntl.cull_front != 0;
  state.cull_back = pa_su_sc_mode_cntl.cull_back != 0;
  state.front_face_clockwise = pa_su_sc_mode_cntl.face != 0;
  if (pa_su_sc_mode_cntl.poly_mode == xenos::PolygonModeEnable::kDualMode) {
    if (!state.cull_front) {
      state.front_polygon_type = pa_su_sc_mode_cntl.polymode_front_ptype;
    }
    if (!state.cull_back) {
      state.back_polygon_type = pa_su_sc_mode_cntl.polymode_back_ptype;
    }
  }
  return state;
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

void GetPreferredFacePolygonOffset(const xenos::RegisterFile& regs, bool primitive_polygonal,
                                   f32& scale_out, f32& offset_out) {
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
  scale_out = scale;
  offset_out = offset;
}

f32 GetFloat24ViewportPolygonOffset(const xenos::RegisterFile& regs, bool primitive_polygonal,
                                    xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                    bool pixel_shader_writes_depth) {
  if (pixel_shader_writes_depth || !normalized_depth_control.z_enable ||
      regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format !=
          xenos::DepthRenderTargetFormat::kD24FS8) {
    return 0.0f;
  }
  f32 scale, offset;
  GetPreferredFacePolygonOffset(regs, primitive_polygonal, scale, offset);
  return std::isfinite(offset) && offset > 0.0f ? offset : 0.0f;
}

D3D10DepthBias GetD3D10DepthBias(const xenos::RegisterFile& regs, bool primitive_polygonal,
                                 xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                 bool pixel_shader_writes_depth) {
  f32 scale, offset;
  GetPreferredFacePolygonOffset(regs, primitive_polygonal, scale, offset);
  if (GetFloat24ViewportPolygonOffset(regs, primitive_polygonal, normalized_depth_control,
                                      pixel_shader_writes_depth) != 0.0f) {
    offset = 0.0f;
  }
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
                         bool pixel_shader_writes_depth, HostViewport& viewport_info_out) {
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
  if (pa_su_sc_mode_cntl.vtx_window_offset_enable) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    offset_add_xy[0] += static_cast<f32>(pa_sc_window_offset.window_x_offset);
    offset_add_xy[1] += static_cast<f32>(pa_sc_window_offset.window_y_offset);
  }
  if (half_pixel_offset && pa_su_vtx_cntl.pix_center == xenos::PixelCenter::kD3DZero) {
    offset_add_xy[0] += 0.5f;
    offset_add_xy[1] += 0.5f;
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
      i32 axis_1_int = static_cast<i32>(std::floor(
          rex::clamp_float(offset_axis + scale_axis_abs, 0.0f, axis_max_unscaled_float)));
      i32 axis_0_int = static_cast<i32>(std::floor(rex::clamp_float(
          offset_axis - scale_axis_abs, static_cast<f32>(axis_1_int) - axis_max_unscaled_float,
          axis_max_unscaled_float)));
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
                     bool pixel_shader_writes_depth, HostViewport& viewport_info_out) {
  ComputeHostViewport(settings.half_pixel_offset.Get(), regs, draw_resolution_scale_x,
                      draw_resolution_scale_y, origin_bottom_left, x_max, y_max, allow_reverse_z,
                      normalized_depth_control, convert_z_to_float24, full_float24_in_0_to_1,
                      pixel_shader_writes_depth, viewport_info_out);
}

void OffsetFloat24ViewportDepth(f32 polygon_offset, bool convert_z_to_float24,
                                HostViewport& viewport) {
  if (polygon_offset == 0.0f) {
    return;
  }
  const bool past_1 = std::min(viewport.z_min, viewport.z_max) * 2.0f + polygon_offset >= 1.0f;
  for (f32* const z : {&viewport.z_min, &viewport.z_max}) {
    f32 guest_z = past_1 ? 1.0f : *z * 2.0f + polygon_offset;
    if (convert_z_to_float24) {
      guest_z = xenos::Float20e4To32(xenos::Float32To20e4(guest_z, true));
    }
    *z = guest_z * 0.5f;
  }
}

HostViewportKey MakeHostViewportKey(bool half_pixel_offset, const xenos::RegisterFile& regs,
                                    u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                                    bool origin_bottom_left, u32 x_max, u32 y_max,
                                    bool allow_reverse_z,
                                    xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                    bool convert_z_to_float24, bool full_float24_in_0_to_1,
                                    bool pixel_shader_writes_depth) {
  HostViewportKey key{};
  key.pa_cl_clip_cntl = regs[xenos::Register::PA_CL_CLIP_CNTL];
  key.pa_cl_vte_cntl = regs[xenos::Register::PA_CL_VTE_CNTL];
  key.pa_su_sc_mode_cntl = regs[xenos::Register::PA_SU_SC_MODE_CNTL];
  key.pa_su_vtx_cntl = regs[xenos::Register::PA_SU_VTX_CNTL];
  key.pa_sc_window_offset = regs[xenos::Register::PA_SC_WINDOW_OFFSET];
  std::memcpy(key.vport, &regs[xenos::Register::PA_CL_VPORT_XSCALE], sizeof(key.vport));
  key.depth_format = static_cast<u32>(regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format);
  key.draw_resolution_scale_x = draw_resolution_scale_x;
  key.draw_resolution_scale_y = draw_resolution_scale_y;
  key.x_max = x_max;
  key.y_max = y_max;
  key.flags = (half_pixel_offset ? HostViewportKey::kHalfPixelOffset : 0) |
              (origin_bottom_left ? HostViewportKey::kOriginBottomLeft : 0) |
              (allow_reverse_z ? HostViewportKey::kAllowReverseZ : 0) |
              (convert_z_to_float24 ? HostViewportKey::kConvertZToFloat24 : 0) |
              (full_float24_in_0_to_1 ? HostViewportKey::kFullFloat24In0To1 : 0) |
              (pixel_shader_writes_depth ? HostViewportKey::kPixelShaderWritesDepth : 0) |
              (normalized_depth_control.z_enable ? HostViewportKey::kZEnable : 0);
  return key;
}

bool HostViewportCache::Get(const XenosSettings& settings, const xenos::RegisterFile& regs,
                            u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                            bool origin_bottom_left, u32 x_max, u32 y_max, bool allow_reverse_z,
                            xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                            bool convert_z_to_float24, bool full_float24_in_0_to_1,
                            bool pixel_shader_writes_depth, HostViewport& viewport_out) {
  // One read, so a concurrent write of the setting can't pair a key with another viewport.
  const bool half_pixel_offset = settings.half_pixel_offset.Get();
  const HostViewportKey key = MakeHostViewportKey(
      half_pixel_offset, regs, draw_resolution_scale_x, draw_resolution_scale_y, origin_bottom_left,
      x_max, y_max, allow_reverse_z, normalized_depth_control, convert_z_to_float24,
      full_float24_in_0_to_1, pixel_shader_writes_depth);
  if (valid_ && key == key_) {
    viewport_out = viewport_;
    return false;
  }
  ComputeHostViewport(half_pixel_offset, regs, draw_resolution_scale_x, draw_resolution_scale_y,
                      origin_bottom_left, x_max, y_max, allow_reverse_z, normalized_depth_control,
                      convert_z_to_float24, full_float24_in_0_to_1, pixel_shader_writes_depth,
                      viewport_);
  key_ = key;
  valid_ = true;
  viewport_out = viewport_;
  return true;
}

void GetScissor(const xenos::RegisterFile& regs, Scissor& scissor_out,
                bool clamp_to_surface_pitch) {
  auto pa_sc_window_scissor_tl = regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_TL>();
  i32 tl_x = static_cast<i32>(pa_sc_window_scissor_tl.tl_x);
  i32 tl_y = static_cast<i32>(pa_sc_window_scissor_tl.tl_y);
  auto pa_sc_window_scissor_br = regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_BR>();
  i32 br_x = static_cast<i32>(pa_sc_window_scissor_br.br_x);
  i32 br_y = static_cast<i32>(pa_sc_window_scissor_br.br_y);
  if (!pa_sc_window_scissor_tl.window_offset_disable) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    tl_x += pa_sc_window_offset.window_x_offset;
    tl_y += pa_sc_window_offset.window_y_offset;
    br_x += pa_sc_window_offset.window_x_offset;
    br_y += pa_sc_window_offset.window_y_offset;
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
  scissor_out.offset[0] = static_cast<u32>(tl_x);
  scissor_out.offset[1] = static_cast<u32>(tl_y);
  scissor_out.extent[0] = static_cast<u32>(br_x - tl_x);
  scissor_out.extent[1] = static_cast<u32>(br_y - tl_y);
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

HostTessellationFactorRange GetHostTessellationFactorRange(const xenos::RegisterFile& regs) {
  HostTessellationFactorRange range;
  range.min = regs.Get<f32>(xenos::Register::VGT_HOS_MIN_TESS_LEVEL) + 1.0f;
  range.max = regs.Get<f32>(xenos::Register::VGT_HOS_MAX_TESS_LEVEL) + 1.0f;
  return range;
}

namespace {

/** What a draw needs for a render target with a 2 bit alpha. */
struct Alpha2BitTarget {
  /** The alpha of the source as the console has it is needed for a written component. */
  bool color = false;
  bool alpha = false;
  /** The alpha is written without blending. */
  bool alpha_stored = false;
  /** SRC_ALPHA and ONE_MINUS_SRC_ALPHA for the alpha. */
  bool alpha_lerp = false;
  /** No other operation or factor of the draw depends on the bits of the source alpha. */
  bool supported = false;
};

bool IsSourceAlphaPair(xenos::BlendFactor source, xenos::BlendFactor dest) {
  using enum xenos::BlendFactor;
  return (source == kSrcAlpha && (dest == kOneMinusSrcAlpha || dest == kZero || dest == kOne)) ||
         (source == kOne && dest == kOneMinusSrcAlpha);
}

Alpha2BitTarget GetAlpha2BitTarget(const xenos::RegisterFile& regs, u32 rt_index,
                                   u32 rt_write_mask) {
  using enum xenos::BlendFactor;
  const auto blend_control = regs.Get<xenos::reg::RB_BLENDCONTROL>(
      xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[rt_index]);
  Alpha2BitTarget target;
  bool color_supported = true;
  if (rt_write_mask & 0b0111) {
    const auto reads_source_alpha = [](xenos::BlendFactor factor) {
      return factor == kSrcAlpha || factor == kOneMinusSrcAlpha || factor == kSrcAlphaSaturate;
    };
    target.color = blend_control.color_comb_fcn == xenos::BlendOp::kAdd &&
                   IsSourceAlphaPair(blend_control.color_srcblend, blend_control.color_destblend);
    color_supported = target.color || (!IsBlendMinMax(blend_control.color_comb_fcn) &&
                                       !reads_source_alpha(blend_control.color_srcblend) &&
                                       !reads_source_alpha(blend_control.color_destblend));
  }
  bool alpha_supported = true;
  if (rt_write_mask & 0b1000) {
    const xenos::BlendFactor source = GetAlphaSlotFactor(blend_control.alpha_srcblend);
    const xenos::BlendFactor dest = GetAlphaSlotFactor(blend_control.alpha_destblend);
    const bool is_add = blend_control.alpha_comb_fcn == xenos::BlendOp::kAdd;
    target.alpha = is_add && IsSourceAlphaPair(source, dest);
    target.alpha_lerp = target.alpha && source == kSrcAlpha && dest == kOneMinusSrcAlpha;
    target.alpha_stored = is_add && source == kOne && dest == kZero;
    alpha_supported = target.alpha || target.alpha_stored ||
                      (is_add && dest == kOne && (source == kZero || source == kOne));
  }
  target.supported = color_supported && alpha_supported;
  return target;
}

}  // namespace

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
  bool alpha_2bit_supported = true;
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
    if (i < kInterlockSpecializedRenderTargets && IsAlpha2BitFormat(format)) {
      const Alpha2BitTarget target =
          GetAlpha2BitTarget(regs, i, (normalized_color_mask >> (4 * i)) & 0b1111);
      alpha_2bit_supported &= target.supported;
      specialization.alpha_2bit |=
          target.alpha || (IsAlphaCutFrom10Bit(format) ? target.alpha_stored : target.color);
    }
    if ((regs[xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] & kBlendControlFactorsOpsMask) !=
        kBlendControlNoBlend) {
      specialization.no_blend = false;
    }
  }
  specialization.alpha_2bit &= alpha_2bit_supported;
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

MinMaxSourceAlphaPremultiplyMasks GetMinMaxSourceAlphaPremultiplyMasks(
    const xenos::RegisterFile& regs, u32 normalized_color_mask, bool rg16_remapped,
    bool rgba16_remapped) {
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
      const bool fixed16_scaled =
          (format == xenos::ColorRenderTargetFormat::k_16_16 && rg16_remapped) ||
          (format == xenos::ColorRenderTargetFormat::k_16_16_16_16 && rgba16_remapped);
      masks.fixed16_scaled |= u32{fixed16_scaled} << i;
    }
  }
  return masks;
}

bool IsRT0DualSourceBlendNeeded(const xenos::RegisterFile& regs,
                                u32 pixel_shader_writes_color_targets, bool rg16_remapped,
                                bool rgba16_remapped) {
  if (pixel_shader_writes_color_targets != 0b1 ||
      !(GetNormalizedColorMask(regs, pixel_shader_writes_color_targets) & 0b1111)) {
    return false;
  }
  switch (regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[0])
              .color_format) {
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
  return (!IsBlendMinMax(blend_control.color_comb_fcn) &&
          (IsSourceBlendFactor(blend_control.color_srcblend) ||
           IsSourceBlendFactor(blend_control.color_destblend))) ||
         (!IsBlendMinMax(blend_control.alpha_comb_fcn) &&
          (IsSourceBlendFactor(blend_control.alpha_srcblend) ||
           IsSourceBlendFactor(blend_control.alpha_destblend)));
}

Alpha2BitOutputs GetAlpha2BitOutputs(const xenos::RegisterFile& regs,
                                     u32 pixel_shader_writes_color_targets,
                                     bool dual_source_supported) {
  const u32 color_mask = GetNormalizedColorMask(regs, pixel_shader_writes_color_targets);
  Alpha2BitOutputs outputs;
  bool is_cut_known = false;
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    const u32 rt_write_mask = (color_mask >> (4 * i)) & 0b1111;
    const xenos::ColorRenderTargetFormat format =
        regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i])
            .color_format;
    if (!rt_write_mask || !IsAlpha2BitFormat(format)) {
      continue;
    }
    const bool is_cut = IsAlphaCutFrom10Bit(format);
    // The shader has one conversion for every target.
    if (is_cut_known && is_cut != outputs.is_cut) {
      continue;
    }
    const Alpha2BitTarget target = GetAlpha2BitTarget(regs, i, rt_write_mask);
    bool is_alpha_2bit = false;
    RT0DualSource dual_source = RT0DualSource::kNone;
    if (dual_source_supported && pixel_shader_writes_color_targets == 0b1) {
      const auto blend_control =
          regs.Get<xenos::reg::RB_BLENDCONTROL>(xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]);
      // MIN, MAX and the saturate factor have no dual-source variant for the color.
      if (target.alpha_lerp && !IsBlendMinMax(blend_control.color_comb_fcn) &&
          blend_control.color_srcblend != xenos::BlendFactor::kSrcAlphaSaturate &&
          blend_control.color_destblend != xenos::BlendFactor::kSrcAlphaSaturate) {
        dual_source = RT0DualSource::kAlphaSquare;
      } else if (is_cut && target.supported) {
        if (target.alpha) {
          const xenos::BlendFactor dest = GetAlphaSlotFactor(blend_control.alpha_destblend);
          if (dest == xenos::BlendFactor::kZero) {
            dual_source = RT0DualSource::kAlphaSquare;
          } else if (dest == xenos::BlendFactor::kOneMinusSrcAlpha) {
            dual_source = RT0DualSource::kAlphaOne;
          }
        } else if (target.alpha_stored && target.color) {
          dual_source = RT0DualSource::kAlphaOne;
        }
      }
    }
    if (target.supported) {
      if (is_cut) {
        is_alpha_2bit = target.alpha_stored && !target.color;
      } else {
        is_alpha_2bit =
            dual_source == RT0DualSource::kNone ? target.color || target.alpha : target.color;
      }
    }
    if (!is_alpha_2bit && dual_source == RT0DualSource::kNone) {
      continue;
    }
    is_cut_known = true;
    outputs.is_cut = is_cut;
    outputs.targets |= u32{is_alpha_2bit} << i;
    outputs.rt0_dual_source = dual_source;
  }
  return outputs;
}

void AddMemExportRanges(const xenos::RegisterFile& regs, const Shader& shader,
                        std::vector<MemExportRange>& ranges_out) {
  if (!shader.GetMemExportEMWritten()) {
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
  if (all_streams_written) {
    return true;
  }
  if (shader.HasUnknownMemExportMultiplier()) {
    return false;
  }
  const u32 float_constants_first =
      std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) + 4 * float_constants_base;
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
    if (is_depth) {
      copy_sample_select = copy_sample_select == xenos::CopySampleSelect::k1 ||
                                   copy_sample_select == xenos::CopySampleSelect::k3
                               ? xenos::CopySampleSelect::k1
                               : xenos::CopySampleSelect::k0;
    } else if (copy_sample_select > xenos::CopySampleSelect::k1) {
      copy_sample_select = xenos::CopySampleSelect::k01;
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
        {"Resolve Copy Fast 32bpp 1x/2xMSAA", false, 4, 4, 6, 3},
        {"Resolve Copy Fast 32bpp 4xMSAA", false, 4, 4, 6, 3},
        {"Resolve Copy Fast 64bpp 1x/2xMSAA", false, 4, 4, 5, 3},
        {"Resolve Copy Fast 64bpp 4xMSAA", false, 3, 4, 5, 3},
        {"Resolve Copy Full 8bpp", true, 2, 3, 6, 3},
        {"Resolve Copy Full 16bpp", true, 2, 3, 5, 3},
        {"Resolve Copy Full 32bpp", true, 2, 4, 5, 3},
        {"Resolve Copy Full 64bpp", true, 2, 4, 5, 3},
        {"Resolve Copy Full 128bpp", true, 2, 4, 4, 3},
};

bool GetResolveInfo(const XenosSettings& settings, const xenos::RegisterFile& regs,
                    IPhysicalMemory& memory, u32 draw_resolution_scale_x,
                    u32 draw_resolution_scale_y, bool fixed_rg16_truncated_to_minus_1_to_1,
                    bool fixed_rgba16_truncated_to_minus_1_to_1, ResolveRequest& info_out) {
  info_out.coordinate_info.packed = 0;
  info_out.height_div_8 = 0;

  auto rb_copy_control = regs.Get<xenos::reg::RB_COPY_CONTROL>();
  info_out.rb_copy_control = rb_copy_control;

  if (rb_copy_control.copy_command != xenos::CopyCommand::kRaw &&
      rb_copy_control.copy_command != xenos::CopyCommand::kConvert) {
    REXGPU_ERROR(
        "Unsupported resolve copy command {}. Report the title to ReXGlue "
        "developers",
        static_cast<u32>(rb_copy_control.copy_command));
    REX_ASSERT_ALWAYS();
    return false;
  }

  xenos::VertexFetch fetch = regs.GetVertexFetch(0);
  if (fetch.size != 3 * 2) {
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
  info_out.copy_dest_coordinate_info.is_copy_command_convert =
      rb_copy_control.copy_command == xenos::CopyCommand::kConvert;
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
  info_out.copy_dest_coordinate_info.height_aligned_div_32 =
      (rb_copy_dest_pitch.copy_dest_height + (xenos::kTextureTileWidthHeight - 1)) >>
      xenos::kTextureTileWidthHeightLog2;
  const xenos::FormatInfo& dest_format_info = *xenos::FormatInfo::Get(dest_format);
  if (is_depth || dest_format_info.type == xenos::FormatType::kResolvable) {
    u32 bpp_log2 = rex::log2_floor(dest_format_info.bits_per_pixel >> 3);
    u32 dest_base_relative_x_mask =
        (UINT32_C(1) << xenos::GetTextureTiledXBaseGranularityLog2(
             static_cast<bool>(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    u32 dest_base_relative_y_mask =
        (UINT32_C(1) << xenos::GetTextureTiledYBaseGranularityLog2(
             static_cast<bool>(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    u32 dest_addr_base = rb_copy_dest_base;
    u32 dest_addr_x0 = static_cast<u32>(x0);
    u32 dest_addr_y0 = static_cast<u32>(y0);
    if (!rb_copy_dest_info.copy_dest_array) {
      u32 dest_macro_tile_bytes_log2 = 2 * xenos::kTextureTileWidthHeightLog2 + bpp_log2;
      u32 dest_macro_phase = (rb_copy_dest_base & (xenos::kTextureSubresourceAlignmentBytes - 1)) >>
                             dest_macro_tile_bytes_log2;
      dest_addr_base -= dest_macro_phase << dest_macro_tile_bytes_log2;
      dest_addr_x0 += dest_macro_phase << xenos::kTextureTileWidthHeightLog2;
    }
    u32 dest_addr_x1 = dest_addr_x0 + static_cast<u32>(x1 - x0);
    u32 dest_addr_y1 = dest_addr_y0 + static_cast<u32>(y1 - y0);
    copy_dest_base_adjusted = dest_addr_base;
    info_out.copy_dest_coordinate_info.offset_x_div_8 =
        (dest_addr_x0 & dest_base_relative_x_mask) >> xenos::kResolveAlignmentPixelsLog2;
    info_out.copy_dest_coordinate_info.offset_y_div_8 =
        (dest_addr_y0 & dest_base_relative_y_mask) >> xenos::kResolveAlignmentPixelsLog2;
    u32 dest_base_x = dest_addr_x0 & ~dest_base_relative_x_mask;
    u32 dest_base_y = dest_addr_y0 & ~dest_base_relative_y_mask;
    if (rb_copy_dest_info.copy_dest_array) {
      copy_dest_base_adjusted += xenos::GetTiledOffset3D(
          static_cast<i32>(dest_base_x), static_cast<i32>(dest_base_y), 0,
          rb_copy_dest_pitch.copy_dest_pitch, rb_copy_dest_pitch.copy_dest_height, bpp_log2);
      copy_dest_extent_start =
          dest_addr_base + xenos::GetTiledAddressLowerBound3D(
                               dest_addr_x0, dest_addr_y0, rb_copy_dest_info.copy_dest_layer,
                               rb_copy_dest_pitch.copy_dest_pitch,
                               rb_copy_dest_pitch.copy_dest_height, bpp_log2);
      copy_dest_extent_end =
          dest_addr_base + xenos::GetTiledAddressUpperBound3D(
                               dest_addr_x1, dest_addr_y1, rb_copy_dest_info.copy_dest_layer + 1,
                               rb_copy_dest_pitch.copy_dest_pitch,
                               rb_copy_dest_pitch.copy_dest_height, bpp_log2);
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
    REXGPU_ERROR("Tried to resolve to format {}, which is not a ColorFormat",
                 dest_format_info.name);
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

  info_out.copy_dest_info = rb_copy_dest_info;
  info_out.copy_dest_info.copy_dest_format = static_cast<xenos::ColorFormat>(dest_format);
  info_out.copy_dest_info.copy_dest_exp_bias = exp_bias;
  if (is_depth) {
    info_out.copy_dest_info.copy_dest_swap = false;
  }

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

ResolveCopyShaderIndex ResolveRequest::GetCopyShader(u32 draw_resolution_scale_x,
                                                     u32 draw_resolution_scale_y,
                                                     ResolveCopyShaderConstants& constants_out,
                                                     u32& group_count_x_out,
                                                     u32& group_count_y_out) const {
  ResolveCopyShaderIndex shader = ResolveCopyShaderIndex::kUnknown;
  bool is_depth = IsCopyingDepth();
  ResolveEDRAMLayout edram_info = is_depth ? depth_edram_info : color_edram_info;
  bool source_is_64bpp = !is_depth && color_edram_info.format_is_64bpp != 0;
  bool is_gamma_to_linear = static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format) ==
                                xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
                            copy_dest_coordinate_info.is_copy_command_convert;
  if (is_depth ||
      (!copy_dest_info.copy_dest_exp_bias && !is_gamma_to_linear &&
       xenos::IsSingleCopySampleSelected(copy_dest_coordinate_info.copy_sample_select) &&
       xenos::IsColorResolveFormatBitwiseEquivalent(
           static_cast<xenos::ColorRenderTargetFormat>(color_edram_info.format),
           static_cast<xenos::ColorFormat>(copy_dest_info.copy_dest_format)))) {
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
  }

  constants_out.dest_relative.edram_info = edram_info;
  constants_out.dest_relative.coordinate_info = coordinate_info;
  constants_out.dest_relative.dest_info = copy_dest_info;
  constants_out.dest_relative.dest_coordinate_info = copy_dest_coordinate_info;
  constants_out.dest_base = copy_dest_base;

  if (shader != ResolveCopyShaderIndex::kUnknown) {
    u32 width = (coordinate_info.width_div_8 << xenos::kResolveAlignmentPixelsLog2) *
                draw_resolution_scale_x;
    u32 height = (height_div_8 << xenos::kResolveAlignmentPixelsLog2) * draw_resolution_scale_y;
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

ResolveColorClearValue GetResolveColorClearValue(xenos::ColorRenderTargetFormat format,
                                                 u64 clear_value, ClearComponentType type) {
  ResolveColorClearValue value{};
  auto set_float = [&value](u32 index, f32 component) {
    value.bits[index] = std::bit_cast<u32>(component);
  };
  auto set_16 = [&](u32 component_count) {
    value.is_uint = type == ClearComponentType::kUint;
    for (u32 i = 0; i < component_count; ++i) {
      u16 component = static_cast<u16>(clear_value >> (i * 16));
      switch (type) {
        case ClearComponentType::kUint:
          value.bits[i] = component;
          break;
        case ClearComponentType::kFloat:
          set_float(i, xenos::HalfToFloat(component));
          break;
        case ClearComponentType::kSnorm:
          // Ignores the -32...32 vs. -1...1 setting, like color clears via depth aliasing.
          set_float(i, std::max(static_cast<f32>(static_cast<i16>(component)) * (1.0f / 32767.0f),
                                -1.0f));
          break;
      }
    }
  };
  auto set_32 = [&](u32 component_count) {
    value.is_uint = type == ClearComponentType::kUint;
    for (u32 i = 0; i < component_count; ++i) {
      value.bits[i] = static_cast<u32>(clear_value >> (i * 32));
    }
  };
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      for (u32 i = 0; i < 4; ++i) {
        set_float(i, static_cast<f32>((clear_value >> (i * 8)) & 0xFF) * (1.0f / 0xFF));
      }
      if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        // A host gamma target is stored as linear.
        for (u32 i = 0; i < 3; ++i) {
          set_float(i,
                    xenos::PWLGammaByteToRoundTripLinear(static_cast<u32>(clear_value >> (i * 8))));
        }
      }
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      for (u32 i = 0; i < 3; ++i) {
        set_float(i, static_cast<f32>((clear_value >> (i * 10)) & 0x3FF) * (1.0f / 0x3FF));
      }
      set_float(3, static_cast<f32>((clear_value >> 30) & 0x3) * (1.0f / 0x3));
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      for (u32 i = 0; i < 3; ++i) {
        set_float(i, xenos::Float7e3To32((clear_value >> (i * 10)) & 0x3FF));
      }
      set_float(3, static_cast<f32>((clear_value >> 30) & 0x3) * (1.0f / 0x3));
      break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      set_16(2);
      break;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      set_16(4);
      break;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      set_32(1);
      break;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      set_32(2);
      break;
  }
  return value;
}

ResolveDepthClearValue GetResolveDepthClearValue(xenos::DepthRenderTargetFormat format,
                                                 u64 clear_value) {
  ResolveDepthClearValue value{};
  u32 guest_depth = (static_cast<u32>(clear_value) >> 8) & 0xFFFFFF;
  switch (format) {
    case xenos::DepthRenderTargetFormat::kD24S8:
      value.depth = xenos::UNorm24To32(guest_depth);
      break;
    case xenos::DepthRenderTargetFormat::kD24FS8:
      // The multiplier remaps [0, 2) to [0, 1).
      value.depth = xenos::Float20e4To32(guest_depth) * 0.5f;
      break;
  }
  value.stencil = static_cast<u32>(clear_value) & 0xFF;
  return value;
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

namespace {

/** Bits of the flags both translators have, for the SystemConstants of one. */
template <typename SystemConstants>
struct SystemFlagBits;

template <>
struct SystemFlagBits<DXBCShaderTranslator::SystemConstants> {
  static constexpr u32 kXYDividedByW = DXBCShaderTranslator::kSysFlagXYDividedByW;
  static constexpr u32 kZDividedByW = DXBCShaderTranslator::kSysFlagZDividedByW;
  static constexpr u32 kWNotReciprocal = DXBCShaderTranslator::kSysFlagWNotReciprocal;
  static constexpr u32 kPrimitivePolygonal = DXBCShaderTranslator::kSysFlagPrimitivePolygonal;
  static constexpr u32 kPrimitiveLine = DXBCShaderTranslator::kSysFlagPrimitiveLine;
  static constexpr u32 kDepthFloat24 = DXBCShaderTranslator::kSysFlagDepthFloat24;
  static constexpr u32 kAlphaPassIfLessShift = DXBCShaderTranslator::kSysFlagAlphaPassIfLessShift;
  static constexpr u32 kConvertColor0ToGamma = DXBCShaderTranslator::kSysFlagConvertColor0ToGamma;
};

template <>
struct SystemFlagBits<SPIRVShaderTranslator::SystemConstants> {
  static constexpr u32 kXYDividedByW = SPIRVShaderTranslator::kSysFlagXYDividedByW;
  static constexpr u32 kZDividedByW = SPIRVShaderTranslator::kSysFlagZDividedByW;
  static constexpr u32 kWNotReciprocal = SPIRVShaderTranslator::kSysFlagWNotReciprocal;
  static constexpr u32 kPrimitivePolygonal = SPIRVShaderTranslator::kSysFlagPrimitivePolygonal;
  static constexpr u32 kPrimitiveLine = SPIRVShaderTranslator::kSysFlagPrimitiveLine;
  static constexpr u32 kDepthFloat24 = SPIRVShaderTranslator::kSysFlagDepthFloat24;
  static constexpr u32 kAlphaPassIfLessShift = SPIRVShaderTranslator::kSysFlagAlphaPassIfLessShift;
  static constexpr u32 kConvertColor0ToGamma = SPIRVShaderTranslator::kSysFlagConvertColor0ToGamma;
};

}  // namespace

template <typename SystemConstants>
SystemConstantResult UpdateSystemConstants(const xenos::RegisterFile& regs,
                                           const SystemConstantInputs& inputs,
                                           const TextureCache& textures,
                                           SystemConstants& constants) {
  using Flags = SystemFlagBits<SystemConstants>;
  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  auto rb_alpha_ref = regs.Get<f32>(xenos::Register::RB_ALPHA_REF);
  auto rb_colorcontrol = regs.Get<xenos::reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  u32 vgt_max_vtx_indx = regs.Get<xenos::reg::VGT_MAX_VTX_INDX>().max_indx;
  u32 vgt_min_vtx_indx = regs.Get<xenos::reg::VGT_MIN_VTX_INDX>().min_indx;

  const u32 draw_resolution_scale_x = textures.GetDrawResolutionScaleX();
  const u32 draw_resolution_scale_y = textures.GetDrawResolutionScaleY();

  // Fully overlapping render targets are not excluded, dynamic control flow may pick one of them.
  xenos::reg::RB_COLOR_INFO color_infos[xenos::kMaxColorRenderTargets];
  f32 rt_clamp[4][4];
  // Both UINT32_MAX when no component present in the render target is written.
  u32 rt_keep_masks[4][2];
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    auto color_info =
        regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i]);
    color_infos[i] = color_info;
    if (inputs.pixel_shader_interlock) {
      RenderTargetCache::GetPSIColorClampsAndKeepMasks(
          color_info.color_format, (inputs.normalized_color_mask >> (i * 4)) & 0b1111,
          rt_clamp[i][0], rt_clamp[i][1], rt_clamp[i][2], rt_clamp[i][3], rt_keep_masks[i][0],
          rt_keep_masks[i][1]);
    }
  }

  SystemConstantResult result{};
  // Depth and stencil are disabled if they alias a color render target.
  result.depth_stencil_enabled =
      inputs.normalized_depth_control.stencil_enable || inputs.normalized_depth_control.z_enable;
  if (inputs.pixel_shader_interlock && result.depth_stencil_enabled) {
    for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (rb_depth_info.depth_base == color_infos[i].color_base &&
          (rt_keep_masks[i][0] != UINT32_MAX || rt_keep_masks[i][1] != UINT32_MAX)) {
        result.depth_stencil_enabled = false;
        break;
      }
    }
  }

  bool dirty = false;

  // VTX_XY_FMT and VTX_Z_FMT mean pre divided by W0, VTX_W0_FMT means W0 is not 1/W0.
  u32 flags = 0;
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= Flags::kXYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= Flags::kZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= Flags::kWNotReciprocal;
  }
  if (inputs.primitive_polygonal) {
    flags |= Flags::kPrimitivePolygonal;
  }
  if (IsPrimitiveLine(regs)) {
    flags |= Flags::kPrimitiveLine;
  }
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= Flags::kDepthFloat24;
  }
  xenos::CompareFunction alpha_test_function = rb_colorcontrol.alpha_test_enable
                                                   ? rb_colorcontrol.alpha_func
                                                   : xenos::CompareFunction::kAlways;
  flags |= static_cast<u32>(alpha_test_function) << Flags::kAlphaPassIfLessShift;
  if (!inputs.gamma_render_target_as_unorm16) {
    // Gamma targets convert through Xenos PWL gamma logic in shaders, not host sRGB conversion.
    for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (color_infos[i].color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        flags |= Flags::kConvertColor0ToGamma << i;
      }
    }
  }
  result.flags = flags;

  // The tessellation factor range is offset by 1.0.
  draw_state::HostTessellationFactorRange tessellation_factor_range =
      draw_state::GetHostTessellationFactorRange(regs);
  dirty |= constants.tessellation_factor_range_min != tessellation_factor_range.min;
  constants.tessellation_factor_range_min = tessellation_factor_range.min;
  dirty |= constants.tessellation_factor_range_max != tessellation_factor_range.max;
  constants.tessellation_factor_range_max = tessellation_factor_range.max;

  // The line loop closing index is 0 when drawing other primitives or using an index buffer.
  dirty |= constants.line_loop_closing_index != inputs.line_loop_closing_index;
  constants.line_loop_closing_index = inputs.line_loop_closing_index;

  dirty |= constants.vertex_index_min != vgt_min_vtx_indx;
  dirty |= constants.vertex_index_max != vgt_max_vtx_indx;
  constants.vertex_index_min = vgt_min_vtx_indx;
  constants.vertex_index_max = vgt_max_vtx_indx;

  // The used user clip planes are tightly packed, the shader knows only the total count.
  if (!pa_cl_clip_cntl.clip_disable) {
    f32* user_clip_plane_write_ptr = constants.user_clip_planes[0];
    u32 user_clip_planes_remaining = pa_cl_clip_cntl.ucp_ena;
    u32 user_clip_plane_index;
    while (rex::bit_scan_forward(user_clip_planes_remaining, &user_clip_plane_index)) {
      user_clip_planes_remaining &= ~(UINT32_C(1) << user_clip_plane_index);
      const u32 user_clip_plane_reg =
          std::to_underlying(xenos::Register::PA_CL_UCP_0_X) + user_clip_plane_index * 4;
      const f32 user_clip_plane_regs[4] = {
          regs.Get<f32>(user_clip_plane_reg),
          regs.Get<f32>(user_clip_plane_reg + 1),
          regs.Get<f32>(user_clip_plane_reg + 2),
          regs.Get<f32>(user_clip_plane_reg + 3),
      };
      if (!AreBitsEqual(std::span<const f32>(user_clip_plane_write_ptr, 4), user_clip_plane_regs)) {
        dirty = true;
        std::ranges::copy(user_clip_plane_regs, user_clip_plane_write_ptr);
      }
      user_clip_plane_write_ptr += 4;
    }
  }

  for (u32 i = 0; i < 3; ++i) {
    dirty |= constants.ndc_scale[i] != inputs.viewport.ndc_scale[i];
    dirty |= constants.ndc_offset[i] != inputs.viewport.ndc_offset[i];
    constants.ndc_scale[i] = inputs.viewport.ndc_scale[i];
    constants.ndc_offset[i] = inputs.viewport.ndc_offset[i];
  }

  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
    auto pa_su_point_minmax = regs.Get<xenos::reg::PA_SU_POINT_MINMAX>();
    auto pa_su_point_size = regs.Get<xenos::reg::PA_SU_POINT_SIZE>();
    f32 point_vertex_diameter_min = static_cast<f32>(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
    f32 point_vertex_diameter_max = static_cast<f32>(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
    f32 point_constant_diameter_x = static_cast<f32>(pa_su_point_size.width) * (2.0f / 16.0f);
    f32 point_constant_diameter_y = static_cast<f32>(pa_su_point_size.height) * (2.0f / 16.0f);
    dirty |= constants.point_vertex_diameter_min != point_vertex_diameter_min;
    dirty |= constants.point_vertex_diameter_max != point_vertex_diameter_max;
    dirty |= constants.point_constant_diameter[0] != point_constant_diameter_x;
    dirty |= constants.point_constant_diameter[1] != point_constant_diameter_y;
    constants.point_vertex_diameter_min = point_vertex_diameter_min;
    constants.point_vertex_diameter_max = point_vertex_diameter_max;
    constants.point_constant_diameter[0] = point_constant_diameter_x;
    constants.point_constant_diameter[1] = point_constant_diameter_y;
    // 2 because 1 in NDC is half the viewport axis, 0.5 for the diameter to radius conversion.
    f32 point_screen_diameter_to_ndc_radius_x =
        (static_cast<f32>(draw_resolution_scale_x)) /
        static_cast<f32>(std::max(inputs.viewport.xy_extent[0], u32{1}));
    f32 point_screen_diameter_to_ndc_radius_y =
        (static_cast<f32>(draw_resolution_scale_y)) /
        static_cast<f32>(std::max(inputs.viewport.xy_extent[1], u32{1}));
    dirty |=
        constants.point_screen_diameter_to_ndc_radius[0] != point_screen_diameter_to_ndc_radius_x;
    dirty |=
        constants.point_screen_diameter_to_ndc_radius[1] != point_screen_diameter_to_ndc_radius_y;
    constants.point_screen_diameter_to_ndc_radius[0] = point_screen_diameter_to_ndc_radius_x;
    constants.point_screen_diameter_to_ndc_radius[1] = point_screen_diameter_to_ndc_radius_y;
  }

  u32 textures_resolution_scaled = 0;
  u32 textures_remaining = inputs.used_texture_mask;
  u32 texture_index;
  while (rex::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(static_cast<u32>(1) << texture_index);
    u32& texture_signs_uint = constants.texture_swizzled_signs[texture_index >> 2];
    u32 texture_signs_shift = (texture_index & 3) * 8;
    u8 texture_signs = textures.GetActiveTextureSwizzledSigns(texture_index);
    u32 texture_signs_shifted = static_cast<u32>(texture_signs) << texture_signs_shift;
    u32 texture_signs_mask = static_cast<u32>(0b11111111) << texture_signs_shift;
    dirty |= (texture_signs_uint & texture_signs_mask) != texture_signs_shifted;
    texture_signs_uint = (texture_signs_uint & ~texture_signs_mask) | texture_signs_shifted;
    u32 texture_conversion_bits = textures.GetActiveTextureConversionBits(texture_index);
    dirty |= constants.texture_conversion_bits[texture_index] != texture_conversion_bits;
    constants.texture_conversion_bits[texture_index] = texture_conversion_bits;
    textures_resolution_scaled |=
        static_cast<u32>(textures.IsActiveTextureResolutionScaled(texture_index)) << texture_index;
  }
  dirty |= constants.textures_resolution_scaled != textures_resolution_scaled;
  constants.textures_resolution_scaled = textures_resolution_scaled;

  dirty |= constants.alpha_test_reference != rb_alpha_ref;
  constants.alpha_test_reference = rb_alpha_ref;
  u32 alpha_to_mask =
      rb_colorcontrol.alpha_to_mask_enable ? (rb_colorcontrol.value >> 24) | (1 << 8) : 0;
  dirty |= constants.alpha_to_mask != alpha_to_mask;
  constants.alpha_to_mask = alpha_to_mask;

  u32 edram_tile_dwords_scaled = xenos::kEDRAMTileWidthSamples * xenos::kEDRAMTileHeightSamples *
                                 (draw_resolution_scale_x * draw_resolution_scale_y);

  if (inputs.pixel_shader_interlock) {
    u32 edram_32bpp_tile_pitch_dwords_scaled =
        ((rb_surface_info.surface_pitch *
          (rb_surface_info.msaa_samples >= xenos::MSAASamples::k4X ? 2 : 1)) +
         (xenos::kEDRAMTileWidthSamples - 1)) /
        xenos::kEDRAMTileWidthSamples * edram_tile_dwords_scaled;
    dirty |= constants.edram_32bpp_tile_pitch_dwords_scaled != edram_32bpp_tile_pitch_dwords_scaled;
    constants.edram_32bpp_tile_pitch_dwords_scaled = edram_32bpp_tile_pitch_dwords_scaled;
  }

  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    xenos::reg::RB_COLOR_INFO color_info = color_infos[i];
    // Exponent bias is in bits 20:25 of RB_COLOR_INFO.
    i32 color_exp_bias = color_info.color_exp_bias;
    if (!inputs.pixel_shader_interlock &&
        ((color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 &&
          !inputs.fixed_rg16_truncated) ||
         (color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16 &&
          !inputs.fixed_rgba16_truncated))) {
      // Remap from -32...32 to -1...1, losing blending correctness but keeping the range.
      color_exp_bias -= 5;
    }
    auto color_exp_bias_scale =
        std::bit_cast<f32>(static_cast<i32>(0x3F800000 + (color_exp_bias << 23)));
    dirty |= constants.color_exp_bias[i] != color_exp_bias_scale;
    constants.color_exp_bias[i] = color_exp_bias_scale;
    if (inputs.pixel_shader_interlock) {
      dirty |= constants.edram_rt_keep_mask[i][0] != rt_keep_masks[i][0];
      constants.edram_rt_keep_mask[i][0] = rt_keep_masks[i][0];
      dirty |= constants.edram_rt_keep_mask[i][1] != rt_keep_masks[i][1];
      constants.edram_rt_keep_mask[i][1] = rt_keep_masks[i][1];
      if (rt_keep_masks[i][0] != UINT32_MAX || rt_keep_masks[i][1] != UINT32_MAX) {
        u32 rt_base_dwords_scaled = color_info.color_base * edram_tile_dwords_scaled;
        dirty |= constants.edram_rt_base_dwords_scaled[i] != rt_base_dwords_scaled;
        constants.edram_rt_base_dwords_scaled[i] = rt_base_dwords_scaled;
        u32 format_flags = RenderTargetCache::AddPSIColorFormatFlags(color_info.color_format);
        dirty |= constants.edram_rt_format_flags[i] != format_flags;
        constants.edram_rt_format_flags[i] = format_flags;
        // Float comparisons would make NaNs always set the dirty flag.
        dirty |= !AreBitsEqual(constants.edram_rt_clamp[i], rt_clamp[i]);
        std::memcpy(constants.edram_rt_clamp[i], rt_clamp[i], 4 * sizeof(f32));
        u32 blend_factors_ops =
            GetInterlockBlendFactorsOps(regs[xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]]);
        dirty |= constants.edram_rt_blend_factors_ops[i] != blend_factors_ops;
        constants.edram_rt_blend_factors_ops[i] = blend_factors_ops;
      }
    }
  }

  if (inputs.pixel_shader_interlock) {
    u32 depth_base_dwords_scaled = rb_depth_info.depth_base * edram_tile_dwords_scaled;
    dirty |= constants.edram_depth_base_dwords_scaled != depth_base_dwords_scaled;
    constants.edram_depth_base_dwords_scaled = depth_base_dwords_scaled;

    // Non polygons use the front offset (POLY_OFFSET_PARA_ENABLED), polygons use front and back.
    f32 poly_offset_front_scale = 0.0f, poly_offset_front_offset = 0.0f;
    f32 poly_offset_back_scale = 0.0f, poly_offset_back_offset = 0.0f;
    if (inputs.primitive_polygonal) {
      if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
        poly_offset_front_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
      }
      if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
        poly_offset_back_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_SCALE);
        poly_offset_back_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_OFFSET);
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
        poly_offset_front_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
        poly_offset_back_scale = poly_offset_front_scale;
        poly_offset_back_offset = poly_offset_front_offset;
      }
    }
    // Non square scaling takes the max to revert the worst case, as less bias means Z fighting.
    f32 poly_offset_scale_factor =
        xenos::kPolygonOffsetScaleSubpixelUnit *
        static_cast<f32>(std::max(draw_resolution_scale_x, draw_resolution_scale_y));
    poly_offset_front_scale *= poly_offset_scale_factor;
    poly_offset_back_scale *= poly_offset_scale_factor;
    dirty |= constants.edram_poly_offset_front_scale != poly_offset_front_scale;
    constants.edram_poly_offset_front_scale = poly_offset_front_scale;
    dirty |= constants.edram_poly_offset_front_offset != poly_offset_front_offset;
    constants.edram_poly_offset_front_offset = poly_offset_front_offset;
    dirty |= constants.edram_poly_offset_back_scale != poly_offset_back_scale;
    constants.edram_poly_offset_back_scale = poly_offset_back_scale;
    dirty |= constants.edram_poly_offset_back_offset != poly_offset_back_offset;
    constants.edram_poly_offset_back_offset = poly_offset_back_offset;

    dirty |= constants.edram_blend_constant[0] != regs.Get<f32>(xenos::Register::RB_BLEND_RED);
    constants.edram_blend_constant[0] = regs.Get<f32>(xenos::Register::RB_BLEND_RED);
    dirty |= constants.edram_blend_constant[1] != regs.Get<f32>(xenos::Register::RB_BLEND_GREEN);
    constants.edram_blend_constant[1] = regs.Get<f32>(xenos::Register::RB_BLEND_GREEN);
    dirty |= constants.edram_blend_constant[2] != regs.Get<f32>(xenos::Register::RB_BLEND_BLUE);
    constants.edram_blend_constant[2] = regs.Get<f32>(xenos::Register::RB_BLEND_BLUE);
    dirty |= constants.edram_blend_constant[3] != regs.Get<f32>(xenos::Register::RB_BLEND_ALPHA);
    constants.edram_blend_constant[3] = regs.Get<f32>(xenos::Register::RB_BLEND_ALPHA);
  }

  // Only the entries that the shader can read are set.
  u32 layer_border_textures_remaining = inputs.stacked_fetch_texture_mask;
  u32 layer_border_texture_index;
  while (rex::bit_scan_forward(layer_border_textures_remaining, &layer_border_texture_index)) {
    layer_border_textures_remaining &= ~(UINT32_C(1) << layer_border_texture_index);
    if (!CanTextureLayerTakeBorder(regs.GetTextureFetch(layer_border_texture_index).clamp_z)) {
      continue;
    }
    result.layer_borders_used = true;
    std::array<f32, 4> color =
        textures.GetActiveTextureLayerBorderColor(layer_border_texture_index);
    // The shader swizzles the sampled value without image view format swizzle.
    if (inputs.swizzle_layer_borders_to_host) {
      color = GetTextureLayerBorderHostChannels(
          color, textures.GetActiveTextureHostSwizzle(layer_border_texture_index));
    }
    f32* constant = constants.texture_layer_border_colors[layer_border_texture_index];
    dirty |= !std::ranges::equal(color, std::span(constant, color.size()));
    std::ranges::copy(color, constant);
  }
  // The uploaded constants of an earlier draw can end before the array.
  dirty |= result.layer_borders_used && !inputs.layer_borders_uploaded;

  result.dirty = dirty;
  return result;
}

template SystemConstantResult UpdateSystemConstants(
    const xenos::RegisterFile& regs, const SystemConstantInputs& inputs,
    const TextureCache& textures, DXBCShaderTranslator::SystemConstants& constants);
template SystemConstantResult UpdateSystemConstants(
    const xenos::RegisterFile& regs, const SystemConstantInputs& inputs,
    const TextureCache& textures, SPIRVShaderTranslator::SystemConstants& constants);

}  // namespace rex::gpu::draw_state
