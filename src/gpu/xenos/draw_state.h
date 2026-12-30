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
#include "xenos/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/memory.h>
#include <rex/guest.h>

namespace rex::gpu {
class TextureCache;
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
 * True when the near, far and user clip planes clip the draw. Rectangle lists are drawn whole with
 * their depth clamped, as with PA_CL_CLIP_CNTL::clip_disable.
 */
inline bool IsClippedByPlanes(const xenos::RegisterFile& regs) {
  return !regs.Get<xenos::reg::PA_CL_CLIP_CNTL>().clip_disable &&
         regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type !=
             xenos::PrimitiveType::kRectangleList;
}

/** Returns the PA_CL_CLIP_CNTL::ucp_ena mask of the user clip planes that apply to the draw. */
inline u32 GetUserClipPlanes(const xenos::RegisterFile& regs) {
  return IsClippedByPlanes(regs) ? regs.Get<xenos::reg::PA_CL_CLIP_CNTL>().ucp_ena : 0;
}

/**
 * Returns the vertices of a quad list's quad in the order of a triangle strip that splits it like
 * the GPU, with the vertex that gives the flat color in both triangles: (v0, v1, v2) and
 * (v0, v2, v3), or (v0, v1, v3) and (v1, v2, v3) with PA_SU_SC_MODE_CNTL::provoking_vtx_last.
 */
constexpr std::array<u32, 4> GetQuadStripOrder(bool provoking_vertex_last) {
  return provoking_vertex_last ? std::array<u32, 4>{0, 1, 3, 2} : std::array<u32, 4>{1, 2, 0, 3};
}

/**
 * Returns the interpolators of interpolator_mask with a clear SQ_INTERPOLATOR_CNTL::param_shade
 * bit, or 0 for points, whose host vertices share the interpolators.
 */
inline u32 GetFlatInterpolators(const xenos::RegisterFile& regs, u32 interpolator_mask) {
  if (regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList) {
    return 0;
  }
  return interpolator_mask &
         ~static_cast<u32>(regs.Get<xenos::reg::SQ_INTERPOLATOR_CNTL>().param_shade);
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
inline bool IsVertexGenIndexWritten(const xenos::RegisterFile& regs,
                                    Shader::HostVertexShaderType host_vertex_shader_type) {
  return regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().gen_index_vtx &&
         !Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type);
}

/**
 * Whether the vertex shader divides its position by |W| for PA_SU_SC_MODE_CNTL::persp_corr_dis,
 * which only changes draws with interpolators.
 */
inline bool IsPerspectiveCorrectionDisabled(const xenos::RegisterFile& regs,
                                            u32 interpolator_mask) {
  return interpolator_mask && regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().persp_corr_dis;
}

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

/** Face culling, front face and polygon mode of a draw, from PA_SU_SC_MODE_CNTL. */
struct RasterizerState {
  /** cull_front, cull_back and front_face_clockwise are false for draws that are not polygonal. */
  bool cull_front;
  bool cull_back;
  bool front_face_clockwise;
  /** kTriangles for a culled face, without dual mode and for draws that are not polygonal. */
  xenos::PolygonType front_polygon_type;
  xenos::PolygonType back_polygon_type;
};

/**
 * Returns the rasterizer state of a draw.
 *
 * @param regs Registers of the draw.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @return The state.
 */
REX_GPU_XENOS_API RasterizerState GetRasterizerState(const xenos::RegisterFile& regs,
                                                     bool primitive_polygonal);

REX_GPU_XENOS_API xenos::reg::RB_DEPTHCONTROL GetNormalizedDepthControl(
    const xenos::RegisterFile& regs);

/** Stencil test function and operations of one face. */
struct StencilOpState {
  xenos::CompareFunction func;
  xenos::StencilOp fail_op;
  xenos::StencilOp depth_fail_op;
  xenos::StencilOp pass_op;
};

/** Depth and stencil tests and writes of a draw. */
struct DepthStencilState {
  /** kAlways with the depth test off. */
  xenos::CompareFunction depth_func;
  bool depth_write;
  bool stencil_enable;
  /** Zero with the stencil test off. back equals front without a separate back face. */
  StencilOpState front;
  StencilOpState back;
};

/**
 * Returns the depth and stencil state of a draw with a depth target.
 *
 * @param normalized_depth_control From GetNormalizedDepthControl.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @return The state.
 */
REX_GPU_XENOS_API DepthStencilState GetDepthStencilState(
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool primitive_polygonal);

/** Stencil reference value and masks of each face. */
struct StencilReferenceMasks {
  xenos::reg::RB_STENCILREFMASK front;
  xenos::reg::RB_STENCILREFMASK back;
};

/**
 * Returns the stencil reference and masks of each face. A polygonal draw with a back face takes
 * RB_STENCILREFMASK_BF for it. With one face culled, the values of the drawn face go to both.
 *
 * @param regs Registers of the draw.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @param normalized_depth_control From GetNormalizedDepthControl.
 * @param separate_back_face True when the host takes different values for the two faces.
 * @return The values.
 */
REX_GPU_XENOS_API StencilReferenceMasks GetStencilReferenceMasks(
    const xenos::RegisterFile& regs, bool primitive_polygonal,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool separate_back_face);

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
 */
REX_GPU_XENOS_API void GetPreferredFacePolygonOffset(const xenos::RegisterFile& regs,
                                                     bool primitive_polygonal, f32& scale_out,
                                                     f32& offset_out);

/** Depth bias of a draw on a host with the Direct3D 10 depth bias. */
struct D3D10DepthBias {
  /** Integer bias in units of the depth format. */
  i32 constant = 0;
  /** Slope scale in pixels, before resolution scaling. */
  f32 slope_scaled = 0.0f;
};

/**
 * Returns the polygon offset that moves the host viewport depth range with
 * OffsetFloat24ViewportDepth instead of the constant depth bias of the host, or 0.
 *
 * The bias unit of a float32 depth buffer shrinks with the depth, and the guest offset does not.
 * Negative offsets keep the host bias, as the range can't go below 0.
 *
 * @param normalized_depth_control Normalized RB_DEPTHCONTROL.
 * @param pixel_shader_writes_depth True when the pixel shader writes depth, which has no offset.
 */
REX_GPU_XENOS_API f32 GetFloat24ViewportPolygonOffset(
    const xenos::RegisterFile& regs, bool primitive_polygonal,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool pixel_shader_writes_depth);

/**
 * Returns the depth bias of a draw from its preferred face polygon offset, without the constant
 * part when GetFloat24ViewportPolygonOffset returns it.
 */
REX_GPU_XENOS_API D3D10DepthBias GetD3D10DepthBias(
    const xenos::RegisterFile& regs, bool primitive_polygonal,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool pixel_shader_writes_depth);

inline bool IsCoverageAlphaDependent(xenos::reg::RB_COLORCONTROL rb_colorcontrol) {
  return (rb_colorcontrol.alpha_test_enable &&
          rb_colorcontrol.alpha_func != xenos::CompareFunction::kAlways) ||
         rb_colorcontrol.alpha_to_mask_enable;
}

/** Depth and stencil declarations of a pixel shader translated for host render targets. */
// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class PixelShaderDepthStencilMode : u32 {
  kNoModifiers,
  /**
   * Forces early depth and stencil tests when alpha test and alpha to coverage are disabled.
   * Ignored when the shader blocks early Z writes.
   */
  kEarlyHint,
  /**
   * Converts depth to 20e4, rounding toward zero, for invariance when the guest reuploads a
   * resolved depth buffer to EDRAM. MSAA needs per sample depth, so the shader runs at sample
   * frequency. Viewport depth bounds must be snapped to float24.
   */
  kFloat24Truncating,
  /** As kFloat24Truncating, but rounds to nearest with ties up and always writes the depth. */
  kFloat24Rounding,
};

