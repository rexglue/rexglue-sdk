/**
 * @file        xenos/raster_state.h
 * @brief       Culling, depth bias, stencil and depth test rules from register values
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cmath>
#include <cstdint>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

namespace rex::gpu::draw_state {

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

/** Stencil reference value and masks of each face. */
struct StencilReferenceMasks {
  xenos::reg::RB_STENCILREFMASK front;
  xenos::reg::RB_STENCILREFMASK back;
};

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

/** The polygon offset of one face, in the units of the registers. */
struct PolygonOffset {
  f32 scale = 0.0f;
  f32 offset = 0.0f;
};

/**
 * Returns the polygon offset for hosts without separate front and back polygon offsets. The scale
 * is in 1/16 subpixels.
 *
 * @param mode PA_SU_SC_MODE_CNTL of the draw.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @param front The front offset registers, also used for points and lines.
 * @param back The back offset registers.
 * @return The offset.
 */
inline PolygonOffset GetPreferredFacePolygonOffset(xenos::reg::PA_SU_SC_MODE_CNTL mode,
                                                   bool primitive_polygonal, PolygonOffset front,
                                                   PolygonOffset back) {
  PolygonOffset result;
  if (primitive_polygonal) {
    if (mode.poly_offset_front_enable && !mode.cull_front) {
      result = front;
    }
    if (mode.poly_offset_back_enable && !mode.cull_back && result.scale == 0.0f &&
        result.offset == 0.0f) {
      result = back;
    }
  } else if (mode.poly_offset_para_enable) {
    result = front;
  }
  return result;
}

/**
 * Returns the rasterizer state of a draw.
 *
 * @param mode PA_SU_SC_MODE_CNTL of the draw.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @return The state.
 */
inline RasterizerState GetRasterizerState(xenos::reg::PA_SU_SC_MODE_CNTL mode,
                                          bool primitive_polygonal) {
  RasterizerState state{};
  state.front_polygon_type = xenos::PolygonType::kTriangles;
  state.back_polygon_type = xenos::PolygonType::kTriangles;
  if (!primitive_polygonal) {
    return state;
  }
  state.cull_front = mode.cull_front != 0;
  state.cull_back = mode.cull_back != 0;
  state.front_face_clockwise = mode.face != 0;
  if (mode.poly_mode == xenos::PolygonModeEnable::kDualMode) {
    if (!state.cull_front) {
      state.front_polygon_type = mode.polymode_front_ptype;
    }
    if (!state.cull_back) {
      state.back_polygon_type = mode.polymode_back_ptype;
    }
  }
  return state;
}

/**
 * Returns the stencil reference and masks of each face. A polygonal draw with a back face takes
 * the back values for it. With one face culled, the values of the drawn face go to both.
 *
 * @param front RB_STENCILREFMASK of the draw.
 * @param back RB_STENCILREFMASK_BF of the draw.
 * @param mode PA_SU_SC_MODE_CNTL of the draw.
 * @param primitive_polygonal IsPrimitivePolygonal of the draw.
 * @param normalized_depth_control From GetNormalizedDepthControl.
 * @param separate_back_face True when the host takes different values for the two faces.
 * @return The values.
 */
inline StencilReferenceMasks GetStencilReferenceMasks(
    xenos::reg::RB_STENCILREFMASK front, xenos::reg::RB_STENCILREFMASK back,
    xenos::reg::PA_SU_SC_MODE_CNTL mode, bool primitive_polygonal,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool separate_back_face) {
  StencilReferenceMasks masks{front, front};
  if (!primitive_polygonal || !normalized_depth_control.backface_enable) {
    return masks;
  }
  if (mode.cull_front) {
    masks = {back, back};
  } else if (!mode.cull_back && separate_back_face) {
    masks.back = back;
  }
  return masks;
}

/**
 * Returns the depth control with a depth test that always passes and writes nothing turned off.
 *
 * @param depth_control RB_DEPTHCONTROL of a draw with a depth target.
 * @return The normalized register.
 */
inline xenos::reg::RB_DEPTHCONTROL GetNormalizedDepthControl(
    xenos::reg::RB_DEPTHCONTROL depth_control) {
  if (depth_control.z_enable && !depth_control.z_write_enable &&
      depth_control.zfunc == xenos::CompareFunction::kAlways) {
    depth_control.z_enable = 0;
  }
  return depth_control;
}

}  // namespace rex::gpu::draw_state
