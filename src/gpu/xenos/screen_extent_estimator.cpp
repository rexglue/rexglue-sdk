/**
 * @file        gpu/xenos/screen_extent_estimator.cpp
 * @brief       Bounds of draws for screen extent reports.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include "gpu/xenos/screen_extent_estimator.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <utility>

#include <rex/platform/perf.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/physical_memory.h"

namespace rex::gpu {

namespace {

/** Collects the position, the point size and the kill flag of one vertex. */
class VertexSink final : public ShaderInterpreter::ExportSink {
 public:
  void Export(xenos::ucode::ExportRegister export_register, const f32* value,
              u32 value_mask) override {
    if (export_register == xenos::ucode::ExportRegister::kVSPosition) {
      for (u32 i = 0; i < 4; ++i) {
        if (value_mask & (1u << i)) {
          position[i] = value[i];
        }
      }
      position_mask |= value_mask;
    } else if (export_register == xenos::ucode::ExportRegister::kVSPointSizeEdgeFlagKillVertex) {
      if (value_mask & 0b0001) {
        point_size = value[0];
      }
      if (value_mask & 0b0100) {
        killed = (std::bit_cast<u32>(value[2]) & ~(u32{1} << 31)) != 0;
      }
    }
  }

  std::array<f32, 4> position = {};
  u32 position_mask = 0;
  std::optional<f32> point_size;
  bool killed = false;
};

/** Window coordinates of clip space XYZ divided by W. */
struct ViewportTransform {
  explicit ViewportTransform(const xenos::RegisterFile& regs) {
    const auto vte = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
    const auto get = [&](bool enabled, xenos::Register reg, f32 otherwise) {
      return enabled ? regs.Get<f32>(reg) : otherwise;
    };
    scale = {get(vte.vport_x_scale_ena, xenos::Register::PA_CL_VPORT_XSCALE, 1.0f),
             get(vte.vport_y_scale_ena, xenos::Register::PA_CL_VPORT_YSCALE, 1.0f),
             get(vte.vport_z_scale_ena, xenos::Register::PA_CL_VPORT_ZSCALE, 1.0f)};
    offset = {get(vte.vport_x_offset_ena, xenos::Register::PA_CL_VPORT_XOFFSET, 0.0f),
              get(vte.vport_y_offset_ena, xenos::Register::PA_CL_VPORT_YOFFSET, 0.0f),
              get(vte.vport_z_offset_ena, xenos::Register::PA_CL_VPORT_ZOFFSET, 0.0f)};
    if (regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
      const auto window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
      offset[0] += static_cast<f32>(window_offset.window_x_offset);
      offset[1] += static_cast<f32>(window_offset.window_y_offset);
    }
    if (regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero) {
      offset[0] += 0.5f;
      offset[1] += 0.5f;
    }
  }

  std::array<f32, 3> scale;
  std::array<f32, 3> offset;
};

/** Whether Z in the report cannot be told from the vertices: an offset, or a float depth buffer. */
bool IsDepthUnknown(const xenos::RegisterFile& regs) {
  const auto mode = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  return mode.poly_offset_front_enable || mode.poly_offset_back_enable ||
         mode.poly_offset_para_enable ||
         regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format !=
             xenos::DepthRenderTargetFormat::kD24S8;
}

/** Pixels around the vertices that lines, and polygons drawn as lines or points, cover. */
std::array<f32, 2> GetPrimitiveRadius(const xenos::RegisterFile& regs,
                                      xenos::PrimitiveType primitive_type,
                                      const draw_state::PointSizeConstants& point_size) {
  const bool polygon_mode =
      regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().poly_mode == xenos::PolygonModeEnable::kDualMode;
  const bool line = primitive_type == xenos::PrimitiveType::kLineList ||
                    primitive_type == xenos::PrimitiveType::kLineStrip ||
                    primitive_type == xenos::PrimitiveType::kLineLoop;
  if (!line && !polygon_mode) {
    return {0.0f, 0.0f};
  }
  // Half the width in 12.4 fixed point, for lines of a pixel or more.
  const f32 line_radius =
      std::max(0.5f, static_cast<f32>(regs[xenos::Register::PA_SU_LINE_CNTL] & 0xFFFF) / 16.0f);
  std::array<f32, 2> radius = {line_radius, line_radius};
  if (polygon_mode) {
    for (size_t i = 0; i < 2; ++i) {
      radius[i] = std::max(radius[i], 0.5f * point_size.constant_diameter[i]);
    }
  }
  return radius;
}

/** The fourth corner of a rectangle, across its longest edge. */
std::array<f32, 3> GetRectangleCorner(const std::array<std::array<f32, 3>, 3>& corners) {
  size_t opposite = 0;
  f32 longest = -1.0f;
  for (size_t i = 0; i < 3; ++i) {
    const std::array<f32, 3>& a = corners[(i + 1) % 3];
    const std::array<f32, 3>& b = corners[(i + 2) % 3];
    const f32 length = (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]);
    if (length > longest) {
      longest = length;
      opposite = i;
    }
  }
  std::array<f32, 3> corner;
  for (size_t i = 0; i < 3; ++i) {
    corner[i] =
        corners[(opposite + 1) % 3][i] + corners[(opposite + 2) % 3][i] - corners[opposite][i];
  }
  return corner;
}

}  // namespace

