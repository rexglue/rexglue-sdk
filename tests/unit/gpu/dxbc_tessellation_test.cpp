/**
 * @file        tests/unit/gpu/dxbc_tessellation_test.cpp
 * @brief       Hull shaders and translated domain shaders of tessellated lines on Direct3D 12.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <span>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "gpu/xenos/d3d12/tessellation.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/vulkan/tessellation_glsl.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::d3d12::GetTessellationHullShader;
using rex::gpu::d3d12::GetTessellationPatchTopology;
using rex::gpu::d3d12::GetTessellationVertexShader;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPPatchDraw;
using rex::xenos::PrimitiveType;
using rex::xenos::TessellationMode;
using HostType = rex::gpu::Shader::HostVertexShaderType;
using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;
namespace corpus = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;
using Vector = ucode::AluVectorOpcode;

constexpr u32 kVSPosition = std::to_underlying(ucode::ExportRegister::kVSPosition);
constexpr u32 kVSInterpolator0 = std::to_underlying(ucode::ExportRegister::kVSInterpolator0);

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/**
 * Exports c0 + r0.x * c1 + r0.y * c2 + r0.z * c3 as the position and r0 and r1 as interpolators.
 *
 * @param relative Reads r0 through aL, which puts the registers in an indexable array.
 */
std::vector<u32> RegistersUcode(bool relative) {
  std::vector<corpus::Instruction> instructions = {
      corpus::Alu(Vector::kMax, 2, false, 0b1111, {0, false}, {0, false}, {0, true})};
  // Splats of the lanes X, Y and Z, each component relative to its own lane.
  constexpr u32 kSplats[] = {0b01'10'11'00, 0b10'11'00'01, 0b11'00'01'10};
  for (u32 i = 0; i < 3; ++i) {
    instructions.push_back(corpus::Alu(Vector::kMad, 2, false, 0b1111,
                                       {relative ? 0x40u : 0u, true}, {1 + i, false}, {2, true}));
    instructions.back().words[1] |= kSplats[i] << 16;
  }
  instructions.push_back(corpus::Export(kVSPosition, 2));
  instructions.push_back(corpus::Export(kVSInterpolator0, 0));
  instructions.push_back(corpus::Export(kVSInterpolator0 + 1, 1));
  return corpus::AssembleExecs(instructions);
}

std::vector<u8> TranslateDomainShader(HostType type, bool relative) {
  XenosOwner settings;
  return rex::test::TranslateDXBC(
      RegistersUcode(relative), rex::xenos::ShaderType::kVertex, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [type](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.vertex.host_vertex_shader_type = type;
        modification.vertex.interpolator_mask = 0b11;
      });
}

/** One isoline made of segments, from r0.x of 0 to 1. */
struct Isoline {
  std::vector<f32> u;
  Float4 r0;
};

/** Checks the registers and the positions of the output, and joins its segments. */
std::vector<Isoline> GetIsolines(const std::vector<std::vector<Float4>>& vertices) {
  REQUIRE(vertices.size() % 2 == 0);
  std::vector<Isoline> lines;
  for (size_t i = 0; i < vertices.size(); ++i) {
    const Float4& position = vertices[i][0];
    const Float4& r0 = vertices[i][1];
    CAPTURE(i, position, r0);
    CHECK(position == Float4{2.0f * r0[0] - 1.0f, r0[1] + 256.0f * r0[2], 0.25f, 1.0f});
    CHECK(r0[3] == 0.0f);
    CHECK(vertices[i][2] == Float4{});
    if (i % 2 == 0 && r0[0] == 0.0f) {
      lines.push_back({{0.0f}, r0});
      continue;
    }
    REQUIRE(!lines.empty());
    CHECK((r0[1] == lines.back().r0[1] && r0[2] == lines.back().r0[2]));
    if (i % 2 == 0) {
      CHECK(r0[0] == lines.back().u.back());
    } else {
      CHECK(r0[0] > lines.back().u.back());
      lines.back().u.push_back(r0[0]);
    }
  }
  for (const Isoline& line : lines) {
    CHECK(line.u.back() == 1.0f);
  }
  return lines;
}

struct LineDraw {
  HostType type;
  TessellationMode mode;
  PrimitiveType primitive_type;
  std::vector<u32> indices;
  bool relative = false;
  std::function<void(SystemConstants&)> set;
};

std::vector<Isoline> DrawLines(WARPDevice& device, const LineDraw& draw) {
  WARPPatchDraw patches;
  patches.vertex_shader = GetTessellationVertexShader(draw.mode);
  patches.hull_shader = GetTessellationHullShader(draw.mode, draw.type);
  patches.topology = GetTessellationPatchTopology(draw.primitive_type, draw.mode);
  REQUIRE(patches.hull_shader.pShaderBytecode);
  REQUIRE(patches.topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);
  patches.indices = draw.indices;
  patches.set = draw.set;
  patches.constants[0] = {-1.0f, 0.0f, 0.25f, 1.0f};
  patches.constants[1] = {2.0f, 0.0f, 0.0f, 0.0f};
  patches.constants[2] = {0.0f, 1.0f, 0.0f, 0.0f};
  patches.constants[3] = {0.0f, 256.0f, 0.0f, 0.0f};
  return GetIsolines(
      device.RunPatches(TranslateDomainShader(draw.type, draw.relative), 2, patches));
}

std::vector<f32> EqualSpacing(u32 segments) {
  std::vector<f32> u;
  for (u32 i = 0; i <= segments; ++i) {
    u.push_back(static_cast<f32>(i) / static_cast<f32>(segments));
  }
  return u;
}

/** The tessellator works in 16 bit fixed point. */
void CheckSpacing(const std::vector<f32>& actual, const std::vector<f32>& expected) {
  CAPTURE(actual, expected);
  REQUIRE(actual.size() == expected.size());
  for (size_t i = 0; i < actual.size(); ++i) {
    CHECK(std::abs(actual[i] - expected[i]) <= 1.0f / 32768.0f);
  }
}

}  // namespace

