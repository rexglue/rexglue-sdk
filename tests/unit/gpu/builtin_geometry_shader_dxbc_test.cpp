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

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "d3d12_warp_draw.h"
#include "gpu/xenos/d3d12/builtin_geometry_shader.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/scaled_line_expansion.h"
#include "guest_pixel_snap_model.h"

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::ExpandScaledLine;
using rex::gpu::d3d12::BuildGeometryShader;
using rex::gpu::d3d12::GeometryShaderKey;
using rex::gpu::d3d12::PipelineGeometryShader;
using rex::test::Float4;
using rex::test::GetViewportConstants;
using rex::test::GuestPixelSnapConstants;
using rex::test::GuestToClip;
using rex::test::ModelSnap;
using rex::test::ModelSnapValues;
using rex::test::RectangleStrip;
using rex::test::RunModel;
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

REX_TEST_CASE("The d3d12 geometry shaders move screen-aligned edges to guest pixels",
              "[gpu][dxbc][resolution_scale]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("no software device or shader compiler");
  }
  const std::vector<Float4> values = {{0.0f, 0.0f, 1.0f, 0.25f},
                                      {1.0f, 0.0f, 0.5f, -3.0f},
                                      {0.0f, 1.0f, 0.125f, 8.0f},
                                      {1.0f, 1.0f, -0.375f, 4.75f}};
  // The vertices of the strip that the geometry shader emits for the input ones.
  const auto check = [&](PipelineGeometryShader type, const GuestPixelSnapConstants& c,
                         std::vector<Float4> strip, bool snapped) {
    GeometryShaderKey key;
    key.type = type;
    key.interpolator_count = 2;
    key.guest_pixel_snap = 1;
    std::vector<Float4> inputs = strip;
    std::vector<Float4> input_values(values.begin(), values.begin() + strip.size());
    std::vector<Float4> strip_values = input_values;
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (type == PipelineGeometryShader::kQuadList) {
      // Around the quad.
      const std::array<u32, 4> order = rex::gpu::draw_state::GetQuadStripOrder(false);
      for (u32 i = 0; i < 4; ++i) {
        inputs[order[i]] = strip[i];
        input_values[order[i]] = strip_values[i];
      }
      topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    } else if (type == PipelineGeometryShader::kRectangleList) {
      // The longest edge, between vertices 1 and 2, stays there, vertex 3 completes it.
      inputs.pop_back();
      input_values.pop_back();
      for (u32 i = 0; i < 4; ++i) {
        strip[3][i] = (strip[1][i] - strip[0][i]) + strip[2][i];
        strip_values[3][i] = (strip_values[1][i] - strip_values[0][i]) + strip_values[2][i];
      }
    }
    const ModelSnap model = RunModel(c, strip);
    CHECK(model.snap == snapped);
    const std::vector<std::vector<Float4>> vertices =
        Emit(device, vertex_shader, key, topology, topology_type, inputs, input_values,
             [&](SystemConstants& system) {
               std::copy_n(c.ndc_to_guest_scale, 2, system.snap_ndc_to_guest_scale);
               std::copy_n(c.ndc_to_guest_offset, 2, system.snap_ndc_to_guest_offset);
               system.snap_quantization = c.quantization;
               system.snap_center_offset = c.center_offset;
             });
    constexpr u32 kStrip[] = {0, 1, 2, 1, 3, 2};
    REQUIRE(vertices.size() == (strip.size() - 2) * 3);
    for (u32 i = 0; i < vertices.size(); ++i) {
      CAPTURE(i);
      const u32 vertex = kStrip[i];
      CHECK(vertices[i][0] == model.positions[vertex]);
      for (u32 j = 0; j < 4; ++j) {
        std::array<f32, 4> component = {};
        for (u32 k = 0; k < strip.size(); ++k) {
          component[k] = strip_values[k][j];
        }
        component = ModelSnapValues(model, component, static_cast<u32>(strip.size()));
        CHECK(vertices[i][1][j] == component[vertex]);
        CHECK(vertices[i][2][3 - j] == component[vertex]);
      }
    }
  };

  for (u32 scale = 1; scale <= 3; ++scale) {
    CAPTURE(scale);
    const GuestPixelSnapConstants c = GetViewportConstants(16, 8, 640, 360, scale);
    const GuestPixelSnapConstants placement = GetViewportConstants(16, 8, 640, 360, 2);
    const bool scaled = scale > 1;
    const std::vector<Float4> full = RectangleStrip(placement, 16.5f, 8.5f, 656.5f, 368.5f);
    const std::vector<Float4> w3 = RectangleStrip(placement, 100.5f, 50.5f, 200.5f, 60.5f, 3.0f);
    const std::vector<Float4> rotated = {
        GuestToClip(placement, 300.5f, 100.5f), GuestToClip(placement, 400.5f, 150.5f),
        GuestToClip(placement, 250.5f, 160.5f), GuestToClip(placement, 350.5f, 210.5f)};
    for (PipelineGeometryShader type :
         {PipelineGeometryShader::kRectangleList, PipelineGeometryShader::kQuadList}) {
      CAPTURE(static_cast<u32>(type));
      check(type, c, full, scaled);
      check(type, c, w3, scaled);
      check(type, c, rotated, false);
      std::vector<Float4> different_w = full;
      different_w[1] = GuestToClip(placement, 656.5f, 8.5f, 0.5f, 2.0f);
      check(type, c, different_w, false);
    }
    check(PipelineGeometryShader::kSnappedTriangles, c, {full[0], full[1], full[2]}, scaled);
    check(PipelineGeometryShader::kSnappedTriangles, c, {full[1], full[3], full[2]}, scaled);
    check(PipelineGeometryShader::kSnappedTriangles, c, {rotated[0], rotated[1], rotated[2]},
          false);
  }
}

