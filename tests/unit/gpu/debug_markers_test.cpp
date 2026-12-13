/**
 * @file        tests/unit/gpu/debug_markers_test.cpp
 * @brief       The labels of GPU debug markers and the settings that turn them on.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <utility>

#include "gpu/xenos/debug_markers.h"

namespace markers = rex::gpu::debug_markers;
using rex::gpu::PrimitiveProcessor;
using rex::xenos::PrimitiveType;

REX_TEST_CASE("A draw label names the primitive, vertices, indices and shaders", "[gpu]") {
  PrimitiveProcessor::ProcessingResult processing{};
  processing.host_draw_vertex_count = 36;
  processing.index_buffer_type = PrimitiveProcessor::kGuestDMA;
  processing.host_index_format = rex::xenos::IndexFormat::kInt16;
  processing.host_vertex_shader_type = rex::gpu::Shader::HostVertexShaderType::kVertex;
  CHECK(markers::DrawLabel(PrimitiveType::kTriangleList, processing, 0x0123456789ABCDEF, 0) ==
        "Draw: triangle list verts:36 idx16 vs:0123456789ABCDEF ps:0000000000000000");
  processing.index_buffer_type = PrimitiveProcessor::kHostConverted;
  CHECK(markers::DrawLabel(PrimitiveType::kTriangleFan, processing, 1, 2) ==
        "Draw: triangle fan verts:36 idx-conv vs:0000000000000001 ps:0000000000000002");
  processing.index_buffer_type = PrimitiveProcessor::kNone;
  CHECK(markers::DrawLabel(static_cast<PrimitiveType>(0x16), processing, 1, 2)
            .starts_with("Draw: primitive 0x16 verts:36 auto "));
}

REX_TEST_CASE("A resolve label names what it copies and where", "[gpu]") {
  CHECK(markers::ResolveLabel(true, 0x1F000000) == "Resolve: depth to 0x1F000000");
  rex::xenos::RegisterFile regs;
  rex::xenos::reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_src_select = 1;
  regs[std::to_underlying(rex::xenos::Register::RB_COPY_CONTROL)] = copy_control.value;
  regs[std::to_underlying(rex::xenos::Register::RB_COPY_DEST_BASE)] = 0x00A00000;
  CHECK(markers::ResolveLabel(regs) == "Resolve: color to 0x00A00000");
  copy_control.copy_src_select = 4;
  regs[std::to_underlying(rex::xenos::Register::RB_COPY_CONTROL)] = copy_control.value;
  CHECK(markers::ResolveLabel(regs) == "Resolve: depth to 0x00A00000");
}
