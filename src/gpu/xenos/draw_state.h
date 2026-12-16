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

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>
#include <rex/assert.h>
#include "gpu/xenos/xenos_export.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/memory.h>
#include <rex/guest.h>

namespace rex::gpu {
struct VertexIndexRange;
}  // namespace rex::gpu

namespace rex::gpu::draw_state {

/**
 * Reports whether the primitive type is a line.
 *
 * For patch types the major mode is always explicit, so the output path alone decides.
 */
constexpr bool IsPrimitiveLine(bool vgt_output_path_is_tessellation_enable,
                               xenos::PrimitiveType type) {
  if (vgt_output_path_is_tessellation_enable && type == xenos::PrimitiveType::kLinePatch) {
    return true;
  }
  switch (type) {
    case xenos::PrimitiveType::kLineList:
    case xenos::PrimitiveType::kLineStrip:
    case xenos::PrimitiveType::kLineLoop:
    case xenos::PrimitiveType::k2DLineStrip:
      return true;
    default:
      break;
  }
  return false;
}

inline bool IsPrimitiveLine(const xenos::RegisterFile& regs) {
  return IsPrimitiveLine(regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                             xenos::VGTOutputPath::kTessellationEnable,
                         regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type);
}

/** Reports whether the primitive type is polygonal. */
constexpr bool IsPrimitivePolygonal(bool vgt_output_path_is_tessellation_enable,
                                    xenos::PrimitiveType type) {
  if (vgt_output_path_is_tessellation_enable &&
      (type == xenos::PrimitiveType::kTrianglePatch || type == xenos::PrimitiveType::kQuadPatch)) {
    return true;
  }
  switch (type) {
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kTriangleStrip:
    case xenos::PrimitiveType::kTriangleWithWFlags:
    case xenos::PrimitiveType::kQuadList:
    case xenos::PrimitiveType::kQuadStrip:
    case xenos::PrimitiveType::kPolygon:
      return true;
    default:
      break;
  }
  return false;
}

inline bool IsPrimitivePolygonal(const xenos::RegisterFile& regs) {
  return IsPrimitivePolygonal(regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                                  xenos::VGTOutputPath::kTessellationEnable,
                              regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type);
}

/**
 * Reports whether the host rasterizes the draw as filled triangles, as per-vertex barycentric
 * interpolation needs: no lines or points, and no line or point polygon mode on an unculled face,
 * which the host applies only with fillModeNonSolid. Rectangle lists are host triangles.
 */
inline bool IsRasterizedAsFilledTriangles(const xenos::RegisterFile& regs, bool fill_mode_non_solid,
                                          bool tessellation_wireframe) {
  const bool tessellation = regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                            xenos::VGTOutputPath::kTessellationEnable;
  const xenos::PrimitiveType type = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type;
  if (IsPrimitiveLine(tessellation, type) || type == xenos::PrimitiveType::kPointList) {
    return false;
  }
  // Tessellated draws are polygonal, as in the pipeline description.
  if (!tessellation && !IsPrimitivePolygonal(false, type)) {
    return true;
  }
  if (!fill_mode_non_solid) {
    return true;
  }
  if (tessellation && tessellation_wireframe) {
    return false;
  }
  const auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  if (pa_su_sc_mode_cntl.poly_mode != xenos::PolygonModeEnable::kDualMode) {
    return true;
  }
  return (pa_su_sc_mode_cntl.cull_front ||
          pa_su_sc_mode_cntl.polymode_front_ptype >= xenos::PolygonType::kTriangles) &&
         (pa_su_sc_mode_cntl.cull_back ||
          pa_su_sc_mode_cntl.polymode_back_ptype >= xenos::PolygonType::kTriangles);
}

/**
 * Returns the vertices of a quad list's quad in the order of a triangle strip that splits it like
 * the GPU, with the vertex that gives the flat color in both triangles: (v0, v1, v2) and
 * (v0, v2, v3), or (v0, v1, v3) and (v1, v2, v3) with PA_SU_SC_MODE_CNTL::provoking_vtx_last.
 */
constexpr std::array<u32, 4> GetQuadStripOrder(bool provoking_vertex_last) {
  return provoking_vertex_last ? std::array<u32, 4>{0, 1, 3, 2} : std::array<u32, 4>{1, 2, 0, 3};
}

/** Host side of GetFlatInterpolatorCopies. */
struct FlatInterpolationHost {
  /** Interpolator locations of the stage before the rasterizer and of the pixel shader. */
  u32 max_output_locations = 0;
  u32 max_input_locations = 0;
};

/**
 * Returns the interpolators of interpolator_mask with a clear SQ_INTERPOLATOR_CNTL::param_shade
 * bit, which the pixel shader takes from Flat copies after the other interpolators, or 0 when the
 * draw keeps them interpolated: for points, whose host vertices share the interpolators, and when
 * the copies do not fit in the host locations.
 */
inline u32 GetFlatInterpolatorCopies(const xenos::RegisterFile& regs, u32 interpolator_mask,
                                     const FlatInterpolationHost& host) {
  const u32 flat = interpolator_mask &
                   ~static_cast<u32>(regs.Get<xenos::reg::SQ_INTERPOLATOR_CNTL>().param_shade);
  if (!flat ||
      regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList) {
    return 0;
  }
  const u32 locations = 2 * static_cast<u32>(std::popcount(interpolator_mask));
  if (locations > host.max_output_locations || locations > host.max_input_locations) {
    return 0;
  }
  return flat;
}

/**
 * Whether flat interpolators are taken from the last vertex of each host primitive, for
 * PA_SU_SC_MODE_CNTL::provoking_vtx_last, rather than from the first. Triangle fans, polygons and
 * quad strips are converted with that vertex first.
 *
 * @param geometry_shader A built-in geometry shader takes them.
 * @param host_provoking_vertex_last Whether the host can take them without one.
 */
inline bool IsHostProvokingVertexLast(const xenos::RegisterFile& regs, bool interpolators_flat,
                                      bool geometry_shader, bool host_provoking_vertex_last) {
  if (!regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().provoking_vtx_last) {
    return false;
  }
  const xenos::PrimitiveType type = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type;
  if (type == xenos::PrimitiveType::kQuadList) {
    // Also for the split of the quads.
    return geometry_shader;
  }
  if (!interpolators_flat || !(geometry_shader || host_provoking_vertex_last)) {
    return false;
  }
  switch (type) {
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kPolygon:
    case xenos::PrimitiveType::kQuadStrip:
      return false;
    case xenos::PrimitiveType::kRectangleList:
      return geometry_shader;
    default:
      return true;
  }
}

/**
 * Whether the vertex shader writes the serial number of SQ_PROGRAM_CNTL::gen_index_vtx to r2.x.
 * Domain shaders have no vertex index and keep r2.x at 0.
 */
inline bool IsVertexGenIndexWritten(const xenos::RegisterFile& regs, bool enabled,
                                    Shader::HostVertexShaderType host_vertex_shader_type) {
  return enabled && regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().gen_index_vtx &&
         !Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type);
}

/**
 * Whether the vertex shader divides its position by |W| for PA_SU_SC_MODE_CNTL::persp_corr_dis,
 * which only changes draws with interpolators.
 */
inline bool IsPerspectiveCorrectionDisabled(const xenos::RegisterFile& regs, bool enabled,
                                            u32 interpolator_mask) {
  return enabled && interpolator_mask && regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().persp_corr_dis;
}

/**
 * Whether a draw into a multisampled render target clears PA_SU_SC_MODE_CNTL::msaa_enable, which
 * takes every sample at the pixel center.
 */
inline bool AreSamplesAtPixelCenter(const xenos::RegisterFile& regs,
                                    xenos::MSAASamples msaa_samples) {
  return msaa_samples != xenos::MSAASamples::k1X &&
         !regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().msaa_enable;
}

/** Host clip and cull distances are limited to 8 in total. */
inline constexpr u32 kMaxHostClipAndCullDistances = 8;

/** Host features GetDrawClipping may use. */
struct DrawClippingHost {
  /** Clamping the depth instead of clipping at the near and far planes. */
  bool depth_clamp = false;
  /** Clip distances, which clip the raw position together with depth_clamp. */
  bool clip_distances = false;
  bool cull_distances = false;
};

/**
 * How a draw is clipped. Without the guard band setting, X and Y are clipped at the viewport, and
 * clip_disable alone turns clipping off.
 */
