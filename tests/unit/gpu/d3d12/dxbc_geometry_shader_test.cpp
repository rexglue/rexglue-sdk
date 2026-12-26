/**
 * @file        tests/unit/gpu/d3d12/dxbc_geometry_shader_test.cpp
 * @brief       Vertices emitted by the built-in Direct3D 12 geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <vector>

#include <rex/types.h>

#include "gpu/d3d12_warp_draw.h"
#include "gpu/xenos/d3d12/builtin_geometry_shader.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::GeometryShaderKey;
using rex::gpu::PipelineGeometryShader;
using rex::gpu::d3d12::BuildGeometryShader;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPPatchDraw;

/** Writes the vertex index to both interpolators. The corners go around a square. */
constexpr const char* kCornerVertexShader = R"(
struct Output {
  float4 smooth_index : TEXCOORD0;
  float4 flat_index : TEXCOORD1;
  float4 position : SV_Position;
};
Output main(uint index : SV_VertexID) {
  Output output;
  output.smooth_index = float(index).xxxx;
  output.flat_index = float(index).xxxx;
  output.position = float4(index == 1 || index == 2 ? 0.5 : -0.5, index >= 2 ? -0.5 : 0.5, 0, 1);
  return output;
}
)";

struct EmittedTriangle {
  /** The value of the smooth interpolator of each vertex, the lowest first. */
  std::array<f32, 3> vertices;
  std::array<f32, 3> flat;
  bool operator==(const EmittedTriangle&) const = default;
};

/** Draws one primitive with interpolator 1 flat. */
std::vector<EmittedTriangle> DrawPrimitive(WARPDevice& device, const std::vector<u8>& vertex_shader,
                                           PipelineGeometryShader type,
                                           bool provoking_vertex_last) {
  GeometryShaderKey key;
  key.type = type;
  key.interpolator_count = 2;
  key.interpolators_flat = 0b10;
  key.provoking_vertex_last = static_cast<u32>(provoking_vertex_last);
  std::vector<u32> geometry_shader;
  BuildGeometryShader(key, geometry_shader);

  WARPPatchDraw draw;
  draw.vertex_shader = {vertex_shader.data(), vertex_shader.size()};
  draw.geometry_shader = {geometry_shader.data(), geometry_shader.size() * sizeof(u32)};
  if (type == PipelineGeometryShader::kQuadList) {
    draw.topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
    draw.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    draw.indices = {0, 1, 2, 3};
  } else {
    draw.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    draw.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    draw.indices = {0, 1, 2};
  }
  const std::vector<std::vector<Float4>> vertices = device.RunPatches({}, 2, draw);
  REQUIRE(vertices.size() % 3 == 0);
  std::vector<EmittedTriangle> triangles;
  for (size_t i = 0; i < vertices.size(); i += 3) {
    EmittedTriangle& triangle = triangles.emplace_back();
    for (size_t j = 0; j < 3; ++j) {
      triangle.vertices[j] = vertices[i + j][1][0];
      triangle.flat[j] = vertices[i + j][2][0];
    }
    std::ranges::rotate(triangle.vertices, std::ranges::min_element(triangle.vertices));
  }
  return triangles;
}

}  // namespace

REX_TEST_CASE("Quad geometry shaders split quads by the provoking vertex", "[gpu]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kCornerVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("No software Direct3D 12 device or shader compiler");
  }
  using Triangles = std::vector<EmittedTriangle>;
  CHECK(DrawPrimitive(device, vertex_shader, PipelineGeometryShader::kQuadList, false) ==
        Triangles{{{0, 1, 2}, {0, 0, 0}}, {{0, 2, 3}, {0, 0, 0}}});
  CHECK(DrawPrimitive(device, vertex_shader, PipelineGeometryShader::kQuadList, true) ==
        Triangles{{{0, 1, 3}, {3, 3, 3}}, {{1, 2, 3}, {3, 3, 3}}});
}

REX_TEST_CASE("Rectangle geometry shaders take flat interpolators from the provoking vertex",
              "[gpu]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kCornerVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("No software Direct3D 12 device or shader compiler");
  }
  for (const bool last : {false, true}) {
    CAPTURE(last);
    const std::vector<EmittedTriangle> triangles =
        DrawPrimitive(device, vertex_shader, PipelineGeometryShader::kRectangleList, last);
    REQUIRE(triangles.size() == 2);
    const f32 flat = last ? 2.0f : 0.0f;
    for (const EmittedTriangle& triangle : triangles) {
      CHECK(triangle.flat == std::array<f32, 3>{flat, flat, flat});
    }
  }
}

REX_TEST_CASE("A geometry shader key takes the common fields of a DXBC modification", "[gpu]") {
  rex::gpu::DXBCShaderTranslator::Modification vertex(0);
  vertex.vertex.interpolator_mask = 0b101;
  vertex.vertex.user_clip_plane_count = 2;
  vertex.vertex.vertex_kill_and = 1;
  vertex.vertex.point_ps_ucp_mode = 3;
  rex::gpu::DXBCShaderTranslator::Modification pixel(0);
  pixel.pixel.param_gen_point = 1;
  const GeometryShaderKey key = rex::gpu::GetCommonGeometryShaderKey(
      PipelineGeometryShader::kRectangleList, false, false, vertex, pixel);
  GeometryShaderKey expected;
  expected.type = PipelineGeometryShader::kRectangleList;
  expected.interpolator_count = 2;
  expected.user_clip_plane_count = 2;
  expected.has_vertex_kill_and = 1;
  expected.has_point_coordinates = 1;
  expected.point_ps_ucp_mode = 3;
  CHECK(key.key == expected.key);
}