/** Returns the depth and stencil declarations a pixel shader needs for host render targets. */
inline PixelShaderDepthStencilMode GetPixelShaderDepthStencilMode(
    const xenos::RegisterFile& regs, const Shader& shader,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool float24_converted_in_pixel_shader,
    bool float24_rounded) {
  if (float24_converted_in_pixel_shader && normalized_depth_control.z_enable &&
      regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format ==
          xenos::DepthRenderTargetFormat::kD24FS8) {
    return float24_rounded ? PixelShaderDepthStencilMode::kFloat24Rounding
                           : PixelShaderDepthStencilMode::kFloat24Truncating;
  }
  if (shader.IsImplicitEarlyZWriteAllowed() &&
      (!shader.IsColorTargetWritten(0) ||
       !IsCoverageAlphaDependent(regs.Get<xenos::reg::RB_COLORCONTROL>()))) {
    return PixelShaderDepthStencilMode::kEarlyHint;
  }
  return PixelShaderDepthStencilMode::kNoModifiers;
}

/**
 * Reports whether the pixel shader is needed. Callers check IsRasterizationPotentiallyDone first.
 *
 * @param shader Pixel shader with analyzed ucode.
 * @param include_memory_export False to ignore memexport as a side effect.
 */
REX_GPU_XENOS_API bool IsPixelShaderRequiredWithRasterization(const Shader& shader,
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
 */
REX_GPU_XENOS_API void GetHostViewport(const XenosSettings& settings,
                                       const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
                                       u32 draw_resolution_scale_y, bool origin_bottom_left,
                                       u32 x_max, u32 y_max, bool allow_reverse_z,
                                       xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                       bool convert_z_to_float24, bool full_float24_in_0_to_1,
                                       bool pixel_shader_writes_depth,
                                       HostViewport& viewport_info_out);

/**
 * Adds a guest float24 polygon offset to the depth range of a host viewport that stores guest
 * [0, 1] as [0, 0.5]. The range stays within [0, 1] of the host.
 *
 * The guest clamps the sum to 1. The host does so only when the whole range is past it. In a range
 * partly past it, host render targets store up to 1 plus the offset.
 *
 * @param polygon_offset GetFloat24ViewportPolygonOffset of the draw.
 * @param convert_z_to_float24 True to round the depth bounds to float24.
 */
REX_GPU_XENOS_API void OffsetFloat24ViewportDepth(f32 polygon_offset, bool convert_z_to_float24,
                                                  HostViewport& viewport);

/** Every input GetHostViewport reads. A missing field makes a cached host viewport stale. */
struct REX_GPU_XENOS_API HostViewportKey {
  static constexpr u32 kHalfPixelOffset = 1u << 0;
  static constexpr u32 kOriginBottomLeft = 1u << 1;
  static constexpr u32 kAllowReverseZ = 1u << 2;
  static constexpr u32 kConvertZToFloat24 = 1u << 3;
  static constexpr u32 kFullFloat24In0To1 = 1u << 4;
  static constexpr u32 kPixelShaderWritesDepth = 1u << 5;
  static constexpr u32 kZEnable = 1u << 6;

  u32 pa_cl_clip_cntl;
  u32 pa_cl_vte_cntl;
  u32 pa_su_sc_mode_cntl;
  u32 pa_su_vtx_cntl;
  u32 pa_sc_window_offset;
  /** PA_CL_VPORT_XSCALE, XOFFSET, YSCALE, YOFFSET, ZSCALE and ZOFFSET. */
  u32 vport[6];
  /** RB_DEPTH_INFO.depth_format alone. */
  u32 depth_format;
  u32 draw_resolution_scale_x;
  u32 draw_resolution_scale_y;
  u32 x_max;
  u32 y_max;
  u32 flags;

  bool operator==(const HostViewportKey&) const = default;
};

/**
 * Returns the key of the host viewport that GetHostViewport computes from the same arguments.
 *
 * @param half_pixel_offset The value of the half_pixel_offset setting.
 */
REX_GPU_XENOS_API HostViewportKey MakeHostViewportKey(
    bool half_pixel_offset, const xenos::RegisterFile& regs, u32 draw_resolution_scale_x,
    u32 draw_resolution_scale_y, bool origin_bottom_left, u32 x_max, u32 y_max,
    bool allow_reverse_z, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    bool convert_z_to_float24, bool full_float24_in_0_to_1, bool pixel_shader_writes_depth);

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
           bool full_float24_in_0_to_1, bool pixel_shader_writes_depth, HostViewport& viewport_out);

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
 */