struct DrawClipping {
  /** The guest clips and culls: clip_disable is clear, and with the guard band, no rectangle list.
   */
  bool primitives_clipped = false;
  /** The host clamps the depth to 0...1 after the viewport transform instead of clipping. */
  bool depth_clamped = false;
  /** The host viewport doesn't clip X and Y. */
  bool xy_unclipped = false;
  /** The host viewport clips X and Y at the guard band instead of at the viewport. */
  bool guard_band_viewport = false;
  /** The near and far planes are clipped with 2 clip distances from the raw position. */
  bool z_clip_distances = false;
  /** With z_clip_distances, the near plane is at Z = -W rather than at Z = 0. */
  bool z_clip_near_at_minus_w = false;
  /** X and Y are clipped at the guard band with 4 clip distances from the raw position. */
  bool guard_band_clip_distances = false;
  /** Primitives wholly past the discard band are culled with 4 raw position cull distances. */
  bool discard_band_cull_distances = false;

  bool operator==(const DrawClipping&) const = default;
};

/**
 * Returns how the draw is clipped.
 *
 * With the guard band, X and Y are clipped at PA_CL_GB_HORZ/VERT_CLIP_ADJ times W rather than at
 * the viewport, primitives wholly past PA_CL_GB_HORZ/VERT_DISC_ADJ times W are culled, Z is clipped
 * before PA_CL_VTE_CNTL converts the position, and rectangle lists are not clipped, with their
 * depth clamped. The raw position needs clip distances, which come after the user clip planes and
 * one vertex kill cull distance in the 8 host clip and cull distances. Point lists that compute the
 * user clip planes per sprite corner skip the raw distances of an axis whose viewport scale is 0,
 * since the corners divide by the host NDC scale.
 *
 * @param guard_band The value of the guard_band setting.
 * @param discard_band False to skip the discard band, which only shaders need.
 */
REX_GPU_XENOS_API DrawClipping GetDrawClipping(const xenos::RegisterFile& regs, bool guard_band,
                                               const DrawClippingHost& host,
                                               bool discard_band = true);

/** Reports whether any samples to rasterize can be generated with the current state. */
REX_GPU_XENOS_API bool IsRasterizationPotentiallyDone(const xenos::RegisterFile& regs,
                                                      bool primitive_polygonal);

/** Reports whether the depth test fails every sample and nothing else can write. */
REX_GPU_XENOS_API bool IsDepthTestNeverPassing(const xenos::RegisterFile& regs);

/**
 * Reports whether the draw rasterizes into the EDRAM render targets.
 *
 * A memexporting pixel shader still runs when the depth test never passes, as early depth testing
 * is off for it.
 */
REX_GPU_XENOS_API bool IsRasterizationDone(const xenos::RegisterFile& regs,
                                           bool primitive_polygonal, bool pixel_shader_memexports);

/** Direct3D 10.1 standard 2x sample positions in 1/16th of a pixel, also used by Vulkan. */
REX_GPU_XENOS_API extern const i8 kD3D10StandardSamplePositions2x[2][2];
/** Direct3D 10.1 standard 4x sample positions in 1/16th of a pixel, also used by Vulkan. */
REX_GPU_XENOS_API extern const i8 kD3D10StandardSamplePositions4x[4][2];

/**
 * Xenos 2x and 4x sample positions in 1/16th of a pixel from the center, by guest sample, which at
 * 4x has the vertical EDRAM sample in bit 0 and the horizontal one in bit 1. Coverage of triangles
 * on the console matches these exactly.
 *
 * Titles using predicated tiling add (-0.25, 0.25) at 2x or (-0.125, -0.125) at 4x to the viewport
 * offset so sample 0 sees what the pixel center does without MSAA.
 */
inline constexpr i8 kXenosSamplePositions2x[2][2] = {{-4, 4}, {4, -4}};
inline constexpr i8 kXenosSamplePositions4x[4][2] = {{-2, -2}, {2, 2}, {-6, 6}, {6, -6}};

/**
 * Writes the Xenos position of each host render target sample in 1/16th of a pixel.
 *
 * Follows the host sample mapping of render target loads and stores: 4x swaps samples 1 and 2,
 * native 2x swaps the two samples, and 2x as 4x uses host samples 0 and 3, with the unused 1 and 2
 * repeating guest samples 1 and 0.
 *
 * @return The host sample count, 0 without MSAA.
 */
constexpr u32 GetHostRenderTargetXenosSamplePositions(xenos::MSAASamples msaa_samples,
                                                      bool native_2x_msaa,
                                                      i8 (&positions_out)[4][2]) {
  switch (msaa_samples) {
    case xenos::MSAASamples::k4X:
      for (u32 i = 0; i < 4; ++i) {
        const u32 guest_sample = ((i & 1) << 1) | (i >> 1);
        positions_out[i][0] = kXenosSamplePositions4x[guest_sample][0];
        positions_out[i][1] = kXenosSamplePositions4x[guest_sample][1];
      }
      return 4;
    case xenos::MSAASamples::k2X: {
      const u32 host_sample_count = native_2x_msaa ? 2 : 4;
      for (u32 i = 0; i < host_sample_count; ++i) {
        const u32 guest_sample = native_2x_msaa ? (i ^ 1) : (i & 1);
        positions_out[i][0] = kXenosSamplePositions2x[guest_sample][0];
        positions_out[i][1] = kXenosSamplePositions2x[guest_sample][1];
      }
      return host_sample_count;
    }
    default:
      return 0;
  }
}

/**
 * Returns the position of a guest sample with 2x or 4x MSAA on the interlock path, in 1/16th of a
 * pixel from the center.
 *
 * @param native_2x_msaa False when 2x uses the host samples 0 and 3 of 4x.
 */
inline const i8 (&GetInterlockSamplePosition(bool xenos_positions, bool is_4x, bool native_2x_msaa,
                                             u32 guest_sample))[2] {
  if (xenos_positions) {
    return is_4x ? kXenosSamplePositions4x[guest_sample] : kXenosSamplePositions2x[guest_sample];
  }
  if (is_4x) {
    return kD3D10StandardSamplePositions4x[((guest_sample & 1) << 1) | (guest_sample >> 1)];
  }
  return native_2x_msaa ? kD3D10StandardSamplePositions2x[guest_sample ^ 1]
                        : kD3D10StandardSamplePositions4x[size_t{guest_sample} * 3];
}

/**
 * Returns the change to a viewport offset, in guest pixels, that keeps a sub-pixel shift onto a
 * Xenos sample in host pixels with resolution scaling, as host sample positions do not scale.
 *
 * Only an offset whose fraction from the pixel center is exactly a sample position is changed, and
 * only along the axes being scaled.
 *
 * @param msaa_samples Sample count whose positions the host rasterizes at, 1x for none.
 * @param offset_xy Guest viewport offset in pixels, with the window and half pixel offsets.
 * @param correction_out Receives the value to add to the offset.
 */
inline void GetXenosSampleViewportOffsetCorrection(xenos::MSAASamples msaa_samples,
                                                   u32 draw_resolution_scale_x,
                                                   u32 draw_resolution_scale_y,
                                                   const f32 (&offset_xy)[2],
                                                   f32 (&correction_out)[2]) {
  correction_out[0] = 0.0f;
  correction_out[1] = 0.0f;
  if (msaa_samples == xenos::MSAASamples::k1X ||
      (draw_resolution_scale_x <= 1 && draw_resolution_scale_y <= 1)) {
    return;
  }
  f32 fraction_xy[2];
  for (u32 i = 0; i < 2; ++i) {
    fraction_xy[i] = offset_xy[i] - std::floor(offset_xy[i]) - 0.5f;
  }
  const bool is_4x = msaa_samples >= xenos::MSAASamples::k4X;
  const u32 sample_count = is_4x ? 4 : 2;
  for (u32 i = 0; i < sample_count; ++i) {
    const i8* position = is_4x ? kXenosSamplePositions4x[i] : kXenosSamplePositions2x[i];
    if (fraction_xy[0] != static_cast<f32>(position[0]) * (1.0f / 16.0f) ||
        fraction_xy[1] != static_cast<f32>(position[1]) * (1.0f / 16.0f)) {
      continue;
    }
    for (u32 j = 0; j < 2; ++j) {
      const u32 scale = j ? draw_resolution_scale_y : draw_resolution_scale_x;
      correction_out[j] = -fraction_xy[j] * static_cast<f32>(scale - 1) / static_cast<f32>(scale);
    }
    return;
  }
}

REX_GPU_XENOS_API xenos::reg::RB_DEPTHCONTROL GetNormalizedDepthControl(
    const xenos::RegisterFile& regs);

/**
 * Factor converting the guest absolute polygon offset to the host relative constant factor for
 * unorm24, including unorm24 emulated as host float32.
 */
constexpr f32 kD3D10PolygonOffsetFactorUnorm24 = static_cast<f32>((UINT32_C(1) << 24) - 1);

/**
 * Factor converting the guest absolute polygon offset to the host relative constant factor for
 * a host floating point depth buffer.
 */
