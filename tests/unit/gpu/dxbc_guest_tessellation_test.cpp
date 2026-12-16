/**
 * @file        tests/unit/gpu/dxbc_guest_tessellation_test.cpp
 * @brief       Coordinates of the guest tessellator in Direct3D 12 domain shaders.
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
#include <map>
#include <set>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "gpu/xenos/d3d12/tessellation.h"
#include "gpu/xenos/guest_tessellation.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
namespace guest = rex::gpu::guest_tessellation;
using rex::test::Float4;
using rex::xenos::PrimitiveType;
using rex::xenos::TessellationMode;
using HostType = rex::gpu::Shader::HostVertexShaderType;
using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;
namespace corpus = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct Domain {
  HostType type;
  PrimitiveType primitive_type;
  u32 control_points;
};

constexpr Domain kDomains[] = {
    {HostType::kLineDomainCPIndexed, PrimitiveType::kLineList, 2},
    {HostType::kLineDomainPatchIndexed, PrimitiveType::kLinePatch, 1},
    {HostType::kTriangleDomainCPIndexed, PrimitiveType::kTriangleList, 3},
    {HostType::kTriangleDomainPatchIndexed, PrimitiveType::kTrianglePatch, 1},
    {HostType::kQuadDomainCPIndexed, PrimitiveType::kQuadList, 4},
    {HostType::kQuadDomainPatchIndexed, PrimitiveType::kQuadPatch, 1},
};

/** r0 and r1 at the start of the domain shader for every vertex of two patches. */
std::vector<std::pair<Float4, Float4>> Draw(rex::test::WARPDevice& device, const Domain& domain,
                                            f32 level, TessellationMode mode,
                                            bool relative = false) {
  XenosOwner settings;
  std::vector<corpus::Instruction> instructions = {
      corpus::Alu(ucode::AluVectorOpcode::kMax, 2, false, 0b1111, {0, false}, {0, false},
                  {0, true}),
      corpus::Alu(ucode::AluVectorOpcode::kMax, 3, false, 0b1111, {relative ? 0x40u : 0u, true},
                  {relative ? 0x40u : 0u, true}, {0, true}),
      corpus::Export(std::to_underlying(ucode::ExportRegister::kVSPosition), 2),
      corpus::Export(std::to_underlying(ucode::ExportRegister::kVSInterpolator0), 3),
      corpus::Export(std::to_underlying(ucode::ExportRegister::kVSInterpolator0) + 1, 1)};
  const std::vector<rex::u8> shader =
      rex::test::TranslateDXBC(corpus::AssembleExecs(instructions), rex::xenos::ShaderType::kVertex,
                               false, settings, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                               [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                 modification.vertex.host_vertex_shader_type = domain.type;
                                 modification.vertex.interpolator_mask = 0b11;
                                 modification.vertex.tessellation_mode = static_cast<u32>(mode);
                               });
  // Without the guest's coordinates, r0 has those of the host's continuous mode.
  const TessellationMode host_mode =
      mode == TessellationMode::kAdaptive ? TessellationMode::kContinuous : mode;
  rex::test::WARPPatchDraw patches;
  patches.vertex_shader = rex::gpu::d3d12::GetTessellationVertexShader(host_mode);
  patches.hull_shader = rex::gpu::d3d12::GetTessellationHullShader(host_mode, domain.type);
  patches.topology =
      rex::gpu::d3d12::GetTessellationPatchTopology(domain.primitive_type, host_mode);
  for (u32 i = 0; i < domain.control_points * 2; ++i) {
    patches.indices.push_back(i);
  }
  patches.set = [level, host_mode](SystemConstants& system) {
    const bool discrete = host_mode == TessellationMode::kDiscrete;
    system.tessellation_factor_range_min =
        discrete ? guest::GetDiscreteStep(level) : guest::GetContinuousStep(level);
    system.tessellation_factor_range_max = static_cast<f32>(
        discrete ? guest::GetDiscreteSegments(level) : guest::GetContinuousSegments(level));
  };
  patches.constants[0] = {0.0f, 0.0f, 0.5f, 1.0f};
  std::vector<std::pair<Float4, Float4>> vertices;
  for (const std::vector<Float4>& vertex : device.RunPatches(shader, 2, patches)) {
    vertices.emplace_back(vertex[1], vertex[2]);
  }
  return vertices;
}