REX_GPU_XENOS_API void GetScissor(const xenos::RegisterFile& regs, Scissor& scissor_out,
                                  bool clamp_to_surface_pitch = true);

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
   * Render targets of color or alpha whose source alpha reaches the pre-multiply divided by 32,
   * as a 16-bit fixed host render target stores it, so it is multiplied by alpha * 32.
   */
  u32 fixed16_scaled = 0;
};

/**
 * Returns GetMinMaxSourceAlphaPremultiply of the render targets the draw writes, with a bit only
 * where the color or the alpha is written.
 *
 * @param normalized_color_mask The draw's color mask from GetNormalizedColorMask.
 * @param rg16_remapped Whether k_16_16 host render targets take the divide by 32.
 * @param rgba16_remapped Whether k_16_16_16_16 host render targets take the divide by 32.
 */
REX_GPU_XENOS_API MinMaxSourceAlphaPremultiplyMasks
GetMinMaxSourceAlphaPremultiplyMasks(const xenos::RegisterFile& regs, u32 normalized_color_mask,
                                     bool rg16_remapped = false, bool rgba16_remapped = false);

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
 * Returns the factor as the alpha slot reads it. The color factors read the alpha, and the constant
 * alpha is the constant color. Undefined values are returned unchanged.
 */
constexpr xenos::BlendFactor GetAlphaSlotFactor(xenos::BlendFactor factor) {
  switch (factor) {
    case xenos::BlendFactor::kSrcColor:
      return xenos::BlendFactor::kSrcAlpha;
    case xenos::BlendFactor::kOneMinusSrcColor:
      return xenos::BlendFactor::kOneMinusSrcAlpha;
    case xenos::BlendFactor::kDstColor:
      return xenos::BlendFactor::kDstAlpha;
    case xenos::BlendFactor::kOneMinusDstColor:
      return xenos::BlendFactor::kOneMinusDstAlpha;
    case xenos::BlendFactor::kConstantAlpha:
      return xenos::BlendFactor::kConstantColor;
    case xenos::BlendFactor::kOneMinusConstantAlpha:
      return xenos::BlendFactor::kOneMinusConstantColor;
    default:
      return factor;
  }
}