constexpr f32 kD3D10PolygonOffsetFactorFloat24 = static_cast<f32>(UINT32_C(1) << (21 + 3));

/**
 * Returns the factor converting the guest absolute polygon offset to the host constant factor.
 *
 * The float24 factor assumes the float32 bias unit of [0.5, 1), which shrinks at lower depths, and
 * there the [0, 0.5] host range for guest [0, 1] lowers the exponent by itself. With a constant
 * 2^-24 unit (VK_EXT_depth_bias_control force UNORM, exact), that halving must be applied here.
 *
 * @param constant_unit True when the host bias unit is 2^-24 at every depth.
 * @param full_float24_in_0_to_1 True when host depth stores guest float24 [0, 1] as [0, 0.5].
 */
constexpr f32 GetD3D10PolygonOffsetFactor(xenos::DepthRenderTargetFormat depth_format,
                                          bool constant_unit, bool full_float24_in_0_to_1) {
  if (depth_format != xenos::DepthRenderTargetFormat::kD24FS8) {
    return kD3D10PolygonOffsetFactorUnorm24;
  }
  return constant_unit && full_float24_in_0_to_1 ? kD3D10PolygonOffsetFactorFloat24 * 0.5f
                                                 : kD3D10PolygonOffsetFactorFloat24;
}

/**
 * Converts the guest absolute polygon offset to the host integer polygon offset.
 *
 * The result rounds up, since any used offset must separate primitives in the depth buffer. For
 * float24 the result is a multiple of 8, as the conversion may truncate in translated pixel
 * shaders, and the rounding happens before converting float24 ULPs to float32 ULPs.
 *
 * @param polygon_offset Guest absolute polygon offset.
 */
inline i32 GetD3D10IntegerPolygonOffset(xenos::DepthRenderTargetFormat depth_format,
                                        f32 polygon_offset) {
  bool is_float24 = depth_format == xenos::DepthRenderTargetFormat::kD24FS8;
  i32 polygon_offset_int = static_cast<i32>(std::ceil(
      std::abs(polygon_offset) * (is_float24 ? kD3D10PolygonOffsetFactorFloat24 * (1.0f / 8.0f)
                                             : kD3D10PolygonOffsetFactorUnorm24)));
  if (is_float24) {
    polygon_offset_int <<= 3;
  }
  return polygon_offset < 0 ? -polygon_offset_int : polygon_offset_int;
}

/**
 * Returns the polygon offset for hosts without separate front and back polygon offsets.
 *
 * The values keep the units of the original registers, with scale in 1/16
 * subpixels, so multiply by xenos::kPolygonOffsetScaleSubpixelUnit for pixels.
 *
 * @param scale_out Receives the polygon offset scale.
 * @param offset_out Receives the polygon offset.
 * @param decal_offset_clamp Passed to ClampDecalPolygonOffset, 0 to leave the offset as is.
 */
REX_GPU_XENOS_API void GetPreferredFacePolygonOffset(const xenos::RegisterFile& regs,
                                                     bool primitive_polygonal, f32& scale_out,
                                                     f32& offset_out,
                                                     f32 decal_offset_clamp = 0.0f);

/**
 * Raises a positive polygon offset below min_offset to min_offset, and then a negative scale to 0,
 * so near-coplanar projected decals don't fight with the surface under them.
 *
 * @param min_offset The smallest positive offset, gpu.xenos.depth_bias_decal_clamp. 0 does nothing.
 */
REX_GPU_XENOS_API void ClampDecalPolygonOffset(f32 min_offset, f32& scale, f32& offset);

/** Depth bias of a draw on a host with the Direct3D 10 depth bias. */
struct D3D10DepthBias {
  /** Integer bias in units of the depth format. */
  i32 constant = 0;
  /** Slope scale in pixels, before resolution scaling. */
  f32 slope_scaled = 0.0f;
};

/** Returns the depth bias of a draw from its preferred face polygon offset. */
REX_GPU_XENOS_API D3D10DepthBias GetD3D10DepthBias(const xenos::RegisterFile& regs,
                                                   bool primitive_polygonal,
                                                   f32 decal_offset_clamp = 0.0f);

inline bool IsCoverageAlphaDependent(xenos::reg::RB_COLORCONTROL rb_colorcontrol) {
  return (rb_colorcontrol.alpha_test_enable &&
          rb_colorcontrol.alpha_func != xenos::CompareFunction::kAlways) ||
         rb_colorcontrol.alpha_to_mask_enable;
}

/**
 * Reports whether the pixel shader is needed. Callers check IsRasterizationPotentiallyDone first.
 *
 * @param shader Pixel shader with analyzed ucode.
 * @param include_memory_export False to ignore memexport as a side effect.
 */
REX_GPU_XENOS_API bool IsPixelShaderNeededWithRasterization(const Shader& shader,
                                                            const xenos::RegisterFile& regs,
                                                            bool include_memory_export = true);

struct REX_GPU_XENOS_API HostViewport {
  /**
   * Offset of the viewport from the render target origin in pixels, which can be negative, down to
   * the negative of the maximum viewport size.
   */
  i32 xy_offset[2];
  /** Extent can be 0 for an empty viewport, which hosts without empty viewports scissor out. */
  u32 xy_extent[2];
  f32 z_min;
  f32 z_max;
  f32 ndc_scale[3];
  f32 ndc_offset[3];
};
/**
 * Converts the guest viewport, or a fake one when drawing without a viewport, to a host viewport
 * plus values to multiply add the returned position by, forcing the Direct3D clip space with 0...W
 * Z rather than -W...W.
 *
 * @param origin_bottom_left True when the host framebuffer origin is the bottom left.
 * @param x_max Maximum host viewport width.
 * @param y_max Maximum host viewport height.
 * @param allow_reverse_z False when the host disallows a reversed depth range.
 * @param normalized_depth_control Normalized RB_DEPTHCONTROL.
 * @param convert_z_to_float24 True to round the depth bounds to float24.
 * @param full_float24_in_0_to_1 True to remap float24 [0...2) to [0...1) for tile ownership.
 * @param pixel_shader_writes_depth True when the pixel shader writes depth.
 * @param viewport_info_out Receives the host viewport.
 * @param sample_positions_msaa Sample count the host rasterizes at Xenos positions, 1x for none.
 * @param host Host features for GetDrawClipping with the guard_band setting.
 * @param window_offset_in_edram_base True to ignore the window offset, which the render target
 *        EDRAM bases carry (GetWindowOffsetTiles).
 */
REX_GPU_XENOS_API void GetHostViewport(
    const XenosSettings& settings, const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
    u32 draw_resolution_scale_y, bool origin_bottom_left, u32 x_max, u32 y_max,
    bool allow_reverse_z, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    bool convert_z_to_float24, bool full_float24_in_0_to_1, bool pixel_shader_writes_depth,
    HostViewport& viewport_info_out,
    xenos::MSAASamples sample_positions_msaa = xenos::MSAASamples::k1X,
    const DrawClippingHost& host = {}, bool window_offset_in_edram_base = false);

/** Every input GetHostViewport reads. A missing field makes a cached host viewport stale. */
struct REX_GPU_XENOS_API HostViewportKey {
  static constexpr u32 kHalfPixelOffset = 1u << 0;
  static constexpr u32 kOriginBottomLeft = 1u << 1;
  static constexpr u32 kAllowReverseZ = 1u << 2;
  static constexpr u32 kConvertZToFloat24 = 1u << 3;
  static constexpr u32 kFullFloat24In0To1 = 1u << 4;
  static constexpr u32 kPixelShaderWritesDepth = 1u << 5;
  static constexpr u32 kZEnable = 1u << 6;
  static constexpr u32 kXenosSamplePositions2x = 1u << 7;
  static constexpr u32 kXenosSamplePositions4x = 1u << 8;
  /** The guard_band setting, then DrawClipping fields only with it. */
  static constexpr u32 kGuardBand = 1u << 9;
  static constexpr u32 kDepthClamped = 1u << 10;
  static constexpr u32 kXYUnclipped = 1u << 11;
  static constexpr u32 kGuardBandViewport = 1u << 12;

  u32 pa_cl_clip_cntl;
  u32 pa_cl_vte_cntl;
  u32 pa_su_sc_mode_cntl;
  u32 pa_su_vtx_cntl;
  /** 0 with the window offset in the EDRAM bases. */
  u32 pa_sc_window_offset;
  /** PA_CL_VPORT_XSCALE, XOFFSET, YSCALE, YOFFSET, ZSCALE and ZOFFSET. */
  u32 vport[6];
  /** RB_DEPTH_INFO.depth_format alone. */
  u32 depth_format;
  u32 draw_resolution_scale_x;
  u32 draw_resolution_scale_y;
  u32 x_max;
  u32 y_max;
  /** PA_CL_GB_HORZ_CLIP_ADJ and PA_CL_GB_VERT_CLIP_ADJ with kGuardBandViewport, else 0. */
  u32 guard_band_clip_adj[2];
  u32 flags;