/** Weights of the control points as the shaders in the XDK documentation compute them. */
std::map<u32, f32> GetWeights(const Domain& domain, const Float4& r0, const Float4& r1) {
  std::map<u32, f32> weights;
  const auto add = [&](f32 index, f32 weight) { weights[static_cast<u32>(index)] += weight; };
  switch (domain.type) {
    case HostType::kLineDomainCPIndexed:
      add(r0[1], 1.0f - r0[0]);
      add(r0[2], r0[0]);
      break;
    case HostType::kLineDomainPatchIndexed:
      add(r0[2] * 4.0f + r0[1], 1.0f - r0[0]);
      add(r0[2] * 4.0f + 1.0f - r0[1], r0[0]);
      break;
    case HostType::kTriangleDomainCPIndexed:
      add(r1[0], r0[2]);
      add(r1[1], r0[1]);
      add(r1[2], r0[0]);
      break;
    case HostType::kTriangleDomainPatchIndexed: {
      constexpr u32 kOrders[][3] = {{0, 1, 2}, {2, 0, 1}, {1, 2, 0}, {},
                                    {0, 2, 1}, {1, 0, 2}, {2, 1, 0}};
      for (u32 i = 0; i < 3; ++i) {
        add(r1[0] * 4.0f + static_cast<f32>(2 - i), r0[kOrders[static_cast<u32>(r1[1])][i]]);
      }
      break;
    }
    default: {
      const bool patch = domain.type == HostType::kQuadDomainPatchIndexed;
      f32 u = r0[patch ? 1 : 0];
      f32 v = r0[patch ? 2 : 1];
      f32 indices[] = {r0[2], r1[0], r1[1], r1[2]};
      if (patch) {
        u = r1[0] == 1.0f || r1[0] == 2.0f ? 1.0f - u : u;
        v = r1[0] >= 2.0f ? 1.0f - v : v;
        for (u32 i = 0; i < 4; ++i) {
          indices[i] = r0[0] * 4.0f + static_cast<f32>(i);
        }
      }
      add(indices[0], (1.0f - u) * (1.0f - v));
      add(indices[1], u * (1.0f - v));
      add(indices[2], u * v);
      add(indices[3], (1.0f - u) * v);
      break;
    }
  }
  return weights;
}

}  // namespace

REX_TEST_CASE("DXBC domain shaders start with the coordinates of the guest tessellator",
              "[gpu][tessellation][dxbc][warp]") {
  REQUIRE_WARP(device);
  for (const Domain& domain : kDomains) {
    const bool line = domain.type == HostType::kLineDomainCPIndexed ||
                      domain.type == HostType::kLineDomainPatchIndexed;
    const bool triangle = domain.type == HostType::kTriangleDomainCPIndexed ||
                          domain.type == HostType::kTriangleDomainPatchIndexed;
    for (const f32 level : {1.0f, 1.5f, 2.0f, 3.0f, 4.5f, 5.0f, 8.75f, 11.0f, 15.0f, 0.99f}) {
      CAPTURE(static_cast<int>(domain.type), level);
      const u32 half = guest::GetContinuousSegments(level) / 2;
      std::vector<f32> positions;
      for (u32 i = 0; i < half; ++i) {
        positions.push_back(static_cast<f32>(i) * guest::GetContinuousStep(level));
      }
      positions.push_back(0.5f);
      std::set<Float4> expected;
      for (size_t i = 0; i < positions.size(); ++i) {
        if (line) {
          expected.insert({positions[i]});
          continue;
        }
        for (size_t j = triangle ? i : 0; j < positions.size(); ++j) {
          if (triangle) {
            const f32 y = std::floor(positions[i] * 0x1p18f / 3.0f + 0.1f) * 0x1p-17f;
            const f32 z = positions[j] - y * 0.5f;
            expected.insert({1.0f - y - z, y, z});
          } else {
            expected.insert({positions[i], positions[j]});
          }
        }
      }

      const auto vertices = Draw(device, domain, level, TessellationMode::kContinuous);
      const auto host_vertices = Draw(device, domain, level, TessellationMode::kAdaptive);
      REQUIRE(vertices.size() == host_vertices.size());
      std::set<Float4> coordinates;
      u32 unexpected = 0;
      f32 farthest = 0.0f;
      for (size_t i = 0; i < vertices.size(); ++i) {
        const auto& [r0, r1] = vertices[i];
        const Float4 coordinate = domain.type == HostType::kQuadDomainPatchIndexed
                                      ? Float4{r0[1], r0[2]}
                                  : line     ? Float4{r0[0]}
                                  : triangle ? Float4{r0[0], r0[1], r0[2]}
                                             : Float4{r0[0], r0[1]};
        coordinates.insert(coordinate);
        unexpected += !expected.contains(coordinate);
        // The same control points have about the same weights as with the host's coordinates.
        const std::map<u32, f32> weights = GetWeights(domain, r0, r1);
        const std::map<u32, f32> host_weights =
            GetWeights(domain, host_vertices[i].first, host_vertices[i].second);
        REQUIRE(std::ranges::equal(weights, host_weights, {}, &std::pair<const u32, f32>::first,
                                   &std::pair<const u32, f32>::first));
        for (const auto& [index, weight] : weights) {
          farthest = std::max(farthest, std::abs(weight - host_weights.at(index)));
        }
      }
      CHECK(unexpected == 0);
      CHECK(coordinates == expected);
      // Evenly spaced at the odd levels, with at most one segment of difference at others.
      const bool even = std::fmod(level, 2.0f) == 1.0f;
      CHECK(farthest < (even ? 0.004f : 1.5f / static_cast<f32>(half * 2)));
      const bool same_relative =
          vertices == Draw(device, domain, level, TessellationMode::kContinuous, true);
      CHECK(same_relative);
    }
  }
}

