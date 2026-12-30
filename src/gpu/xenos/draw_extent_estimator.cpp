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
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include <rex/bit.h>
#include <rex/assert.h>
#include <rex/platform/perf.h>
#include <rex/xenos/ucode.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/shared_memory.h"
#include "xenos/physical_memory.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/memory.h>
#include "gpu/xenos/host/fixed_point.h"

namespace rex::gpu {

namespace {

/** Returns the endianness of a DMA index, as the PrimitiveProcessor handles it. */
xenos::Endian GetIndexEndian(xenos::IndexFormat format, xenos::Endian swap_mode) {
  if (format == xenos::IndexFormat::kInt16) {
    if (swap_mode == xenos::Endian::k8in32) {
      return xenos::Endian::k8in16;
    }
    if (swap_mode == xenos::Endian::k16in32) {
      return xenos::Endian::kNone;
    }
  }
  return swap_mode;
}

}  // namespace

void DrawExtentEstimator::PositionExportSink::Export(xenos::ucode::ExportRegister export_register,
                                                     const f32* value, u32 value_mask) {
  if (export_register == xenos::ucode::ExportRegister::kVSPosition) {
    for (u32 i = 0; i < 4; ++i) {
      if (value_mask & (UINT32_C(1) << i)) {
        position_[i] = value[i];
      }
    }
  } else if (export_register == xenos::ucode::ExportRegister::kVSPointSizeEdgeFlagKillVertex) {
    if (value_mask & 0b0001) {
      point_size_ = value[0];
    }
    if (value_mask & 0b0100) {
      vertex_kill_ = std::bit_cast<u32>(value[2]);
    }
  }
}

u32 DrawExtentEstimator::EstimateVertexMaxY(const Shader& vertex_shader) {
  const xenos::RegisterFile& regs = register_file_;

  auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  if (!vgt_draw_initiator.num_indices) {
    return 0;
  }
  if (vgt_draw_initiator.source_select != xenos::SourceSelect::kDMA &&
      vgt_draw_initiator.source_select != xenos::SourceSelect::kAutoIndex) {
    return xenos::kTexture2DCubeMaxWidthHeight;
  }

  if (xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type) &&
      regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
          xenos::VGTOutputPath::kTessellationEnable) {
    return xenos::kTexture2DCubeMaxWidthHeight;
  }

  REX_ASSERT(vertex_shader.GetType() == xenos::ShaderType::kVertex);
  REX_ASSERT(vertex_shader.IsUcodeAnalyzed());
  if (!ShaderInterpreter::CanInterpretShader(vertex_shader)) {
    return xenos::kTexture2DCubeMaxWidthHeight;
  }

