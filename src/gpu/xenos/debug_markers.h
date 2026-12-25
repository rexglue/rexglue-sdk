/**
 * @file        gpu/xenos/debug_markers.h
 * @brief       Labels of the debug markers that frame capture tools show for guest GPU work.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/primitive_processor.h"

namespace rex::gpu::debug_markers {

/** The name of a guest primitive type, or its number when it has none here. */
inline std::string PrimitiveTypeName(xenos::PrimitiveType type) {
  switch (type) {
    case xenos::PrimitiveType::kPointList:
      return "point list";
    case xenos::PrimitiveType::kLineList:
      return "line list";
    case xenos::PrimitiveType::kLineStrip:
      return "line strip";
    case xenos::PrimitiveType::kTriangleList:
      return "triangle list";
    case xenos::PrimitiveType::kTriangleFan:
      return "triangle fan";
    case xenos::PrimitiveType::kTriangleStrip:
      return "triangle strip";
    case xenos::PrimitiveType::kTriangleWithWFlags:
      return "triangle with w flags";
    case xenos::PrimitiveType::kRectangleList:
      return "rectangle list";
    case xenos::PrimitiveType::kLineLoop:
      return "line loop";
    case xenos::PrimitiveType::kQuadList:
      return "quad list";
    case xenos::PrimitiveType::kQuadStrip:
      return "quad strip";
    case xenos::PrimitiveType::kPolygon:
      return "polygon";
    default:
      return std::format("primitive 0x{:02X}", static_cast<u32>(type));
  }
}

/**
 * The label of a draw: its guest primitive type, host vertex count, how its indices reach the host,
 * the tessellation mode when tessellated, and the ucode hashes of its shaders (0 without a pixel
 * shader).
 */
inline std::string DrawLabel(xenos::PrimitiveType guest_type,
                             const PrimitiveProcessor::ProcessingResult& processing,
                             u64 vertex_shader_hash, u64 pixel_shader_hash) {
  std::string_view indices = "auto";
  switch (processing.index_buffer_type) {
    case PrimitiveProcessor::kGuestDMA:
      indices = processing.host_index_format == xenos::IndexFormat::kInt32 ? "idx32" : "idx16";
      break;
    case PrimitiveProcessor::kNone:
      break;
    default:
      indices = "idx-conv";
      break;
  }
  std::string tessellation;
  if (processing.IsTessellated()) {
    switch (processing.tessellation_mode) {
      case xenos::TessellationMode::kDiscrete:
        tessellation = " tess:discrete";
        break;
      case xenos::TessellationMode::kContinuous:
        tessellation = " tess:continuous";
        break;
      case xenos::TessellationMode::kAdaptive:
        tessellation = " tess:adaptive";
        break;
    }
  }
  return std::format("Draw: {} verts:{} {}{} vs:{:016X} ps:{:016X}", PrimitiveTypeName(guest_type),
                     processing.host_draw_vertex_count, indices, tessellation, vertex_shader_hash,
                     pixel_shader_hash);
}

/** The label of a resolve: whether it copies depth or color, and its RB_COPY_DEST_BASE. */
inline std::string ResolveLabel(bool depth, u32 dest_base) {
  return std::format("Resolve: {} to 0x{:08X}", depth ? "depth" : "color", dest_base);
}

/** The label of the resolve the copy registers describe. */
inline std::string ResolveLabel(const xenos::RegisterFile& regs) {
  return ResolveLabel(
      regs.Get<xenos::reg::RB_COPY_CONTROL>().copy_src_select >= xenos::kMaxColorRenderTargets,
      regs[std::to_underlying(xenos::Register::RB_COPY_DEST_BASE)]);
}

}  // namespace rex::gpu::debug_markers