REX_TEST_CASE("DXBC domain shaders split discretely tessellated triangles into an even grid",
              "[gpu][tessellation][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr Domain kTriangles = {HostType::kTriangleDomainCPIndexed, PrimitiveType::kTriangleList,
                                 3};
  // The numbers of segments to the second and the third vertex.
  using Point = std::array<int, 2>;
  using Triangle = std::array<Point, 3>;
  const auto get_area = [](const Triangle& t) {
    return (t[1][0] - t[0][0]) * (t[2][1] - t[0][1]) - (t[2][0] - t[0][0]) * (t[1][1] - t[0][1]);
  };
  for (int level = 1; level < 16; ++level) {
    CAPTURE(level);
    const int segments = level + 1;
    const auto vertices =
        Draw(device, kTriangles, static_cast<f32>(level) + 0.75f, TessellationMode::kDiscrete);
    std::map<Triangle, int> triangles;
    u32 unexpected = 0;
    for (size_t i = 0; i + 2 < vertices.size(); i += 3) {
      Triangle triangle;
      int first = 0;
      for (size_t j = 0; j < 3; ++j) {
        const auto& [r0, r1] = vertices[i + j];
        const std::map<u32, f32> weights = GetWeights(kTriangles, r0, r1);
        first = static_cast<int>(weights.begin()->first);
        for (size_t k = 0; k < 2; ++k) {
          triangle[j][k] = static_cast<int>(
              std::lround(weights.at(static_cast<u32>(first) + 1 + static_cast<u32>(k)) *
                          static_cast<f32>(segments)));
        }
        // The coordinates of the guest tessellator for this point, from the last vertex.
        const std::array<int, 3> counts = {segments - triangle[j][0] - triangle[j][1],
                                           triangle[j][0], triangle[j][1]};
        const f32 step = static_cast<f32>(1024 / segments) / 1024.0f;
        Float4 expected_r0 = {static_cast<f32>(counts[2]) * step,
                              static_cast<f32>(counts[1]) * step};
        std::array<int, 3> order = {0, 1, 2};
        const auto zeros = std::ranges::count(counts, 0);
        if (zeros == 2) {
          expected_r0 = {counts[2] ? 1.0f : 0.0f, counts[1] ? 1.0f : 0.0f};
        } else if (zeros == 1) {
          const int third = static_cast<int>(std::ranges::find(counts, 0) - counts.begin());
          order = {third, (third + 1) % 3, (third + 2) % 3};
          if (counts[static_cast<size_t>(order[2])] > counts[static_cast<size_t>(order[1])]) {
            std::swap(order[1], order[2]);
          }
          expected_r0[0] = static_cast<f32>(counts[static_cast<size_t>(order[2])]) * step;
          expected_r0[1] = 1.0f - expected_r0[0];
        }
        expected_r0[2] = 1.0f - expected_r0[0] - expected_r0[1];
        for (size_t k = 0; k < 3; ++k) {
          unexpected += r0[k] != expected_r0[k];
          unexpected += r1[k] != static_cast<f32>(first + order[k]);
        }
      }
      const int area = get_area(triangle);
      if (area) {
        // As big as a cell of the grid and facing as the patch.
        unexpected += area != 1;
        std::ranges::rotate(triangle, std::ranges::min_element(triangle));
        // The patches are the same.
        ++triangles[triangle];
      }
    }
    CHECK(unexpected == 0);
    CHECK(triangles.size() == static_cast<size_t>(segments * segments));
    CHECK(
        std::ranges::all_of(triangles, [](const auto& triangle) { return triangle.second == 2; }));
    const bool same_relative = vertices == Draw(device, kTriangles, static_cast<f32>(level) + 0.75f,
                                                TessellationMode::kDiscrete, true);
    CHECK(same_relative);
  }
  // The host's own triangles face the same way.
  const auto host_vertices = Draw(device, kTriangles, 1.0f, TessellationMode::kAdaptive);
  REQUIRE(host_vertices.size() >= 3);
  Triangle triangle;
  for (size_t j = 0; j < 3; ++j) {
    const std::map<u32, f32> weights =
        GetWeights(kTriangles, host_vertices[j].first, host_vertices[j].second);
    triangle[j] = {static_cast<int>(std::lround(weights.at(1) * 1024.0f)),
                   static_cast<int>(std::lround(weights.at(2) * 1024.0f))};
  }
  CHECK(get_area(triangle) > 0);
}