  auto vgt_dma_size = regs.Get<xenos::reg::VGT_DMA_SIZE>();
  union {
    const void* index_buffer;
    const u16* index_buffer_16;
    const u32* index_buffer_32;
  };
  xenos::Endian index_endian = vgt_dma_size.swap_mode;
  if (vgt_draw_initiator.source_select == xenos::SourceSelect::kDMA) {
    xenos::IndexFormat index_format = vgt_draw_initiator.index_size;
    u32 index_buffer_base = regs[std::to_underlying(xenos::Register::VGT_DMA_BASE)];
    index_endian = GetIndexEndian(index_format, index_endian);
    if (index_format == xenos::IndexFormat::kInt16) {
      index_buffer_base &= ~static_cast<u32>(sizeof(u16) - 1);
    } else {
      REX_ASSERT(index_format == xenos::IndexFormat::kInt32);
      index_buffer_base &= ~static_cast<u32>(sizeof(u32) - 1);
    }
    index_buffer = GetPhysicalToEndForRead(physical_memory_, index_buffer_base);
    if (!index_buffer) {
      return xenos::kTexture2DCubeMaxWidthHeight;
    }
  }
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  u32 reset_index = regs.Get<xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
  u32 index_offset = regs.Get<xenos::reg::VGT_INDX_OFFSET>().indx_offset;
  u32 min_index = regs.Get<xenos::reg::VGT_MIN_VTX_INDX>().min_indx;
  u32 max_index = regs.Get<xenos::reg::VGT_MAX_VTX_INDX>().max_indx;

  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  f32 viewport_y_scale =
      pa_cl_vte_cntl.vport_y_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YSCALE) : 1.0f;
  f32 viewport_y_offset = pa_cl_vte_cntl.vport_y_offset_ena
                              ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YOFFSET)
                              : 0.0f;

  i32 point_vertex_min_diameter_float = 0;
  i32 point_vertex_max_diameter_float = 0;
  f32 point_constant_radius_y = 0.0f;
  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
    auto pa_su_point_minmax = regs.Get<xenos::reg::PA_SU_POINT_MINMAX>();
    point_vertex_min_diameter_float =
        std::bit_cast<i32>(static_cast<f32>(pa_su_point_minmax.min_size) * (2.0f / 16.0f));
    point_vertex_max_diameter_float =
        std::bit_cast<i32>(static_cast<f32>(pa_su_point_minmax.max_size) * (2.0f / 16.0f));
    point_constant_radius_y =
        static_cast<f32>(regs.Get<xenos::reg::PA_SU_POINT_SIZE>().height) * (1.0f / 16.0f);
  }

  f32 max_y = -FLT_MAX;

  shader_interpreter_.SetShader(vertex_shader);

  PositionExportSink position_y_export_sink;
  shader_interpreter_.SetExportSink(&position_y_export_sink);
  [[maybe_unused]] i64 index_count = 0;
  [[maybe_unused]] i64 executed_vertex_count = 0;
  if (executed_index_bits_.empty()) {
    executed_index_bits_.resize((size_t{1} << 24) / 64);
  }
  for (u32 i = 0; i < vgt_draw_initiator.num_indices; ++i) {
    u32 vertex_index;
    if (vgt_draw_initiator.source_select == xenos::SourceSelect::kDMA) {
      if (i < vgt_dma_size.num_words) {
        if (vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16) {
          vertex_index = index_buffer_16[i];
        } else {
          vertex_index = index_buffer_32[i];
        }
        // The Xenos uses 24 bits of the index, as reset_indx is 24 bit.
        vertex_index = xenos::SwapEndian(vertex_index, index_endian) & 0xFFFFFF;
      } else {
        vertex_index = 0;
      }
      if (pa_su_sc_mode_cntl.multi_prim_ib_ena && vertex_index == reset_index) {
        continue;
      }
    } else {
      REX_ASSERT(vgt_draw_initiator.source_select == xenos::SourceSelect::kAutoIndex);
      vertex_index = i;
    }
    vertex_index =
        std::min(max_index, std::max(min_index, (vertex_index + index_offset) & 0xFFFFFF));

    ++index_count;

    // The result depends only on the clamped index.
    u64& index_bits = executed_index_bits_[vertex_index >> 6];
    const u64 index_bit = u64{1} << (vertex_index & 63);
    if (index_bits & index_bit) {
      continue;
    }
    index_bits |= index_bit;
    executed_indices_.push_back(vertex_index);

    position_y_export_sink.Reset();

    shader_interpreter_.GetTempRegisters()[0] = static_cast<f32>(vertex_index);
    shader_interpreter_.Execute();
    ++executed_vertex_count;

    if (position_y_export_sink.GetVertexKill().has_value() &&
        (position_y_export_sink.GetVertexKill().value() & ~(UINT32_C(1) << 31))) {
      continue;
    }
    if (!position_y_export_sink.GetPositionY().has_value()) {
      continue;
    }
    f32 vertex_y = position_y_export_sink.GetPositionY().value();
    if (!pa_cl_vte_cntl.vtx_xy_fmt) {
      if (!position_y_export_sink.GetPositionW().has_value()) {
        continue;
      }
      vertex_y /= position_y_export_sink.GetPositionW().value();
    }

    vertex_y = vertex_y * viewport_y_scale + viewport_y_offset;

    if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
      f32 point_radius_y;
      if (position_y_export_sink.GetPointSize().has_value()) {
        point_radius_y =
            0.5f *
            std::bit_cast<f32>(std::min(
                point_vertex_max_diameter_float,
                std::max(point_vertex_min_diameter_float,
                         std::bit_cast<i32>(position_y_export_sink.GetPointSize().value()))));
      } else {
        point_radius_y = point_constant_radius_y;
      }
      vertex_y += point_radius_y;
    }

    max_y = std::max(max_y, vertex_y);
  }
  for (u32 index : executed_indices_) {
    executed_index_bits_[index >> 6] = 0;
  }
  executed_indices_.clear();
  shader_interpreter_.SetExportSink(nullptr);
  REX_PERF_ADD("extent_estimator_vs_indices", index_count);
  REX_PERF_ADD("extent_estimator_vs_executions", executed_vertex_count);

  i32 max_y_24p8 = gpu::FloatToD3D11Fixed16p8(max_y);
  if (regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero) {
    max_y_24p8 += 128;
  }
  if (pa_su_sc_mode_cntl.vtx_window_offset_enable) {
    max_y_24p8 += regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>().window_y_offset * 256;
  }
  // Top left rule, so the 0.5 sample is exclusive without MSAA and the 1.0 sample with MSAA.
  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  return (static_cast<u32>(std::max(static_cast<i32>(0), max_y_24p8)) +
          ((rb_surface_info.msaa_samples == xenos::MSAASamples::k1X) ? 127 : 255)) >>
         8;
}