  bool operator==(const HostViewportKey&) const = default;
};

/**
 * Returns the key of the host viewport that GetHostViewport computes from the same arguments.
 *
 * @param half_pixel_offset The value of the half_pixel_offset setting.
 * @param guard_band The value of the guard_band setting.
 */
REX_GPU_XENOS_API HostViewportKey MakeHostViewportKey(
    bool half_pixel_offset, const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
    u32 draw_resolution_scale_y, bool origin_bottom_left, u32 x_max, u32 y_max,
    bool allow_reverse_z, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    bool convert_z_to_float24, bool full_float24_in_0_to_1, bool pixel_shader_writes_depth,
    xenos::MSAASamples sample_positions_msaa = xenos::MSAASamples::k1X, bool guard_band = false,
    const DrawClippingHost& host = {}, bool window_offset_in_edram_base = false);

/** Reuses the host viewport of the previous Get while its key is unchanged. */
class REX_GPU_XENOS_API HostViewportCache {
 public:
  /**
   * Gets the host viewport that GetHostViewport would return for the same arguments.
   *
   * @return True when it computed the viewport, false when it reused the previous one.
   */
  bool Get(const XenosSettings& settings, const xenos::RegisterFile& regs,
           u32 draw_resolution_scale_x, u32 draw_resolution_scale_y, bool origin_bottom_left,
           u32 x_max, u32 y_max, bool allow_reverse_z,
           xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool convert_z_to_float24,
           bool full_float24_in_0_to_1, bool pixel_shader_writes_depth, HostViewport& viewport_out,
           xenos::MSAASamples sample_positions_msaa = xenos::MSAASamples::k1X,
           const DrawClippingHost& host = {}, bool window_offset_in_edram_base = false);

  /** Makes the next Get compute the viewport. */
  void Invalidate() { valid_ = false; }

 private:
  HostViewportKey key_{};
  HostViewport viewport_{};
  bool valid_ = false;
};

struct REX_GPU_XENOS_API Scissor {
  /** Offset from the render target origin in pixels. */
  u32 offset[2];
  /** Extent can be 0. */
  u32 extent[2];
};
/**
 * Returns the window scissor intersected with the screen scissor.
 *
 * The screen scissor is always 0, 0 to 8192, 8192 in Direct3D 9.
 *
 * @param scissor_out Receives the scissor.
 * @param clamp_to_surface_pitch True to clamp the horizontal scissor to the surface pitch.
 * @param window_offset_in_edram_base True to move the scissor back by the window offset after
 *        clamping, for vertices at window offset 0 with the offset in the EDRAM bases.
 */
REX_GPU_XENOS_API void GetScissor(const xenos::RegisterFile& regs, Scissor& scissor_out,
                                  bool clamp_to_surface_pitch = true,
                                  bool window_offset_in_edram_base = false);

/**
 * Returns the window offset in 32bpp tiles, doubled for 64bpp color by AddWindowOffsetToEDRAMBase,
 * when it can go into the render target EDRAM bases, or 0 when it stays in the viewport. With the
 * offset in the bases, the vertices and the scissor are at window offset 0, and PsParamGen adds the
 * offset back in the shader.
 *
 * Only whole tile offsets with no positive part move. On host render targets, an x offset stays in
 * the viewport, as do rows that would end past one EDRAM addressing period from the moved base, and
 * 64bpp color rows that would cross into the next period.
 *
 * @param normalized_depth_control Normalized RB_DEPTHCONTROL.
 * @param normalized_color_mask The draw's color mask from GetNormalizedColorMask.
 * @param host_render_targets_used True on the host render target path.
 * @param kept_in_viewport_out Set when the draw uses a window offset that has to stay in the
 *        viewport.
 */
REX_GPU_XENOS_API i32 GetWindowOffsetTiles(const xenos::RegisterFile& regs,
                                           xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                           u32 normalized_color_mask, bool host_render_targets_used,
                                           bool& kept_in_viewport_out);

/** Returns the EDRAM base with GetWindowOffsetTiles tiles added, twice for 64bpp, wrapped. */
constexpr u32 AddWindowOffsetToEDRAMBase(u32 base_tiles, i32 window_offset_tiles, bool is_64bpp) {
  return static_cast<u32>(static_cast<i32>(base_tiles) + window_offset_tiles * (is_64bpp ? 2 : 1)) &
         (xenos::kEDRAMTileCount - 1);
}

/**
 * Returns the color component write mask for the draw command.
 *
 * Render targets not statically written by the pixel shader are excluded and take no ownership
 * transfers.
 *
 * @param pixel_shader_writes_color_targets Bit mask of color targets written by the pixel shader.
 */
REX_GPU_XENOS_API u32 GetNormalizedColorMask(const xenos::RegisterFile& regs,
                                             u32 pixel_shader_writes_color_targets);

/** Whether a 16-bit fixed host render target takes the color and the alpha remapped into -1 to 1.
 */
struct Fixed16RemappedOutputs {
  bool color = true;
  bool alpha = true;
};

/**
 * Returns which pixel shader outputs a 16-bit fixed host render target stored remapped into -1 to 1
 * takes remapped. A source factor reading the stored destination needs the source without the
 * remap for their product to be in the stored units, and an alpha the target doesn't store or the
 * draw doesn't write is only a blend factor. MIN and MAX ignore the factors on the host.
 *
 * @param has_alpha Whether the format stores the alpha (k_16_16_16_16).
 * @param alpha_written Whether the draw writes the alpha.
 */
REX_GPU_XENOS_API Fixed16RemappedOutputs GetFixed16RemappedOutputs(
    xenos::reg::RB_BLENDCONTROL blend_control, bool has_alpha, bool alpha_written);

/** A render target's color and alpha that a host render target pixel shader multiplies by alpha. */
struct MinMaxSourceAlphaPremultiply {
  bool color = false;
  bool alpha = false;
};

/**
 * Returns what a render target's pixel shader output must be multiplied by the source alpha for, so
 * that a MIN or MAX blend with a SRC_ALPHA source and a ONE destination factor applies its source
 * factor on hosts whose MIN and MAX ignore the factors. In the alpha slot, SRC_COLOR counts as
 * SRC_ALPHA.
 */
REX_GPU_XENOS_API MinMaxSourceAlphaPremultiply
GetMinMaxSourceAlphaPremultiply(const xenos::RegisterFile& regs, u32 rt_index);

/** GetMinMaxSourceAlphaPremultiply of every render target as a bit per render target. */
struct MinMaxSourceAlphaPremultiplyMasks {
  u32 color = 0;
  u32 alpha = 0;
  /**
   * Render targets of color or alpha whose source alpha reaches the pre-multiply remapped, as a
   * 16-bit fixed host render target stores it, so the remap is undone in the pre-multiply.
   */
  u32 fixed16_scaled = 0;
};

/**
 * Returns GetMinMaxSourceAlphaPremultiply of the render targets the draw writes, with a bit only
 * where the color or the alpha is written.
 *
 * @param normalized_color_mask The draw's color mask from GetNormalizedColorMask.
 * @param rg16_remapped Whether k_16_16 host render targets take the remap.
 * @param rgba16_remapped Whether k_16_16_16_16 host render targets take the remap.
 * @param remap_per_channel Whether the alpha takes the remap as GetFixed16RemappedOutputs says.
 */
REX_GPU_XENOS_API MinMaxSourceAlphaPremultiplyMasks GetMinMaxSourceAlphaPremultiplyMasks(
    const xenos::RegisterFile& regs, u32 normalized_color_mask, bool rg16_remapped = false,
    bool rgba16_remapped = false, bool remap_per_channel = false);

/** Whether a blend factor reads the source color or alpha, which has a dual-source variant. */
constexpr bool IsSourceBlendFactor(xenos::BlendFactor factor) {
  return factor == xenos::BlendFactor::kSrcColor ||
         factor == xenos::BlendFactor::kOneMinusSrcColor ||
         factor == xenos::BlendFactor::kSrcAlpha || factor == xenos::BlendFactor::kOneMinusSrcAlpha;
}

/** Whether a blend operation ignores its factors on the host. */
constexpr bool IsBlendMinMax(xenos::BlendOp op) {
  return op == xenos::BlendOp::kMin || op == xenos::BlendOp::kMax;
}