REX_TEST_CASE("The d3d12 geometry shaders give every vertex the flat interpolators of one",
              "[gpu][dxbc][flat_interpolation]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("no software device or shader compiler");
  }
  const std::vector<Float4> positions = {{-0.5f, 0.5f, 0.0f, 1.0f},
                                         {0.5f, 0.5f, 0.0f, 1.0f},
                                         {0.5f, -0.5f, 0.0f, 1.0f},
                                         {-0.5f, -0.5f, 0.0f, 1.0f}};
  const std::vector<Float4> values = {{1.0f, 2.0f, 3.0f, 4.0f},
                                      {5.0f, 6.0f, 7.0f, 8.0f},
                                      {9.0f, 10.0f, 11.0f, 12.0f},
                                      {13.0f, 14.0f, 15.0f, 16.0f}};
  const GuestPixelSnapConstants c = GetViewportConstants(16, 8, 640, 360, 2);
  struct Case {
    PipelineGeometryShader type;
    u32 vertex_count;
    bool snap;
  };
  for (const Case& primitive : {Case{PipelineGeometryShader::kLineList, 2, false},
                                Case{PipelineGeometryShader::kRectangleList, 3, false},
                                Case{PipelineGeometryShader::kRectangleList, 3, true},
                                Case{PipelineGeometryShader::kQuadList, 4, false},
                                Case{PipelineGeometryShader::kQuadList, 4, true},
                                Case{PipelineGeometryShader::kSnappedTriangles, 3, true}}) {
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (primitive.vertex_count != 3) {
      topology = primitive.vertex_count == 2 ? D3D_PRIMITIVE_TOPOLOGY_LINELIST
                                             : D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    }
    const auto emit = [&](u32 interpolators_flat, bool provoking_vertex_last) {
      GeometryShaderKey key;
      key.type = primitive.type;
      key.interpolator_count = 2;
      key.guest_pixel_snap = primitive.snap;
      key.interpolators_flat = interpolators_flat;
      key.provoking_vertex_last = provoking_vertex_last;
      return Emit(device, vertex_shader, key, topology, topology_type,
                  {positions.begin(), positions.begin() + primitive.vertex_count},
                  {values.begin(), values.begin() + primitive.vertex_count},
                  [&](SystemConstants& system) {
                    system.point_screen_diameter_to_ndc_radius[0] = 1.0f / 640.0f;
                    system.point_screen_diameter_to_ndc_radius[1] = 1.0f / 360.0f;
                    std::copy_n(c.ndc_to_guest_scale, 2, system.snap_ndc_to_guest_scale);
                    std::copy_n(c.ndc_to_guest_offset, 2, system.snap_ndc_to_guest_offset);
                    system.snap_quantization = c.quantization;
                    system.snap_center_offset = c.center_offset;
                  });
    };
    for (u32 i = 2; i < 8; ++i) {
      const u32 interpolators_flat = i >> 1;
      const bool provoking_vertex_last = i & 1;
      CAPTURE(static_cast<int>(primitive.type), primitive.snap, interpolators_flat,
              provoking_vertex_last);
      const Float4& flat = values[provoking_vertex_last ? primitive.vertex_count - 1 : 0];
      const std::vector<std::vector<Float4>> smooth = emit(0, provoking_vertex_last);
      const std::vector<std::vector<Float4>> vertices =
          emit(interpolators_flat, provoking_vertex_last);
      REQUIRE(vertices.size() == smooth.size());
      REQUIRE(!vertices.empty());
      for (size_t j = 0; j < vertices.size(); ++j) {
        CHECK(vertices[j][0] == smooth[j][0]);
        CHECK(vertices[j][1] == ((interpolators_flat & 0b01) ? flat : smooth[j][1]));
        CHECK(vertices[j][2] == ((interpolators_flat & 0b10)
                                     ? Float4{flat[3], flat[2], flat[1], flat[0]}
                                     : smooth[j][2]));
      }
    }
  }
}