/**
 * Returns whether RT0's blend should take its source factors from a second pixel shader output
 * (dual-source blending). Host render targets store 16-bit fixed colors divided by 32 (the -32 to
 * 32 range in a -1 to 1 one), which also divides the source the blend factors read. Only RT0 may
 * be written, as dual-source blending allows one render target.
 *
 * @param rg16_remapped Whether k_16_16 host render targets take the divide by 32.
 * @param rgba16_remapped Whether k_16_16_16_16 host render targets take the divide by 32.
 */
REX_GPU_XENOS_API bool IsRT0DualSourceBlendRequired(const xenos::RegisterFile& regs,
                                                    u32 pixel_shader_writes_color_targets,
                                                    bool rg16_remapped, bool rgba16_remapped);

/** What the pixel shader outputs for RT0 with dual-source blending. */
// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class RT0DualSource : u32 {
  /** No second output. */
  kNone,
  /** The source times 32 at the second output, from IsRT0DualSourceBlendRequired. */
  kTimes32,
  /**
   * From GetAlpha2BitOutputs. The alpha is GetAlphaSquare2Bit, a source with its SRC_ALPHA factor,
   * and the second output has the source for the color factors.
   */
  kAlphaSquare,
  /** From GetAlpha2BitOutputs. As kAlphaSquare, with GetAlpha2Bit for a factor of ONE. */
  kAlphaOne,
};

/** Whether the first output has the alpha with its source factor. */
constexpr bool IsAlphaDualSource(RT0DualSource source) {
  return source == RT0DualSource::kAlphaSquare || source == RT0DualSource::kAlphaOne;
}

/**
 * The formats with a 2 bit alpha. k_2_10_10_10 and k_2_10_10_10_FLOAT blend with the source alpha
 * rounded to 2 bits. The others blend with 10 bits.
 */
constexpr bool IsAlpha2BitFormat(xenos::ColorRenderTargetFormat format) {
  return format == xenos::ColorRenderTargetFormat::k_2_10_10_10 ||
         format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
         format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10 ||
         format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16;
}

/** Whether the console cuts the alpha of the format from 10 bits to 2 when it stores it. */
constexpr bool IsAlphaCutFrom10Bit(xenos::ColorRenderTargetFormat format) {
  return format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10 ||
         format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16;
}

/** The outputs of the pixel shader for host render targets with a 2 bit alpha. */
struct Alpha2BitOutputs {
  /**
   * Render targets (bit i for RT i) with GetAlpha2Bit in place of the source alpha, in the second
   * output with RT0DualSource::kAlphaSquare.
   */
  u32 targets = 0;
  /** Whether the outputs are for IsAlphaCutFrom10Bit formats. */
  bool is_cut = false;
  RT0DualSource rt0_dual_source = RT0DualSource::kNone;
};