/**
 * Returns whether RT0's blend should take its source factors from a second pixel shader output
 * (dual-source blending). Host render targets store 16-bit fixed colors divided by 32 (the -32 to
 * 32 range in a -1 to 1 one), which also divides the source the blend factors read. Only RT0 may
 * be written, as dual-source blending allows one render target.
 *
 * @param rg16_remapped Whether k_16_16 host render targets take the remap.
 * @param rgba16_remapped Whether k_16_16_16_16 host render targets take the remap.
 * @param remap_per_channel Whether the color and the alpha take the remap as
 *                          GetFixed16RemappedOutputs says, so the second output is needed only
 *                          with a remapped color and factors reading a remapped channel.
 */
REX_GPU_XENOS_API bool IsRT0DualSourceBlendNeeded(const xenos::RegisterFile& regs,
                                                  u32 pixel_shader_writes_color_targets,
                                                  bool rg16_remapped, bool rgba16_remapped,
                                                  bool remap_per_channel = false);

/**
 * Whether RT0's blend may take dual-source factors with these color render targets bound on the
 * host (bit i for RT i). Dual-source blending allows RT0 alone, while the host keeps targets of
 * earlier draws bound that the current one does not write.
 */
constexpr bool IsRT0DualSourceBlendBindable(u32 bound_color_rts) {
  return !(bound_color_rts & ~UINT32_C(0b1));
}

/**
 * Returns whether the host constant blend color should be the guest's constant alpha in all four
 * channels, for hosts whose only constant factor is the four-component blend constant.
 *
 * @param normalized_color_mask The draw's color mask from GetNormalizedColorMask.
 * @param bound_depth_and_color_render_target_bits Bound render targets, depth in bit 0.
 */
REX_GPU_XENOS_API bool IsBlendConstantAlphaReplicated(const xenos::RegisterFile& regs,
                                                      u32 normalized_color_mask,
                                                      u32 bound_depth_and_color_render_target_bits);

/**
 * Writes the host constant blend color: RB_BLEND_RED..ALPHA, or the alpha in all four channels
 * where the host maps constant alpha color factors to constant color and
 * IsBlendConstantAlphaReplicated holds.
 *
 * @param constant_alpha_color_factors Whether the host has constant alpha color factors.
 */
REX_GPU_XENOS_API void GetHostBlendConstant(const xenos::RegisterFile& regs,
                                            u32 normalized_color_mask,
                                            u32 bound_depth_and_color_render_target_bits,
                                            bool constant_alpha_color_factors, f32 constant_out[4]);

/**
 * The tessellation mode of a draw with a domain shader. Only triangle lists, strips and fans have a
 * discrete mode, which is the continuous one for other primitives.
 */
constexpr xenos::TessellationMode GetTessellationMode(
    xenos::TessellationMode mode, Shader::HostVertexShaderType host_vertex_shader_type) {
  return mode == xenos::TessellationMode::kDiscrete &&
                 host_vertex_shader_type != Shader::HostVertexShaderType::kTriangleDomainCPIndexed
             ? xenos::TessellationMode::kContinuous
             : mode;
}

/** Host tessellation factors (segments per edge) for the guest levels. */
struct HostTessellationFactorRange {
  /** Minimum of the factors in adaptive mode, the length of a segment in continuous mode. */
  f32 min;
  /** Maximum of the factors in adaptive mode, the factor in others. */
  f32 max;
};

/**
 * Returns the host factors from VGT_HOS_MIN/MAX_TESS_LEVEL. The adaptive ones are offset by 1.0.
 *
 * @param mode Mode from GetTessellationMode.
 */
REX_GPU_XENOS_API HostTessellationFactorRange
GetHostTessellationFactorRange(const xenos::RegisterFile& regs, xenos::TessellationMode mode);

/** Whether oPts.x is the sprite size in a SQ_PROGRAM_CNTL vertex shader export mode. */
constexpr bool IsPointSizeExported(xenos::VertexShaderExportMode mode) {
  return mode == xenos::VertexShaderExportMode::kPosition2VectorsSprite ||
         mode == xenos::VertexShaderExportMode::kPosition2VectorsSpriteKill;
}

/** Point sprite size system constants, diameters in guest pixels. */
struct PointSizeConstants {
  /** Clamp of the vertex shader size (PA_SU_POINT_MINMAX), on the float bits as signed ints. */
  f32 vertex_diameter_min;
  f32 vertex_diameter_max;
  /** PA_SU_POINT_SIZE, used when the clamped vertex shader size is negative or not written. */
  f32 constant_diameter[2];
};

/**
 * PA_SU_POINT_MINMAX and PA_SU_POINT_SIZE (12.4 fixed point radii) as diameters. With
 * point_size_by_export_mode outside the sprite export modes the vertex size clamp is -1 to -1, so
 * every clamped vertex size is negative and the shaders take the constant size.
 */
REX_GPU_XENOS_API PointSizeConstants GetPointSizeConstants(const xenos::RegisterFile& regs,
                                                           bool point_size_by_export_mode);

/** The shaders' clamp of an oPts.x write: -0, negatives and -NaN give min, +NaN gives max. */
inline f32 ClampVertexPointDiameter(f32 vertex_diameter, const PointSizeConstants& constants) {
  i32 bits = std::bit_cast<i32>(vertex_diameter);
  bits = std::max(std::bit_cast<i32>(constants.vertex_diameter_min), bits);
  bits = std::min(std::bit_cast<i32>(constants.vertex_diameter_max), bits);
  return std::bit_cast<f32>(bits);
}

/**
 * The point diameter the shaders draw: the clamped vertex shader size when the shader writes oPts.x
 * and it's not negative, otherwise the constant size.
 */
inline std::array<f32, 2> GetDrawnPointDiameter(const PointSizeConstants& constants,
                                                std::optional<f32> vertex_diameter) {
  if (vertex_diameter.has_value()) {
    f32 clamped = ClampVertexPointDiameter(*vertex_diameter, constants);
    if (clamped >= 0.0f) {
      return {clamped, clamped};
    }
  }
  return {constants.constant_diameter[0], constants.constant_diameter[1]};
}

/** The RB_BLENDCONTROL bits of the blend factors and operations. */
constexpr u32 kBlendControlFactorsOpsMask = 0x1FFF1FFF;
/** The RB_BLENDCONTROL factors and operations of no blending: ONE, ZERO, ADD for color and alpha.
 */
constexpr u32 kBlendControlNoBlend = 0x00010001;

/**
 * Returns the RB_BLENDCONTROL factors and operations for the interlock blending, with the invalid
 * operations 5 to 7 replaced by ADD as host blending and the FSI switch treat them.
 */
constexpr u32 GetInterlockBlendFactorsOps(u32 rb_blendcontrol) {
  u32 value = rb_blendcontrol & kBlendControlFactorsOpsMask;
  for (u32 shift = 5; shift <= 21; shift += 16) {
    if (((value >> shift) & 0b111) > u32{std::to_underlying(xenos::BlendOp::kRevSubtract)}) {
      value &= ~(u32{0b111} << shift);
    }
  }
  return value;
}

/** Fixed function state that an interlock (ROV or FSI) pixel shader can be specialized for. */
struct InterlockPixelShaderSpecialization {
  /** The draw neither tests nor writes depth and stencil. */
  bool depth_stencil_disabled = false;
  /** The guest sample count, nullopt for an invalid RB_SURFACE_INFO value. */
  std::optional<xenos::MSAASamples> msaa_samples;
  /** The format of each render target the draw writes, nullopt for the others. */
  std::array<std::optional<xenos::ColorRenderTargetFormat>, xenos::kMaxColorRenderTargets>
      color_formats;
  /** No render target the draw writes blends, also true when it writes none. */
  bool no_blend = true;
};

/**
 * Returns the draw state that an interlock pixel shader can be specialized for.
 *
 * @param normalized_depth_control The draw's depth control from GetNormalizedDepthControl.
 * @param normalized_color_mask The draw's color mask from GetNormalizedColorMask.
 */
REX_GPU_XENOS_API InterlockPixelShaderSpecialization GetInterlockPixelShaderSpecialization(
    const xenos::RegisterFile& regs, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    u32 normalized_color_mask);

/**
 * Converts a title 2x MSAA sample index to a host sample index.
 *
 * With native 2x MSAA the top left sample is 1 and the bottom right sample is 0. Otherwise the
 * top left sample 0 and the bottom right sample 3 of the guaranteed 4x MSAA are used.
 */
inline u32 GetD3D10SampleIndexForGuest2xMSAA(u32 guest_sample_index,
                                             bool native_2x_msaa_supported) {
  assert(guest_sample_index <= 1);
  if (native_2x_msaa_supported) {
    return guest_sample_index ? 0 : 1;
  }
  return guest_sample_index ? 3 : 0;
}

struct REX_GPU_XENOS_API MemExportRange {
  u32 base_address_dwords;
  u32 size_bytes;

  explicit MemExportRange(u32 base_address_dwords, u32 size_bytes)
      : base_address_dwords(base_address_dwords), size_bytes(size_bytes) {}
};