ScreenExtentBox ScreenExtentEstimator::GetDrawRegion(const xenos::RegisterFile& regs) {
  ScreenExtentBox region = ScreenExtentBox::Full();
  const ViewportTransform viewport(regs);
  const auto vte = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  // The clip volume bounds the window position only with XY to divide and W given as W.
  if (!regs.Get<xenos::reg::PA_CL_CLIP_CNTL>().clip_disable && !vte.vtx_xy_fmt && vte.vtx_w0_fmt) {
    constexpr xenos::Register kGuardBand[] = {xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ,
                                              xenos::Register::PA_CL_GB_VERT_CLIP_ADJ};
    for (size_t i = 0; i < 2; ++i) {
      // X and Y are clipped at the guard band, not at the viewport.
      const f32 radius = std::abs(viewport.scale[i]) * std::max(1.0f, regs.Get<f32>(kGuardBand[i]));
      if (std::isfinite(radius) && std::isfinite(viewport.offset[i])) {
        region.min[i] = std::max(region.min[i], viewport.offset[i] - radius);
        region.max[i] = std::min(region.max[i], viewport.offset[i] + radius);
      }
    }
  }
  // Direct3D sets the register up, with extents before the surface clip by default.
  const auto bc_control = regs.Get<xenos::reg::RB_BC_CONTROL>();
  if (bc_control.value && bc_control.screen_ext_method != xenos::ScreenExtentMethod::kPrimitives) {
    draw_state::Scissor scissor;
    draw_state::GetScissor(regs, scissor, false);
    for (size_t i = 0; i < 2; ++i) {
      region.min[i] = std::max(region.min[i], static_cast<f32>(scissor.offset[i]));
      region.max[i] =
          std::min(region.max[i], static_cast<f32>(scissor.offset[i] + scissor.extent[i]));
    }
  }
  return region;
}

ScreenExtentBox ScreenExtentEstimator::Estimate(const Shader* vertex_shader,
                                                bool point_size_by_export_mode,
                                                u32& instructions_left) {
  const xenos::RegisterFile& regs = register_file_;
  const auto initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  if (!initiator.num_indices) {
    return {};
  }
  const ScreenExtentBox region = GetDrawRegion(regs);
  if (region.IsEmpty()) {
    return {};
  }
  const bool tessellated = xenos::IsMajorModeExplicit(initiator.major_mode, initiator.prim_type) &&
                           regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                               xenos::VGTOutputPath::kTessellationEnable;
  if (!vertex_shader || !vertex_shader->IsUcodeAnalyzed() ||
      !ShaderInterpreter::CanInterpretShader(*vertex_shader) || tessellated ||
      (initiator.source_select != xenos::SourceSelect::kDMA &&
       initiator.source_select != xenos::SourceSelect::kAutoIndex) ||
      (initiator.source_select == xenos::SourceSelect::kAutoIndex &&
       u64{initiator.num_indices} * GetVertexCost(*vertex_shader) > instructions_left)) {
    return region;
  }
  ScreenExtentBox box;
  if (!IncludeVertices(*vertex_shader, point_size_by_export_mode, instructions_left, box)) {
    return region;
  }
  if (IsDepthUnknown(regs)) {
    box.min[2] = 0.0f;
    box.max[2] = 1.0f;
  } else {
    // Depth is clamped to its range, not culled, as depth clipping can be off.
    box.min[2] = std::clamp(box.min[2], 0.0f, 1.0f);
    box.max[2] = std::clamp(box.max[2], 0.0f, 1.0f);
  }
  box.Intersect(region);
  return box;
}