/**
 * Returns the outputs for the blends of 2_10_10_10 formats that read the source alpha with ADD, as
 * SRC_ALPHA with ONE_MINUS_SRC_ALPHA, ZERO or ONE, or ONE with ONE_MINUS_SRC_ALPHA, and for the
 * alpha the IsAlphaCutFrom10Bit formats store without blending. Draws with other operations or
 * factors that read the source alpha of these formats have unchanged outputs.
 *
 * @param pixel_shader_writes_color_targets Bit mask of color targets written by the pixel shader.
 * @param dual_source_supported Whether the host has dual-source blending.
 */
REX_GPU_XENOS_API Alpha2BitOutputs GetAlpha2BitOutputs(const xenos::RegisterFile& regs,
                                                       u32 pixel_shader_writes_color_targets,
                                                       bool dual_source_supported);

/** The source alpha with the 2 bits the console has for it. */
constexpr f32 GetAlpha2Bit(bool is_cut, f32 source_alpha) {
  const f32 alpha = source_alpha > 0.0f ? std::min(source_alpha, 1.0f) : 0.0f;
  const u32 code =
      static_cast<u32>(is_cut ? alpha * (1023.0f / 256.0f) + (0.5f / 256.0f) : alpha * 3.0f + 0.5f);
  return static_cast<f32>(code) * (1.0f / 3.0f);
}

/**
 * The 2 bit source alpha multiplied by itself, the weight and the value of the source in a blend
 * with SRC_ALPHA and ONE_MINUS_SRC_ALPHA.
 *
 * For the formats that are not cut, weight + dest * (1 - weight) rounds to the 2 bit alpha the
 * console stores. For the others it does for a stored 0. The console cuts the other results from 10
 * bits, and 5 to 14 percent of the source alphas give the next 2 bit alpha.
 */
constexpr f32 GetAlphaSquare2Bit(bool is_cut, f32 source_alpha) {
  if (is_cut) {
    const f32 alpha = source_alpha > 0.0f ? std::min(source_alpha, 1.0f) : 0.0f;
    // The 2 highest bits of a 10 bit product.
    const u32 code = static_cast<u32>(alpha * alpha * (1023.0f / 256.0f));
    return static_cast<f32>(code) * (1.0f / 3.0f);
  }
  const f32 code = source_alpha * 3.0f + 0.5f;
  return code >= 3.0f ? 1.0f : (code >= 2.0f ? 1.0f / 3.0f : 0.0f);
}

/** The factors of a host alpha blend for the outputs of GetAlpha2BitOutputs. */
struct Alpha2BitBlendFactors {
  /** The factor of the guest if not set, as in dest. */
  std::optional<xenos::BlendFactor> source;
  /** ONE_MINUS_SRC_ALPHA reads the first output. */
  std::optional<xenos::BlendFactor> dest;
};

/**
 * Returns the alpha factors to replace for a render target.
 *
 * @param rt0_dual_source RT0DualSource::kNone for the other render targets.
 * @param is_alpha_2bit Whether the target is in Alpha2BitOutputs::targets.
 * @param format The guest format or the storage format of the target.
 * @param dest_inverse_source_alpha Whether the guest factor is ONE_MINUS_SRC_ALPHA.
 */
constexpr Alpha2BitBlendFactors GetAlpha2BitBlendFactors(RT0DualSource rt0_dual_source,
                                                         bool is_alpha_2bit,
                                                         xenos::ColorRenderTargetFormat format,
                                                         bool dest_inverse_source_alpha) {
  Alpha2BitBlendFactors factors;
  // The host clamps the sum to 1 in this format alone. The float formats have a host alpha of 16
  // bits that a sum with ONE takes above 1.
  const bool is_clamped =
      xenos::GetStorageColorFormat(format) == xenos::ColorRenderTargetFormat::k_2_10_10_10;
  if (IsAlphaDualSource(rt0_dual_source)) {
    factors.source = xenos::BlendFactor::kOne;
    if (dest_inverse_source_alpha) {
      factors.dest = rt0_dual_source == RT0DualSource::kAlphaOne && is_clamped
                         ? xenos::BlendFactor::kOne
                         : xenos::BlendFactor::kOneMinusSrcAlpha;
    }
  } else if (is_alpha_2bit && dest_inverse_source_alpha && is_clamped) {
    factors.dest = xenos::BlendFactor::kOne;
  }
  return factors;
}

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
 * Returns the control points of a host patch, read from the guest indices: the vertices of a
 * primitive, the index of a patch, or the edge factors of an adaptive patch.
 *
 * @return 0 when the domain is not drawn with the mode.
 */