REX_TEST_CASE("The hull shaders take as many control points as their patch topology has",
              "[gpu][tessellation][dxbc]") {
  struct Domain {
    PrimitiveType primitive_type;
    HostType type;
  };
  for (const Domain& domain :
       {Domain{PrimitiveType::kLineList, HostType::kLineDomainCPIndexed},
        Domain{PrimitiveType::kLinePatch, HostType::kLineDomainPatchIndexed},
        Domain{PrimitiveType::kTriangleList, HostType::kTriangleDomainCPIndexed},
        Domain{PrimitiveType::kTrianglePatch, HostType::kTriangleDomainPatchIndexed},
        Domain{PrimitiveType::kQuadList, HostType::kQuadDomainCPIndexed},
        Domain{PrimitiveType::kQuadPatch, HostType::kQuadDomainPatchIndexed}}) {
    for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous,
                                        TessellationMode::kAdaptive}) {
      CAPTURE(static_cast<u32>(domain.type), static_cast<u32>(mode));
      const u32 control_points =
          rex::gpu::vulkan::GetTessellationInputControlPointCount(domain.type, mode);
      const D3D12_SHADER_BYTECODE hull_shader = GetTessellationHullShader(mode, domain.type);
      CHECK((hull_shader.pShaderBytecode != nullptr) == (control_points != 0));
      if (!control_points) {
        continue;
      }
      CHECK(static_cast<u32>(GetTessellationPatchTopology(domain.primitive_type, mode)) ==
            D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + control_points - 1);
      const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
          {static_cast<const u8*>(hull_shader.pShaderBytecode), hull_shader.BytecodeLength});
      const size_t declaration =
          rex::test::FirstIndexOf(stats, {rex::gpu::dxbc::Opcode::kDclInputControlPointCount});
      REQUIRE(declaration < stats.sequence.size());
      CHECK(((stats.code[stats.offsets[declaration]] >> 11) & 0b111111) == control_points);
    }
  }
  CHECK(GetTessellationPatchTopology(PrimitiveType::kPointList, TessellationMode::kDiscrete) ==
        D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);
}