bool ScreenExtentEstimator::IncludeVertices(const Shader& vertex_shader,
                                            bool point_size_by_export_mode, u32& instructions_left,
                                            ScreenExtentBox& box) {
  const xenos::RegisterFile& regs = register_file_;
  const auto initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  const auto dma_size = regs.Get<xenos::reg::VGT_DMA_SIZE>();
  const bool indexed = initiator.source_select == xenos::SourceSelect::kDMA;
  const bool index_16 = initiator.index_size == xenos::IndexFormat::kInt16;
  xenos::Endian index_endian = dma_size.swap_mode;
  const u8* indices = nullptr;
  if (indexed) {
    if (index_16) {
      // Index endianness is handled as in the PrimitiveProcessor.
      if (index_endian == xenos::Endian::k8in32) {
        index_endian = xenos::Endian::k8in16;
      } else if (index_endian == xenos::Endian::k16in32) {
        index_endian = xenos::Endian::kNone;
      }
    }
    const u32 index_size = index_16 ? sizeof(u16) : sizeof(u32);
    indices = GetPhysicalForRead(
        physical_memory_, regs[xenos::Register::VGT_DMA_BASE] & ~(index_size - 1),
        std::min<u32>(dma_size.num_words, initiator.num_indices) * index_size);
    if (!indices) {
      return false;
    }
  }
  const auto mode = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  const u32 reset_index = regs.Get<xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
  const u32 index_offset = regs.Get<xenos::reg::VGT_INDX_OFFSET>().indx_offset;
  const u32 min_index = regs.Get<xenos::reg::VGT_MIN_VTX_INDX>().min_indx;
  const u32 max_index = regs.Get<xenos::reg::VGT_MAX_VTX_INDX>().max_indx;
  const auto vte = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  const bool kill_or = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>().vtx_kill_or;
  const ViewportTransform viewport(regs);
  const draw_state::PointSizeConstants point_size =
      draw_state::GetPointSizeConstants(regs, point_size_by_export_mode);
  const bool points = initiator.prim_type == xenos::PrimitiveType::kPointList;
  const bool rectangles = initiator.prim_type == xenos::PrimitiveType::kRectangleList;
  const std::array<f32, 2> primitive_radius =
      GetPrimitiveRadius(regs, initiator.prim_type, point_size);

  shader_interpreter_.SetShader(vertex_shader);
  VertexSink sink;
  shader_interpreter_.SetExportSink(&sink);
  std::array<std::array<f32, 3>, 3> rectangle;
  u32 rectangle_corners = 0;
  const u32 vertex_cost = GetVertexCost(vertex_shader);
  [[maybe_unused]] const u32 instructions_before = instructions_left;
  bool known = true;
  recent_vertices_.fill(UINT32_MAX);
  for (u32 i = 0; i < initiator.num_indices && known; ++i) {
    u32 vertex_index = i;
    if (indexed) {
      if (i >= dma_size.num_words) {
        vertex_index = 0;
      } else if (index_16) {
        vertex_index = reinterpret_cast<const u16*>(indices)[i];
      } else {
        vertex_index = reinterpret_cast<const u32*>(indices)[i];
      }
      vertex_index = xenos::GPUSwap(vertex_index, index_endian) & 0xFFFFFF;
      if (mode.multi_prim_ib_ena && vertex_index == reset_index) {
        rectangle_corners = 0;
        continue;
      }
    }
    vertex_index =
        std::min(max_index, std::max(min_index, (vertex_index + index_offset) & 0xFFFFFF));
    // The corners of a rectangle are taken together.
    if (!rectangles) {
      u32& recent_vertex = recent_vertices_[vertex_index % recent_vertices_.size()];
      if (recent_vertex == vertex_index) {
        continue;
      }
      recent_vertex = vertex_index;
    }
    if (instructions_left < vertex_cost) {
      known = false;
      break;
    }
    instructions_left -= vertex_cost;

    sink = {};
    shader_interpreter_.GetTempRegisters()[0] = static_cast<f32>(vertex_index);
    shader_interpreter_.Execute();

    // A killed vertex drops its primitives in this mode. Otherwise they stay if any vertex does.
    if (sink.killed && kill_or && !rectangles) {
      continue;
    }
    if (sink.position_mask != 0b1111) {
      known = false;
      break;
    }
    // W0 is W or its reciprocal. A vertex behind the camera has no window position.
    const f32 reciprocal_w = vte.vtx_w0_fmt ? 1.0f / sink.position[3] : sink.position[3];
    if ((!vte.vtx_xy_fmt || !vte.vtx_z_fmt) && !(reciprocal_w > 0.0f)) {
      known = false;
      break;
    }
    std::array<f32, 3> window;
    for (size_t axis = 0; axis < 3; ++axis) {
      const bool divided = axis < 2 ? vte.vtx_xy_fmt : vte.vtx_z_fmt;
      window[axis] = sink.position[axis] * (divided ? 1.0f : reciprocal_w) * viewport.scale[axis] +
                     viewport.offset[axis];
      known &= std::isfinite(window[axis]);
    }
    // Positions have 4 fractional bits.
    window[0] = std::round(window[0] * 16.0f) / 16.0f;
    window[1] = std::round(window[1] * 16.0f) / 16.0f;

    std::array<f32, 2> radius = primitive_radius;
    if (points) {
      const std::array<f32, 2> diameter =
          draw_state::GetDrawnPointDiameter(point_size, sink.point_size);
      radius = {0.5f * diameter[0], 0.5f * diameter[1]};
    }
    const auto include = [&](const std::array<f32, 3>& position) {
      box.Include(
          std::array<f32, 3>{position[0] - radius[0], position[1] - radius[1], position[2]});
      box.Include(
          std::array<f32, 3>{position[0] + radius[0], position[1] + radius[1], position[2]});
    };
    include(window);
    if (rectangles) {
      rectangle[rectangle_corners++] = window;
      if (rectangle_corners == 3) {
        include(GetRectangleCorner(rectangle));
        rectangle_corners = 0;
      }
    }
  }
  shader_interpreter_.SetExportSink(nullptr);
  REX_PERF_ADD("screen_extent_vertices",
               static_cast<i64>((instructions_before - instructions_left) / vertex_cost));
  return known;
}

}  // namespace rex::gpu
