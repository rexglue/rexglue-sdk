/**
 * @file        tests/unit/gpu/builtin_geometry_shader_dxbc_test.cpp
 * @brief       Vertices emitted by the D3D12 primitive expansion geometry shaders, drawn on the
 *              software device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <vector>

#include <rex/types.h>

#include "d3d12_warp_draw.h"
#include "gpu/xenos/d3d12/builtin_geometry_shader.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/scaled_line_expansion.h"

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::ExpandScaledLine;
using rex::gpu::d3d12::BuildGeometryShader;
using rex::gpu::d3d12::GeometryShaderKey;
using rex::gpu::d3d12::PipelineGeometryShader;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPPatchDraw;
using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;

namespace {

/** Positions from float constants 0 to 3, and interpolators 0 and 1 from 4 to 7. */
constexpr const char* kVertexShader = R"(
cbuffer constants : register(b1) { float4 values[8]; };
void main(uint index : SV_VertexID, out float4 i0 : TEXCOORD0, out float4 i1 : TEXCOORD1,
          out float4 position : SV_Position) {
  i0 = values[4 + index];
  i1 = values[4 + index].wzyx;
  position = values[index];
}
)";

/** The vertices of the primitives that a geometry shader emits, by triangle of its strip. */
std::vector<std::vector<Float4>> Emit(WARPDevice& device, const std::vector<u8>& vertex_shader,
                                      GeometryShaderKey key, D3D_PRIMITIVE_TOPOLOGY topology,
                                      D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type,
                                      const std::vector<Float4>& positions,
                                      const std::vector<Float4>& values,
                                      const std::function<void(SystemConstants&)>& set) {
  const std::vector<u32> geometry_shader = BuildGeometryShader(key);
  WARPPatchDraw draw;
  draw.vertex_shader = {vertex_shader.data(), vertex_shader.size()};
  draw.geometry_shader = {geometry_shader.data(), sizeof(u32) * geometry_shader.size()};
  draw.topology = topology;
  draw.topology_type = topology_type;
  for (u32 i = 0; i < positions.size(); ++i) {
    draw.indices.push_back(i);
    draw.constants[i] = positions[i];
    draw.constants[4 + i] = values[i];
  }
  draw.set = set;
  return device.RunPatches({}, key.interpolator_count, draw);
}

}  // namespace

REX_TEST_CASE("The d3d12 line geometry shader emits a quad one guest pixel wide",
              "[gpu][dxbc][resolution_scale][lines]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("no software device or shader compiler");
  }
  GeometryShaderKey key;
  key.type = PipelineGeometryShader::kLineList;
  key.interpolator_count = 2;
  // 1280x720 at any scale.
  const std::array<f32, 2> half_pixel_ndc = {1.0f / 1280.0f, 1.0f / 720.0f};
  const auto emit = [&](const Float4& a, const Float4& b) {
    return Emit(device, vertex_shader, key, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
                D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE, {a, b},
                {{1.0f, 2.0f, 3.0f, 4.0f}, {5.0f, 6.0f, 7.0f, 8.0f}}, [&](SystemConstants& system) {
                  system.point_screen_diameter_to_ndc_radius[0] = half_pixel_ndc[0];
                  system.point_screen_diameter_to_ndc_radius[1] = half_pixel_ndc[1];
                });
  };

  const std::array<Float4, 2> lines[] = {
      {{{-1.0f, 0.5f, 0.25f, 2.0f}, {1.0f, 0.5f, 0.75f, 2.0f}}},
      {{{0.25f, -0.5f, 0.0f, 1.0f}, {0.25f, 0.5f, 0.0f, 1.0f}}},
      {{{0.0f, 0.0f, 0.0f, 1.0f}, {0.3f, 0.55f, 0.1f, 1.7f}}},
      {{{0.9f, -0.3f, 0.2f, 3.0f}, {-0.7f, 0.1f, 0.9f, 0.5f}}},
  };
  for (const std::array<Float4, 2>& line : lines) {
    std::array<Float4, 4> corners;
    REQUIRE(ExpandScaledLine(line, half_pixel_ndc, corners));
    const std::vector<std::vector<Float4>> vertices = emit(line[0], line[1]);
    // Two triangles of the strip, the second with the winding of the first.
    constexpr u32 kStrip[] = {0, 1, 2, 1, 3, 2};
    REQUIRE(vertices.size() == 6);
    for (u32 i = 0; i < 6; ++i) {
      CAPTURE(i);
      const u32 corner = kStrip[i];
      const Float4& position = vertices[i][0];
      // The software device may round a square root or a division a step apart.
      CHECK(std::abs(position[0] - corners[corner][0]) < 1.0e-6f);
      CHECK(std::abs(position[1] - corners[corner][1]) < 1.0e-6f);
      CHECK(position[2] == corners[corner][2]);
      CHECK(position[3] == corners[corner][3]);
      const f32 base = corner >= 2 ? 5.0f : 1.0f;
      CHECK(vertices[i][1] == Float4{base, base + 1.0f, base + 2.0f, base + 3.0f});
      CHECK(vertices[i][2] == Float4{base + 3.0f, base + 2.0f, base + 1.0f, base});
    }
  }

  CHECK(emit({0.5f, 0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 2.0f}).empty());
  CHECK(emit({std::numeric_limits<f32>::quiet_NaN(), 0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f})
            .empty());
}