/**
 * The first float constant the host shaders of the stage read: both drivers upload vertex
 * constants from c0 and pixel constants from c256 whatever SQ_VS_CONST and SQ_PS_CONST say.
 */
constexpr u32 GetHostFloatConstantBase(xenos::ShaderType type) {
  return type == xenos::ShaderType::kVertex ? 0 : 256;
}

/**
 * Whether the host shaders write through a memory export stream constant. They check the marker
 * bits of X, Z and W (Y holds the run time index), and write nothing for a zero index count or a
 * format that is not resolvable.
 */
REX_GPU_XENOS_API bool IsMemExportStreamWritten(const xenos::MemExportStream& stream);

/**
 * Gathers the memory ranges involved in memexports of the shader using the float constants from
 * the registers, in the bank the host shaders read (GetHostFloatConstantBase).
 *
 * Stream constants that are not set up are skipped, as the export may not be on the control flow
 * path taken by the shader.
 *
 * With vertex_indices, a vertex shader with memexport address steps has each stream bounded to the
 * elements its exports can write: eA Y is followed through the steps from the vertex index range
 * in r0.x and the float constants, rounded outward as the host may round. aL relative register
 * writes follow the SPIR-V shaders.
 *
 * @param shader Shader with analyzed ucode.
 * @param ranges_out Receives the ranges with the bases masked to physical memory. A bounded range
 *                   is merged with the ranges it overlaps or touches, others are extended in place
 *                   when the base address repeats.
 * @param vertex_indices The vertex indices the host vertex shader starts with in r0.x, or null to
 *                       add whole streams.
 */
REX_GPU_XENOS_API void AddMemExportRanges(const xenos::RegisterFile& regs, const Shader& shader,
                                          std::vector<MemExportRange>& ranges_out,
                                          const VertexIndexRange* vertex_indices = nullptr);

/**
 * Whether AddMemExportRanges sees every stream the host shader may write through. The host checks
 * the final eA, which is r# * multiplier + c#, while the CPU checks only c#. That is the same when
 * every c# stream constant passes the checks, or when every multiplier is zero in the components
 * that reach eA X, Z and W, as the expected const0100 is.
 *
 * @param shader Shader with analyzed ucode.
 */
REX_GPU_XENOS_API bool AreMemExportRangesComplete(const xenos::RegisterFile& regs,
                                                  const Shader& shader);

/** Where the memory exports of a draw may write. */
enum class MemExportDestinations : u8 {
  kNone,  /**< No stream the host shaders write through. */
  kKnown, /**< Only the ranges from AddMemExportRanges. */
  /**
   * Anywhere, through an eA that is not a stream constant plus an offset, or a stream the CPU
   * skipped that the host may still write through.
   */
  kUnknown,
};

/**
 * Classifies the destinations of a memexporting draw.
 *
 * @param unknown_stream_written Whether a memexporting shader of the draw has an eA write without
 * a c# addend and the translator stores such writes.
 * @param range_count Number of ranges from AddMemExportRanges.
 * @param ranges_complete Whether AreMemExportRangesComplete holds for each memexporting shader.
 */
inline MemExportDestinations ClassifyMemExportDestinations(bool unknown_stream_written,
                                                           size_t range_count,
                                                           bool ranges_complete) {
  if (unknown_stream_written || !ranges_complete) {
    return MemExportDestinations::kUnknown;
  }
  return range_count ? MemExportDestinations::kKnown : MemExportDestinations::kNone;
}

/**
 * Whether a memexporting draw requests and invalidates all of shared memory. With no stream that
 * the host shaders write through they write nothing, so only unknown destinations need it.
 */
inline bool IsMemExportWholeMemory(MemExportDestinations destinations) {
  return destinations == MemExportDestinations::kUnknown;
}

/**
 * Whether a pipeline may be created on a background thread, its draws skipped until then. A
 * skipped memexport draw loses guest memory writes that are not redone, so with memexport_sync
 * the pipeline of a memexporting shader is created at the draw. Needs analyzed ucode.
 *
 * @param pixel_shader The pixel shader of the pipeline, or null.
 * @param memexport_sync The async_memexport_sync setting.
 */
inline bool IsAsyncPipelineCreationAllowed(const Shader& vertex_shader, const Shader* pixel_shader,
                                           bool memexport_sync) {
  if (!memexport_sync) {
    return true;
  }
  return !vertex_shader.GetMemExportEMWritten() &&
         !(pixel_shader && pixel_shader->GetMemExportEMWritten());
}

/**
 * Whether the shaders of a pipeline let it be created on a background thread, its draws skipped
 * until then. Without a pixel shader only with vertex_only, and never for a vertex shader that
 * exports to memory, as a skipped draw loses its guest memory writes. Needs analyzed ucode.
 *
 * @param pixel_shader The pixel shader of the pipeline, or null.
 * @param vertex_only The async_vertex_only_pipelines setting.
 */
inline bool AreAsyncPipelineShadersAllowed(const Shader& vertex_shader, const Shader* pixel_shader,
                                           bool vertex_only) {
  if (pixel_shader) {
    return true;
  }
  return vertex_only && !vertex_shader.GetMemExportEMWritten();
}

/**
 * Whether two byte ranges of a buffer may overlap, with addresses wrapping at the buffer size.
 *
 * @param buffer_size Power of two size the addresses wrap at.
 */
constexpr bool DoWrappedByteRangesOverlap(u32 a_base, u32 a_size, u32 b_base, u32 b_size,
                                          u32 buffer_size) {
  if (!a_size || !b_size) {
    return false;
  }
  if (a_size >= buffer_size || b_size >= buffer_size) {
    return true;
  }
  const u32 mask = buffer_size - 1;
  const u64 a_start = a_base & mask, a_end = a_start + a_size;
  const u64 b_start = b_base & mask, b_end = b_start + b_size;
  // A range may wrap once, so the other is also checked shifted up by the buffer size.
  const auto intersect = [](u64 start_0, u64 end_0, u64 start_1, u64 end_1) {
    return start_0 < end_1 && start_1 < end_0;
  };
  return intersect(a_start, a_end, b_start, b_end) ||
         intersect(a_start + buffer_size, a_end + buffer_size, b_start, b_end) ||
         intersect(a_start, a_end, b_start + buffer_size, b_end + buffer_size);
}

/**
 * Whether a memexporting draw that reads its guest DMA indices from shared memory must read a
 * copy of them instead, because an export of the draw may write the indices while they are read.
 *
 * @param whole_memory Whether the exports may write anywhere (IsMemExportWholeMemory).
 * @param ranges The ranges from AddMemExportRanges of the memexporting shaders.
 * @param buffer_size Shared memory size, which the export and index addresses wrap at.
 */
inline bool IsMemExportIndexSnapshotNeeded(u32 index_base_bytes, u32 index_size_bytes,
                                           bool whole_memory,
                                           std::span<const MemExportRange> ranges,
                                           u32 buffer_size) {
  if (!index_size_bytes) {
    return false;
  }
  if (whole_memory) {
    return true;
  }
  return std::ranges::any_of(ranges, [&](const MemExportRange& range) {
    return DoWrappedByteRangesOverlap(index_base_bytes, index_size_bytes,
                                      range.base_address_dwords << 2, range.size_bytes,
                                      buffer_size);
  });
}

/**
 * Clamps a copy sample selection to values the shader understands, even though Direct3D 9 should
 * not pass others.
 *
 * Depth cannot be averaged.
 *
 * @param is_depth True when the source is a depth surface.
 * @return Sample selection valid for the shader.
 */
REX_GPU_XENOS_API xenos::CopySampleSelect SanitizeCopySampleSelect(
    xenos::CopySampleSelect copy_sample_select, xenos::MSAASamples msaa_samples, bool is_depth);

/** Packed, small enough to be passed to the shaders in root and push constants. */
union ResolveEDRAMLayout {
  u32 packed;
  struct {
    /** With 32bpp and 64bpp taken into account. */
    u32 pitch_tiles : xenos::kEDRAMPitchTilesBits;
    xenos::MSAASamples msaa_samples : xenos::kMSAASamplesBits;
    u32 is_depth : 1;
    /**
     * Tile offset of the region that edram_offset_x_div_8 and edram_offset_y_div_8 are relative
     * to.
     */
    u32 base_tiles : xenos::kEDRAMBaseTilesBits;
    u32 format : xenos::kRenderTargetFormatBits;
    u32 format_is_64bpp : 1;
    /**
     * Fills the half pixel offset gap on the left and top sides of the resolve region with the
     * first covered column and row when resolution scaling is active.
     */
    u32 fill_half_pixel_offset : 1;
    /**
     * Full resolve copies of 8_8_8_8_GAMMA decode the RGB samples to linear before averaging, and
     * encode back to gamma only for 8_8_8_8 destinations (resolve_pwl_gamma_decode).
     */
    u32 decode_pwl_gamma : 1;
    /** Full resolve copies of 16-bit fixed components have 10 fraction bits. */
    u32 fixed16_s5_10 : 1;
  };
  ResolveEDRAMLayout() : packed(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(packed)); }
};