std::optional<DrawExtentEstimator::PixelRectangle> DrawExtentEstimator::EstimateCoveredRectangle(
    const Shader& vertex_shader, bool resolution_scaled, const SharedMemory& shared_memory) {
  const xenos::RegisterFile& regs = register_file_;

  auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  const bool is_dma = vgt_draw_initiator.source_select == xenos::SourceSelect::kDMA;
  if (vgt_draw_initiator.prim_type != xenos::PrimitiveType::kRectangleList ||
      vgt_draw_initiator.num_indices != 3 ||
      (!is_dma && vgt_draw_initiator.source_select != xenos::SourceSelect::kAutoIndex)) {
    return std::nullopt;
  }
  if (regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().gen_index_vtx) {
    return std::nullopt;
  }
  if (xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type) &&
      regs.Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
          xenos::VGTOutputPath::kTessellationEnable) {
    return std::nullopt;
  }
  REX_ASSERT(vertex_shader.GetType() == xenos::ShaderType::kVertex);
  REX_ASSERT(vertex_shader.IsUcodeAnalyzed());
  if (!ShaderInterpreter::CanInterpretShader(vertex_shader) ||
      vertex_shader.GetMemExportEMWritten()) {
    return std::nullopt;
  }
  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  if (!pa_cl_clip_cntl.clip_disable && pa_cl_clip_cntl.ucp_ena) {
    return std::nullopt;
  }
  const bool half_pixel =
      regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero;
  if (half_pixel && !settings_.half_pixel_offset.Get()) {
    return std::nullopt;
  }

  const Shader::ConstantRegisterMap& constant_map = vertex_shader.GetConstantRegisterMap();
  for (u32 i = 0; i < 96; ++i) {
    if (!(constant_map.vertex_fetch_bitmap[i >> 5] & (UINT32_C(1) << (i & 31)))) {
      continue;
    }
    const xenos::VertexFetch fetch = regs.GetVertexFetch(i);
    if (fetch.is_size_ignored || shared_memory.MayRangeDifferFromGuestMemory(
                                     ToPhysicalAddressDwords(fetch.address) << 2,
                                     std::max(static_cast<u32>(fetch.size), UINT32_C(1)) << 2)) {
      return std::nullopt;
    }
  }

  std::array<u32, 3> indices = {0, 1, 2};
  if (is_dma) {
    auto vgt_dma_size = regs.Get<xenos::reg::VGT_DMA_SIZE>();
    if (vgt_dma_size.num_words < indices.size()) {
      return std::nullopt;
    }
    const xenos::IndexFormat index_format = vgt_draw_initiator.index_size;
    const u32 index_size = index_format == xenos::IndexFormat::kInt16 ? sizeof(u16) : sizeof(u32);
    const u32 base = regs[std::to_underlying(xenos::Register::VGT_DMA_BASE)] & ~(index_size - 1);
    if (shared_memory.MayRangeDifferFromGuestMemory(base & (SharedMemory::kBufferSize - 1),
                                                    index_size * u32(indices.size()))) {
      return std::nullopt;
    }
    const void* index_buffer = GetPhysicalToEndForRead(physical_memory_, base);
    if (!index_buffer) {
      return std::nullopt;
    }
    const xenos::Endian index_endian = GetIndexEndian(index_format, vgt_dma_size.swap_mode);
    const bool reset_enabled = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().multi_prim_ib_ena;
    const u32 reset_index = regs.Get<xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
    for (u32 i = 0; i < indices.size(); ++i) {
      const u32 index = index_format == xenos::IndexFormat::kInt16
                            ? static_cast<const u16*>(index_buffer)[i]
                            : static_cast<const u32*>(index_buffer)[i];
      indices[i] = xenos::SwapEndian(index, index_endian) & 0xFFFFFF;
      if (reset_enabled && indices[i] == reset_index) {
        return std::nullopt;
      }
    }
  }
  const u32 index_offset = regs.Get<xenos::reg::VGT_INDX_OFFSET>().indx_offset;
  const u32 min_index = regs.Get<xenos::reg::VGT_MIN_VTX_INDX>().min_indx;
  const u32 max_index = regs.Get<xenos::reg::VGT_MAX_VTX_INDX>().max_indx;

  auto vte = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  const f32 scale[3] = {
      vte.vport_x_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XSCALE) : 1.0f,
      vte.vport_y_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YSCALE) : 1.0f,
      vte.vport_z_scale_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_ZSCALE) : 1.0f};
  const f32 offset[3] = {
      vte.vport_x_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_XOFFSET) : 0.0f,
      vte.vport_y_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_YOFFSET) : 0.0f,
      vte.vport_z_offset_ena ? regs.Get<f32>(xenos::Register::PA_CL_VPORT_ZOFFSET) : 0.0f};
  i32 window_offset[2] = {};
  if (regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    window_offset[0] = pa_sc_window_offset.window_x_offset;
    window_offset[1] = pa_sc_window_offset.window_y_offset;
  }

  // Positions in 24.8 pixels, and before the viewport transform.
  i32 fixed[3][2];
  f32 ndc[3][2];
  f32 first_w = 0.0f;
  shader_interpreter_.SetShader(vertex_shader);
  PositionExportSink sink;
  shader_interpreter_.SetExportSink(&sink);
  bool usable = true;
  for (u32 i = 0; usable && i < indices.size(); ++i) {
    const u32 vertex_index =
        std::min(max_index, std::max(min_index, (indices[i] + index_offset) & 0xFFFFFF));
    sink.Reset();
    std::fill_n(shader_interpreter_.GetTempRegisters(), xenos::kMaxShaderTempRegisters * 4, 0.0f);
    shader_interpreter_.GetTempRegisters()[0] = static_cast<f32>(vertex_index);
    shader_interpreter_.Execute();

    if (sink.GetPointSize() || (sink.GetVertexKill().value_or(0) & ~(UINT32_C(1) << 31)) ||
        !sink.GetPositionX() || !sink.GetPositionY() || !sink.GetPositionZ() ||
        !sink.GetPositionW()) {
      usable = false;
      break;
    }
    f32 position[3] = {*sink.GetPositionX(), *sink.GetPositionY(), *sink.GetPositionZ()};
    const f32 w = vte.vtx_w0_fmt ? *sink.GetPositionW() : 1.0f / *sink.GetPositionW();
    // The host builds the fourth vertex before the divide by W, so the 3 vertices share it.
    if (!std::isfinite(w) || !(w > 0.0f) || (i && w != first_w)) {
      usable = false;
      break;
    }
    first_w = w;
    if (!vte.vtx_xy_fmt) {
      position[0] /= w;
      position[1] /= w;
    }
    if (!vte.vtx_z_fmt) {
      position[2] /= w;
    }
    f32 z = position[2];
    f32 z_min = 0.0f;
    if (pa_cl_clip_cntl.clip_disable) {
      z = z * scale[2] + offset[2];
    } else if (!pa_cl_clip_cntl.dx_clip_space_def) {
      z_min = -1.0f;
    }
    if (!(z >= z_min && z <= 1.0f)) {
      usable = false;
      break;
    }
    for (u32 axis = 0; axis < 2; ++axis) {
      const f32 screen = position[axis] * scale[axis] + offset[axis];
      if (!std::isfinite(position[axis]) || !std::isfinite(screen)) {
        usable = false;
        break;
      }
      ndc[i][axis] = position[axis];
      fixed[i][axis] =
          gpu::FloatToD3D11Fixed16p8(screen) + (half_pixel ? 128 : 0) + window_offset[axis] * 256;
    }
  }
  shader_interpreter_.SetExportSink(nullptr);
  if (!usable) {
    return std::nullopt;
  }

  // Legs far apart in length round to the hypotenuse's length, and the host picks the wrong edge.
  constexpr i64 kMaxLegRatio = 256;
  bool is_rectangle = false;
  for (u32 corner = 0; !is_rectangle && corner < 3; ++corner) {
    for (u32 j = 0; j < 3; ++j) {
      const u32 k = 3 - corner - j;
      if (j == corner || fixed[j][0] != fixed[corner][0] || fixed[k][1] != fixed[corner][1]) {
        continue;
      }
      const i64 width = std::abs(i64{fixed[k][0]} - fixed[corner][0]);
      const i64 height = std::abs(i64{fixed[j][1]} - fixed[corner][1]);
      const f32 ndc_width = std::abs(ndc[k][0] - ndc[corner][0]);
      const f32 ndc_height = std::abs(ndc[j][1] - ndc[corner][1]);
      is_rectangle = width && height && width <= height * kMaxLegRatio &&
                     height <= width * kMaxLegRatio &&
                     ndc_width <= ndc_height * f32{kMaxLegRatio} &&
                     ndc_height <= ndc_width * f32{kMaxLegRatio};
      break;
    }
  }
  if (!is_rectangle) {
    return std::nullopt;
  }

  // A pixel is covered by its center with the top left rule, or in full when it has more samples.
  const bool whole_pixels =
      resolution_scaled ||
      regs.Get<xenos::reg::RB_SURFACE_INFO>().msaa_samples != xenos::MSAASamples::k1X;
  draw_state::HostViewport viewport;
  draw_state::GetHostViewport(settings_, regs, 1, 1, false, xenos::kTexture2DCubeMaxWidthHeight,
                              xenos::kTexture2DCubeMaxWidthHeight, true,
                              xenos::reg::RB_DEPTHCONTROL{}, false, false, false, viewport);
  draw_state::Scissor scissor;
  draw_state::GetScissor(regs, scissor);
  i32 start[2];
  i32 end[2];
  for (u32 axis = 0; axis < 2; ++axis) {
    const auto [low, high] = std::minmax({fixed[0][axis], fixed[1][axis], fixed[2][axis]});
    start[axis] = (low + (whole_pixels ? 255 : 127)) >> 8;
    end[axis] = (high + (whole_pixels ? 0 : 127)) >> 8;
    const i32 viewport_start = viewport.xy_offset[axis];
    const i32 scissor_start = static_cast<i32>(scissor.offset[axis]);
    start[axis] = std::max({start[axis], viewport_start, scissor_start, 0});
    end[axis] = std::min({end[axis], viewport_start + static_cast<i32>(viewport.xy_extent[axis]),
                          scissor_start + static_cast<i32>(scissor.extent[axis])});
    if (start[axis] >= end[axis]) {
      return std::nullopt;
    }
  }
  return PixelRectangle{static_cast<u32>(start[0]), static_cast<u32>(start[1]),
                        static_cast<u32>(end[0] - start[0]), static_cast<u32>(end[1] - start[1])};
}