constexpr u32 GetTessellationInputControlPointCount(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  switch (tessellation_mode) {
    case xenos::TessellationMode::kDiscrete:
    case xenos::TessellationMode::kContinuous:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainCPIndexed:
          return 2;
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return 3;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return 4;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 1;
        default:
          return 0;
      }
    case xenos::TessellationMode::kAdaptive:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 3;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 4;
        default:
          return 0;
      }
    default:
      return 0;
  }
}

/** Host tessellation factor range (segments per edge) for the guest levels. */
struct HostTessellationFactorRange {
  f32 min;
  f32 max;
};

/** Returns the host factor range from VGT_HOS_MIN/MAX_TESS_LEVEL, offset by 1.0. */
REX_GPU_XENOS_API HostTessellationFactorRange
GetHostTessellationFactorRange(const xenos::RegisterFile& regs);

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

/** The multiplier and the offset of an alpha before a cut to the 2 bits of the render target. */
struct AlphaStoreScale {
  f32 scale = 3.0f;
  f32 offset = 0.5f;
};

/**
 * Returns the scale for an interlock store of a 2 bit alpha with
 * InterlockPixelShaderSpecialization::alpha_2bit. The console adds 10 bit products and cuts the sum
 * in a blend.
 */
constexpr AlphaStoreScale GetAlphaStoreScale(xenos::ColorRenderTargetFormat format,
                                             bool is_blended) {
  if (!is_blended) {
    return IsAlphaCutFrom10Bit(format) ? AlphaStoreScale{1023.0f / 256.0f, 0.5f / 256.0f}
                                       : AlphaStoreScale{};
  }
  // This format has 1024 steps to 1. The scale is below 4 to hold the 2 bits.
  return format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16
             ? AlphaStoreScale{3.9995f, 0.0004f}
             : AlphaStoreScale{1023.0f / 256.0f, 0.0f};
}

/** Render targets 0 to this count - 1 can have a format fixed at translation. */
constexpr u32 kInterlockSpecializedRenderTargets = 3;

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
  /**
   * The render targets of color_formats with a 2 bit alpha blend and store it as the console does,
   * for the draws of GetAlpha2BitOutputs. Render target 3 is not specialized and does not count.
   */
  bool alpha_2bit = false;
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
 * @param shader Shader with analyzed ucode.
 * @param ranges_out Receives the ranges, extended in place when the base address repeats, with the
 *                   bases masked to physical memory.
 */
REX_GPU_XENOS_API void AddMemExportRanges(const xenos::RegisterFile& regs, const Shader& shader,
                                          std::vector<MemExportRange>& ranges_out);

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
 * skipped memexport draw loses guest memory writes that are not redone, so the pipeline of a
 * memexporting shader is created at the draw. So is the pipeline of a draw with a skipped render
 * target transfer, to prevent stale contents in the target. Needs analyzed ucode.
 *
 * @param vertex_shader The vertex shader of the pipeline.
 * @param pixel_shader The pixel shader of the pipeline, or null.
 * @param transfer_skipped True when the draw has to run as a render target transfer was skipped.
 * @return True when no shader of the pipeline writes eM and no transfer was skipped.
 */
inline bool IsAsyncPipelineCreationAllowed(const Shader& vertex_shader, const Shader* pixel_shader,
                                           bool transfer_skipped) {
  return !transfer_skipped && !vertex_shader.GetMemExportEMWritten() &&
         !(pixel_shader && pixel_shader->GetMemExportEMWritten());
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
inline bool IsMemExportIndexSnapshotRequired(u32 index_base_bytes, u32 index_size_bytes,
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
  };
  ResolveEDRAMLayout() : packed(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(packed)); }
};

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
    /** True for xenos::CopyCommand::kConvert. */
    u32 is_copy_command_convert : 1;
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

  kCount,
  kUnknown = kCount,
};