/**
 * Whether a full resolve copy with decode_pwl_gamma writes piecewise linear gamma back to the
 * destination: unsigned 8_8_8_8 destinations do, the others get linear values.
 */
constexpr bool IsResolvePWLGammaDestination(xenos::ColorFormat format,
                                            xenos::SurfaceNumberFormat number_format) {
  return number_format == xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction &&
         (format == xenos::ColorFormat::k_8_8_8_8 || format == xenos::ColorFormat::k_8_8_8_8_A ||
          format == xenos::ColorFormat::k_8_8_8_8_AS_16_16_16_16);
}

/**
 * Whether a resolve averages every sample of 8_8_8_8 or 2_10_10_10 to the same unsigned format with
 * no exponent bias, which resolve_integer_average does with 10 bits per component.
 */
constexpr bool CanAverageResolveAsIntegers(xenos::ColorRenderTargetFormat source_format,
                                           xenos::MSAASamples msaa_samples,
                                           xenos::CopySampleSelect sample_select,
                                           xenos::reg::RB_COPY_DEST_INFO dest_info) {
  if (dest_info.copy_dest_exp_bias ||
      dest_info.copy_dest_number != xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction) {
    return false;
  }
  if (!(msaa_samples == xenos::MSAASamples::k2X && sample_select == xenos::CopySampleSelect::k01) &&
      !(msaa_samples == xenos::MSAASamples::k4X &&
        sample_select == xenos::CopySampleSelect::k0123)) {
    return false;
  }
  return (source_format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
          source_format == xenos::ColorRenderTargetFormat::k_2_10_10_10 ||
          source_format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) &&
         xenos::IsColorResolveFormatBitwiseEquivalent(source_format, dest_info.copy_dest_format);
}

/**
 * The full resolve copy's output for a color component of an 8_8_8_8_GAMMA source with
 * decode_pwl_gamma, as the shaders compute it.
 *
 * @param linear_code_sum Sum of the 10 bit linear codes of the averaged samples.
 * @param exp_bias_factor The destination exponent bias factor times 1 / the sample count.
 * @param pwl_gamma_destination From IsResolvePWLGammaDestination.
 */
inline f32 GetResolvePWLGammaOutput(f32 linear_code_sum, f32 exp_bias_factor,
                                    bool pwl_gamma_destination) {
  f32 linear_code = linear_code_sum * exp_bias_factor;
  if (pwl_gamma_destination) {
    // Truncate like the encoder: floor(code) / step == floor(code / step).
    u32 code = static_cast<u32>(std::min(std::max(linear_code, 0.0f), 1023.0f));
    return static_cast<f32>(xenos::LinearCodeToPWLGammaByte(code)) * (1.0f / 255.0f);
  }
  return linear_code * (1.0f / 1023.0f);
}

/** Packed, small enough to be passed to the shaders in root and push constants. */
union ResolveCoordinates {
  u32 packed;
  struct {
    /** In pixels relative to the origin of the EDRAM base tile, 0...9 for 0...72. */
    u32 edram_offset_x_div_8 : 4;
    /** In pixels, 0...1 for 0...8. */
    u32 edram_offset_y_div_8 : 1;

    /** In pixels. May be 0 for a malformed original rectangle, and the resolve must be skipped. */
    u32 width_div_8 : xenos::kResolveSizeBits - xenos::kResolveAlignmentPixelsLog2;

    /** Range 1 to 7. */
    u32 draw_resolution_scale_x : 3;
    u32 draw_resolution_scale_y : 3;
    /** Full resolve copies average 8_8_8_8 and 2_10_10_10 as integers (resolve_integer_average). */
    u32 average_integers : 1;
  };
  ResolveCoordinates() : packed(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(packed)); }
};

/**
 * Returns the tiles covered by a resolve area.
 *
 * The pitch between rows is edram_info.pitch_tiles, not the row length used.
 *
 * @param base_out Receives the first tile.
 * @param row_length_used_out Receives the width of the area in tiles.
 * @param rows_out Receives the height of the area in tiles.
 */
REX_GPU_XENOS_API void GetResolveEDRAMTileSpan(ResolveEDRAMLayout edram_info,
                                               ResolveCoordinates coordinate_info, u32 height_div_8,
                                               u32& base_out, u32& row_length_used_out,
                                               u32& rows_out);

union ResolveCopyDestCoordinates {
  u32 packed;
  struct {
    /** Range 0...16384/32. */
    u32 pitch_aligned_div_32 : xenos::kTexture2DCubeMaxWidthHeightLog2 + 2 -
                               xenos::kTextureTileWidthHeightLog2;
    u32 height_aligned_div_32 : xenos::kTexture2DCubeMaxWidthHeightLog2 + 2 -
                                xenos::kTextureTileWidthHeightLog2;

    /** Up to the maximum period of the texture tiled address function, 128x128 for 2D 1bpb. */
    u32 offset_x_div_8 : 7 - xenos::kResolveAlignmentPixelsLog2;
    u32 offset_y_div_8 : 7 - xenos::kResolveAlignmentPixelsLog2;

    xenos::CopySampleSelect copy_sample_select : 3;
  };
  ResolveCopyDestCoordinates() : packed(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(packed)); }
};

/** Host shaders for copying in resolve operations on drivers with Shader Model 5 like compute. */
enum class ResolveCopyShaderIndex : u8 {
  kFast32bpp1x2xMSAA,
  kFast32bpp4xMSAA,
  kFast64bpp1x2xMSAA,
  kFast64bpp4xMSAA,

  kFull8bpp,
  kFull16bpp,
  kFull32bpp,
  kFull64bpp,
  kFull128bpp,

  /**
   * xenos::CopyCommand::kConstantOne to k_DXT3A_AS_1_1_1_1. Writes unscaled memory from EDRAM of
   * any scale, the pixels are too small for the scaled layout.
   */
  kCompare,

  kCount,
  kUnknown = kCount,
};

struct REX_GPU_XENOS_API ResolveCopyShaderTraits {
  const char* debug_name;
  /** Log2 of the bytes that the shader writes to the destination at once. */
  u32 dest_bpe_log2;
  /** Log2 of the pixel count in a thread group along X and Y, 64 threads per group preferred. */
  u32 group_size_x_log2, group_size_y_log2;
};

/** Whether the shader writes unscaled memory even with resolution scaling. */
constexpr bool IsResolveCopyDestUnscaled(ResolveCopyShaderIndex shader) {
  return shader == ResolveCopyShaderIndex::kCompare;
}

REX_GPU_XENOS_API extern const ResolveCopyShaderTraits
    kResolveCopyShaderInfo[static_cast<size_t>(ResolveCopyShaderIndex::kCount)];

struct REX_GPU_XENOS_API ResolveCopyShaderConstants {
  /** Passed alone when the destination base is not needed, to use fewer constants. */
  struct DestRelative {
    ResolveEDRAMLayout edram_info;
    ResolveCoordinates coordinate_info;
    xenos::reg::RB_COPY_DEST_INFO dest_info;
    ResolveCopyDestCoordinates dest_coordinate_info;
  };
  DestRelative dest_relative;
  u32 dest_base;
  /** Only for ResolveCopyShaderIndex::kCompare. */
  u32 compare_functions;
  u32 compare_references;
  u32 compare_mask;
};

struct REX_GPU_XENOS_API ResolveClearShaderConstants {
  /** Differs between color and depth, the rest can stay in the root bindings. */
  struct RenderTargetSpecific {
    u32 clear_value[2];
    ResolveEDRAMLayout edram_info;
  };
  RenderTargetSpecific rt_specific;
  ResolveCoordinates coordinate_info;
};

struct REX_GPU_XENOS_API ResolveRequest {
  xenos::reg::RB_COPY_CONTROL rb_copy_control;

  /** Set up when copying or clearing depth, along with depth_original_base. */
  ResolveEDRAMLayout depth_edram_info;
  /** Set up when copying or clearing color, along with color_original_base. */
  ResolveEDRAMLayout color_edram_info;
  /**
   * Original bases, without adjustment to a 160x32 region for packed offsets, used to locate host
   * render targets for clears when they emulate EDRAM.
   */
  u32 depth_original_base;
  u32 color_original_base;

  ResolveCoordinates coordinate_info;
  /**
   * Like coordinate_info.width_div_8 but not needed for shaders. In pixels. May be 0 for a
   * malformed original rectangle, and the resolve must be skipped.
   */
  u32 height_div_8;