REX_TEST_CASE("The d3d12 geometry shader splits quads at the vertex of the flat color",
              "[gpu][dxbc][flat_interpolation]") {
  WARPDevice device;
  const std::vector<u8> vertex_shader = WARPDevice::CompileVertexShader(kVertexShader);
  if (!device.IsAvailable() || vertex_shader.empty()) {
    SKIP("no software device or shader compiler");
  }
  const std::vector<Float4> positions = {{0.0f, 0.0f, 0.0f, 1.0f},
                                         {1.0f, 0.0f, 0.0f, 1.0f},
                                         {2.0f, 0.0f, 0.0f, 1.0f},
                                         {3.0f, 0.0f, 0.0f, 1.0f}};
  for (const bool provoking_vertex_last : {false, true}) {
    CAPTURE(provoking_vertex_last);
    GeometryShaderKey key;
    key.type = PipelineGeometryShader::kQuadList;
    key.interpolator_count = 2;
    key.provoking_vertex_last = provoking_vertex_last;
    const std::vector<std::vector<Float4>> vertices =
        Emit(device, vertex_shader, key, D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ,
             D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE, positions, positions, [](SystemConstants&) {});
    // The corners of both triangles, each from its smallest one, keeping the winding.
    std::vector<std::array<u32, 3>> triangles;
    REQUIRE(vertices.size() % 3 == 0);
    for (size_t i = 0; i < vertices.size(); i += 3) {
      std::array<u32, 3> triangle;
      for (size_t j = 0; j < 3; ++j) {
        triangle[j] = static_cast<u32>(vertices[i + j][0][0]);
      }
      std::ranges::rotate(triangle, std::ranges::min_element(triangle));
      triangles.push_back(triangle);
    }
    std::ranges::sort(triangles);
    using Triangles = std::vector<std::array<u32, 3>>;
    CHECK(triangles == (provoking_vertex_last ? Triangles{{0, 1, 3}, {1, 2, 3}}
                                              : Triangles{{0, 1, 2}, {0, 2, 3}}));
  }
}