struct REX_GPU_XENOS_API ResolveCopyShaderTraits {
  const char* debug_name;
  /**
   * True when the EDRAM source is bound as a raw buffer (ByteAddressBuffer in Direct3D). Hosts
   * without raw buffers use a typed buffer with source_bpe_log2 byte elements instead.
   */
  bool source_is_raw;
  /** Log2 of bytes per element of the EDRAM buffer type bound to the shader, at least 2. */
  u32 source_bpe_log2;
  /**
   * Log2 of bytes per element of the destination buffer type bound to the shader. At least 2
   * because the 128 megatexel minimum on Direct3D 10+ prevents binding the entire shared memory
   * buffer with smaller elements (D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP).
   */
  u32 dest_bpe_log2;
  /** Log2 of the pixel count in a thread group along X and Y, 64 threads per group preferred. */
  u32 group_size_x_log2, group_size_y_log2;
};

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

  /** The clear shaders always write to a uint4 view of EDRAM. */
  u32 rb_depth_clear;
  u32 rb_color_clear;
  u32 rb_color_clear_lo;

  bool IsCopyingDepth() const {
    return rb_copy_control.copy_src_select >= xenos::kMaxColorRenderTargets;
  }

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

/** How a host color target takes the 16 and 32 bit components of a guest clear value. */
enum class ClearComponentType : u8 { kUint, kFloat, kSnorm };

struct ResolveColorClearValue {
  /** float32 bits, or the integers when is_uint. */
  std::array<u32, 4> bits;
  bool is_uint;
};

/**
 * Returns the clear value of a color resolve in the components of a host color target.
 *
 * @param format Format of the guest render target.
 * @param clear_value Packed value from ResolveRequest::GetColorClearValue.
 * @param type Ignored for 8, 10 and 7e3 formats. A 32 bit format with another type than kUint
 *     keeps the guest bits.
 * @return The components, zero for the ones the format lacks.
 */
REX_GPU_XENOS_API ResolveColorClearValue GetResolveColorClearValue(
    xenos::ColorRenderTargetFormat format, u64 clear_value, ClearComponentType type);

struct ResolveDepthClearValue {
  /** Host depth, with 20e4 remapped from [0, 2) to [0, 1). */
  f32 depth;
  u32 stencil;
};

/**
 * Returns the clear value of a depth resolve.
 *
 * @param format Format of the guest depth buffer.
 * @param clear_value Guest depth clear value, with the stencil in its low 8 bits.
 */
REX_GPU_XENOS_API ResolveDepthClearValue
GetResolveDepthClearValue(xenos::DepthRenderTargetFormat format, u64 clear_value);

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

/** What UpdateSystemConstants reads besides the registers and the textures of a draw. */
struct SystemConstantInputs {
  const HostViewport& viewport;
  xenos::reg::RB_DEPTHCONTROL normalized_depth_control;
  u32 normalized_color_mask;
  u32 used_texture_mask;
  u32 stacked_fetch_texture_mask;
  u32 line_loop_closing_index;
  bool primitive_polygonal;
  bool pixel_shader_interlock;
  bool gamma_render_target_as_unorm16;
  bool fixed_rg16_truncated;
  bool fixed_rgba16_truncated;
  /** True when the shader swizzles the sampled value, so layer borders use host channels. */
  bool swizzle_layer_borders_to_host;
  /** True when the constants in use by the host include the layer border colors. */
  bool layer_borders_uploaded;
};

struct SystemConstantResult {
  /** The flags both translators have, in the bits of the translator of the constants. */
  u32 flags;
  /** True when a written constant changed or the layer border colors have to be uploaded. */
  bool dirty;
  /** False when depth and stencil are off or alias a written color render target. */
  bool depth_stencil_enabled;
  bool layer_borders_used;
};

/**
 * Writes the system constants both translators have. The flags, and the constants only one
 * translator has or derives its own way, are left to the caller.
 *
 * Instantiated for the SystemConstants of DXBCShaderTranslator and SPIRVShaderTranslator.
 */
template <typename SystemConstants>
REX_GPU_XENOS_API SystemConstantResult UpdateSystemConstants(const xenos::RegisterFile& regs,
                                                             const SystemConstantInputs& inputs,
                                                             const TextureCache& textures,
                                                             SystemConstants& constants);

}  // namespace rex::gpu::draw_state