  xenos::reg::RB_COPY_DEST_INFO copy_dest_info;
  ResolveCopyDestCoordinates copy_dest_coordinate_info;

  /**
   * Address of the texture or the location within it that the offset_x/y_div_8 of
   * copy_dest_coordinate_info is relative to, the origin of the copy destination.
   */
  u32 copy_dest_base;
  /**
   * Memory range potentially modified by copying to the texture. The length may be 0 for a bad
   * destination, and clearing may still be done but copying must be skipped.
   */
  u32 copy_dest_extent_start;
  u32 copy_dest_extent_length;

  /** Of xenos::CopyCommand::kConstantOne, with a CompareFunction in each 4 bits of the first. */
  u32 rb_copy_func;
  u32 rb_copy_ref;
  u32 rb_copy_mask;

  /** The clear shaders always write to a uint4 view of EDRAM. */
  u32 rb_depth_clear;
  u32 rb_color_clear;
  u32 rb_color_clear_lo;

  /**
   * The color source is 8_8_8_8_GAMMA and resolve_pwl_gamma_decode is on, so copies decode it to
   * linear (ResolveEDRAMLayout::decode_pwl_gamma).
   */
  bool decode_pwl_gamma = false;
  /** Whether full resolves read 16-bit fixed components with 10 fraction bits. */
  bool fixed16_s5_10 = false;
  /** Whether copies that CanAverageResolveAsIntegers set ResolveCoordinates::average_integers. */
  bool integer_average = false;

  bool IsComparing() const {
    return rb_copy_control.copy_command == xenos::CopyCommand::kConstantOne;
  }

  bool IsCopyingDepth() const {
    return rb_copy_control.copy_src_select >= xenos::kMaxColorRenderTargets;
  }

  /** Whether the bits of the source are copied, to a format of the same size. */
  bool IsCopyingBits() const;

  /**
   * Returns the EDRAM tile span of the copy source, see GetResolveEDRAMTileSpan.
   *
   * @param base_out Receives the first tile.
   * @param row_length_used_out Receives the width of the area in tiles.
   * @param rows_out Receives the height of the area in tiles.
   * @param pitch_out Receives the pitch between rows in tiles.
   */
  void GetCopyEDRAMTileSpan(u32& base_out, u32& row_length_used_out, u32& rows_out,
                            u32& pitch_out) const {
    ResolveEDRAMLayout edram_info = IsCopyingDepth() ? depth_edram_info : color_edram_info;
    GetResolveEDRAMTileSpan(edram_info, coordinate_info, height_div_8, base_out,
                            row_length_used_out, rows_out);
    pitch_out = edram_info.pitch_tiles;
  }

  ResolveCopyShaderIndex GetCopyShader(u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                                       ResolveCopyShaderConstants& constants_out,
                                       u32& group_count_x_out, u32& group_count_y_out) const;

  /** Log2 of the bytes per pixel, or per block if compressed, of the copy destination format. */
  u32 GetCopyDestPixelSizeLog2() const;

  bool IsClearingDepth() const { return rb_copy_control.depth_clear_enable != 0; }

  bool IsClearingColor() const {
    return !IsCopyingDepth() && rb_copy_control.color_clear_enable != 0;
  }

  /**
   * @return The packed color clear value. For a 64bpp format, RB_COLOR_CLEAR_LO holds its low 32
   *         bits and RB_COLOR_CLEAR its high 32 bits. A 32bpp value is RB_COLOR_CLEAR alone.
   */
  u64 GetColorClearValue() const {
    return color_edram_info.format_is_64bpp
               ? rb_color_clear_lo | (static_cast<u64>(rb_color_clear) << 32)
               : rb_color_clear;
  }

  void GetDepthClearShaderConstants(ResolveClearShaderConstants& constants_out) const {
    REX_ASSERT(IsClearingDepth());
    constants_out.rt_specific.clear_value[0] = rb_depth_clear;
    constants_out.rt_specific.clear_value[1] = rb_depth_clear;
    constants_out.rt_specific.edram_info = depth_edram_info;
    constants_out.coordinate_info = coordinate_info;
  }

  /**
   * Fills the color clear shader constants.
   *
   * The -32...32 to -1...1 clamping of the k_16_16 and k_16_16_16_16 blending emulation on host
   * render targets is not applied, as it would be inconsistent with clearing with a depth quad.
   *
   * @param constants_out Receives the constants.
   */
  void GetColorClearShaderConstants(ResolveClearShaderConstants& constants_out) const {
    REX_ASSERT(IsClearingColor());
    if (color_edram_info.format_is_64bpp) {
      // D3D writes the low 32 bits of a 64bpp clear value (R | G << 16 for 16_16_16_16, R for
      // 32_32_FLOAT) to RB_COLOR_CLEAR_LO and the high 32 bits to RB_COLOR_CLEAR.
      constants_out.rt_specific.clear_value[0] = rb_color_clear_lo;
      constants_out.rt_specific.clear_value[1] = rb_color_clear;
    } else {
      // A 32bpp clear value is RB_COLOR_CLEAR alone.
      constants_out.rt_specific.clear_value[0] = rb_color_clear;
      constants_out.rt_specific.clear_value[1] = rb_color_clear;
    }
    constants_out.rt_specific.edram_info = color_edram_info;
    constants_out.coordinate_info = coordinate_info;
  }

  /**
   * Returns the clear shader group counts along X and Y.
   *
   * Each invocation handles 8 guest MSAA samples.
   */
  std::pair<u32, u32> GetClearShaderGroupCount(u32 draw_resolution_scale_x,
                                               u32 draw_resolution_scale_y) const {
    u32 width_samples_div_8 = coordinate_info.width_div_8;
    u32 height_samples_div_8 = height_div_8;
    xenos::MSAASamples samples =
        IsCopyingDepth() ? depth_edram_info.msaa_samples : color_edram_info.msaa_samples;
    if (samples >= xenos::MSAASamples::k2X) {
      height_samples_div_8 <<= 1;
      if (samples >= xenos::MSAASamples::k4X) {
        width_samples_div_8 <<= 1;
      }
    }
    width_samples_div_8 *= draw_resolution_scale_x;
    height_samples_div_8 *= draw_resolution_scale_y;
    return std::make_pair((width_samples_div_8 + static_cast<u32>(7)) >> 3, height_samples_div_8);
  }
};

/**
 * Returns the destination height that spaces the slices of a volume resolve.
 *
 * D3D writes the row pitch times the level height to RB_COPY_SURFACE_SLICE for volume resolves,
 * while copy_dest_height also depends on the source and destination rectangles. Other resolves and
 * an unset slice size keep copy_dest_height.
 *
 * @param rb_copy_surface_slice RB_COPY_SURFACE_SLICE, the slice size in blocks.
 */
inline u32 GetResolveCopyDestSliceHeight(xenos::reg::RB_COPY_DEST_INFO rb_copy_dest_info,
                                         xenos::reg::RB_COPY_DEST_PITCH rb_copy_dest_pitch,
                                         u32 rb_copy_surface_slice) {
  if (!rb_copy_dest_info.copy_dest_array || !rb_copy_surface_slice ||
      !rb_copy_dest_pitch.copy_dest_pitch) {
    return rb_copy_dest_pitch.copy_dest_height;
  }
  return std::min(rb_copy_surface_slice / rb_copy_dest_pitch.copy_dest_pitch, u32(0x3FFF));
}

/**
 * Returns the resolve info from the registers. An invalid resolve leaves info_out empty. It returns
 * false when an error made the info invalid.
 *
 * @param fixed_rg16_truncated_to_minus_1_to_1 True when 16_16 is emulated as snorm in -1...1.
 * @param fixed_rgba16_truncated_to_minus_1_to_1 True when 16_16_16_16 is emulated as snorm.
 * @param info_out Receives the resolve info.
 */
REX_GPU_XENOS_API bool GetResolveInfo(const XenosSettings& settings,
                                      const xenos::RegisterFile& regs, IPhysicalMemory& memory,
                                      u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                                      bool fixed_rg16_truncated_to_minus_1_to_1,
                                      bool fixed_rgba16_truncated_to_minus_1_to_1,
                                      ResolveRequest& info_out);

/**
 * Copies the float constants of a shader in the bitmap to its constant buffer, tightly packed, with
 * what reads out of the range of the file give after a whole file.
 *
 * @param destination Space for Shader::ConstantRegisterMap::float_count constants.
 */
REX_GPU_XENOS_API void CopyFloatConstants(const xenos::RegisterFile& regs,
                                          xenos::ShaderType shader_type,
                                          const u64 (&float_bitmap)[4], void* destination);

}  // namespace rex::gpu::draw_state