u32 DrawExtentEstimator::EstimateMaxY(bool try_to_estimate_vertex_max_y,
                                      const Shader& vertex_shader) {
  const xenos::RegisterFile& regs = register_file_;

  auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
  i32 window_y_offset = pa_sc_window_offset.window_y_offset;

  auto pa_sc_window_scissor_br = regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_BR>();
  i32 scissor_bottom = static_cast<i32>(pa_sc_window_scissor_br.br_y);
  bool scissor_window_offset =
      !regs.Get<xenos::reg::PA_SC_WINDOW_SCISSOR_TL>().window_offset_disable;
  if (scissor_window_offset) {
    scissor_bottom += window_y_offset;
  }
  auto pa_sc_screen_scissor_br = regs.Get<xenos::reg::PA_SC_SCREEN_SCISSOR_BR>();
  scissor_bottom = std::min(scissor_bottom, static_cast<i32>(pa_sc_screen_scissor_br.br_y));
  u32 max_y = static_cast<u32>(std::max(scissor_bottom, static_cast<i32>(0)));

  if (regs.Get<xenos::reg::PA_CL_CLIP_CNTL>().clip_disable) {
    if (try_to_estimate_vertex_max_y && settings_.execute_unclipped_draw_vs_on_cpu.Get()) {
      bool estimate_vertex_max_y;
      if (settings_.execute_unclipped_draw_vs_on_cpu_with_scissor.Get()) {
        estimate_vertex_max_y = true;
      } else {
        estimate_vertex_max_y = false;
        if (scissor_bottom >= static_cast<i32>(xenos::kTexture2DCubeMaxWidthHeight)) {
          i32 scissor_right = static_cast<i32>(pa_sc_window_scissor_br.br_x);
          if (scissor_window_offset) {
            scissor_right += pa_sc_window_offset.window_x_offset;
          }
          scissor_right = std::min(scissor_right, static_cast<i32>(pa_sc_screen_scissor_br.br_x));
          if (scissor_right >= static_cast<i32>(xenos::kTexture2DCubeMaxWidthHeight)) {
            estimate_vertex_max_y = true;
          }
        }
      }
      if (estimate_vertex_max_y) {
        max_y = std::min(max_y, EstimateVertexMaxY(vertex_shader));
      }
    }
  } else {
    auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
    f32 viewport_bottom = 0.0f;
    if (regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
      viewport_bottom += static_cast<f32>(window_y_offset);
    }
    if (regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero) {
      viewport_bottom += 0.5f;
    }
    if (pa_cl_vte_cntl.vport_y_offset_ena) {
      viewport_bottom += regs.Get<f32>(xenos::Register::PA_CL_VPORT_YOFFSET);
    }
    viewport_bottom += pa_cl_vte_cntl.vport_y_scale_ena
                           ? std::abs(regs.Get<f32>(xenos::Register::PA_CL_VPORT_YSCALE))
                           : 1.0f;
    max_y = static_cast<u32>(std::min(static_cast<f32>(max_y), std::max(0.0f, viewport_bottom)));
  }

  return max_y;
}

}  // namespace rex::gpu