REX_TEST_CASE("DXBC draws tessellated lines as the segments of one isoline",
              "[gpu][tessellation][dxbc][warp]") {
  REQUIRE_WARP(device);
  // Big endian indices, with the offset and the limits of the draw.
  const std::vector<u32> guest_indices = {10, 11, 12, 0xFF00000D, 200, 1};
  std::vector<u32> indices;
  for (const u32 index : guest_indices) {
    indices.push_back(std::byteswap(index));
  }
  const auto set = [](f32 factor) {
    return [factor](SystemConstants& system) {
      system.tessellation_factor_range_min = 1.0f;
      system.tessellation_factor_range_max = factor;
      system.vertex_index_endian = rex::xenos::Endian::k8in32;
      system.vertex_index_offset = 5;
      system.vertex_index_min = 8;
      system.vertex_index_max = 100;
    };
  };
  for (const bool relative : {false, true}) {
    for (const TessellationMode mode :
         {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
      CAPTURE(relative, static_cast<u32>(mode));
      const std::vector<Isoline> lines =
          DrawLines(device, {HostType::kLineDomainCPIndexed, mode, PrimitiveType::kLineList,
                             indices, relative, set(4.0f)});
      REQUIRE(lines.size() == 3);
      constexpr Float4 kLines[] = {
          {0.0f, 15.0f, 16.0f}, {0.0f, 17.0f, 18.0f}, {0.0f, 100.0f, 8.0f}};
      for (size_t i = 0; i < lines.size(); ++i) {
        CAPTURE(i);
        CHECK(lines[i].r0 == kLines[i]);
        CheckSpacing(lines[i].u, EqualSpacing(4));
      }

      // r0 is (u, 0, i0) for line patches.
      const std::vector<Isoline> patches =
          DrawLines(device, {HostType::kLineDomainPatchIndexed, mode, PrimitiveType::kLinePatch,
                             indices, relative, set(2.0f)});
      REQUIRE(patches.size() == 6);
      constexpr f32 kPatches[] = {15.0f, 16.0f, 17.0f, 18.0f, 100.0f, 8.0f};
      for (size_t i = 0; i < patches.size(); ++i) {
        CAPTURE(i);
        CHECK(patches[i].r0 == Float4{0.0f, 0.0f, kPatches[i]});
        CheckSpacing(patches[i].u, EqualSpacing(2));
      }
    }
  }
}

REX_TEST_CASE("DXBC spaces the segments of lines by the tessellation mode",
              "[gpu][tessellation][dxbc][warp]") {
  REQUIRE_WARP(device);
  for (const HostType type : {HostType::kLineDomainCPIndexed, HostType::kLineDomainPatchIndexed}) {
    CAPTURE(static_cast<u32>(type));
    const auto draw = [&](TessellationMode mode, f32 factor) {
      const std::vector<Isoline> lines = DrawLines(
          device,
          {type, mode,
           type == HostType::kLineDomainCPIndexed ? PrimitiveType::kLineList
                                                  : PrimitiveType::kLinePatch,
           type == HostType::kLineDomainCPIndexed ? std::vector<u32>{0, 1} : std::vector<u32>{0},
           false,
           [factor](SystemConstants& system) { system.tessellation_factor_range_max = factor; }});
      REQUIRE(lines.size() == 1);
      return lines[0].u;
    };
    CheckSpacing(draw(TessellationMode::kDiscrete, 1.0f), {0.0f, 1.0f});
    CheckSpacing(draw(TessellationMode::kDiscrete, 5.0f), EqualSpacing(5));
    CheckSpacing(draw(TessellationMode::kDiscrete, 64.0f), EqualSpacing(64));
    CheckSpacing(draw(TessellationMode::kContinuous, 64.0f), EqualSpacing(64));
    // Halfway from 4 to 6 segments, the two new ones in a symmetric place.
    const std::vector<f32> fractional = draw(TessellationMode::kContinuous, 5.0f);
    REQUIRE(fractional.size() == 7);
    std::vector<f32> lengths;
    for (size_t i = 0; i < 6; ++i) {
      lengths.push_back(fractional[i + 1] - fractional[i]);
      CHECK(std::abs(fractional[i] + fractional[6 - i] - 1.0f) <= 1.0f / 32768.0f);
    }
    std::ranges::sort(lengths);
    constexpr f32 kNew = 1.0f / 12.0f;
    constexpr f32 kOld = 5.0f / 24.0f;
    CheckSpacing(lengths, {kNew, kNew, kOld, kOld, kOld, kOld});
  }
}

REX_TEST_CASE("DXBC splits adaptive line patches by the factor of each",
              "[gpu][tessellation][dxbc][warp]") {
  REQUIRE_WARP(device);
  // The host adds 1 to the factors and clamps them.
  std::vector<u32> factors;
  for (const f32 factor : {1.0f, 3.0f, 0.0f, 30.0f}) {
    factors.push_back(std::byteswap(std::bit_cast<u32>(factor)));
  }
  const std::vector<Isoline> lines =
      DrawLines(device, {HostType::kLineDomainPatchIndexed, TessellationMode::kAdaptive,
                         PrimitiveType::kLinePatch, factors, false, [](SystemConstants& system) {
                           system.tessellation_factor_range_min = 2.0f;
                           system.tessellation_factor_range_max = 8.0f;
                           system.vertex_index_endian = rex::xenos::Endian::k8in32;
                           system.vertex_index_offset = 7;
                           system.vertex_index_max = 9;
                         }});
  REQUIRE(lines.size() == 4);
  constexpr u32 kSegments[] = {2, 4, 2, 8};
  constexpr f32 kPatches[] = {7.0f, 8.0f, 9.0f, 9.0f};
  for (size_t i = 0; i < lines.size(); ++i) {
    CAPTURE(i);
    CHECK(lines[i].r0 == Float4{0.0f, 0.0f, kPatches[i]});
    CheckSpacing(lines[i].u, EqualSpacing(kSegments[i]));
  }
}
