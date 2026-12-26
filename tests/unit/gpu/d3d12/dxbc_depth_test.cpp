/**
 * @file        tests/unit/gpu/d3d12/dxbc_depth_test.cpp
 * @brief       Depth that Direct3D 12 draws with the state of the guest registers store.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <format>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>

#include <rex/bit.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/d3d12_warp_draw.h"
#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/d3d12/builtin_geometry_shader.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/float24_round_ps.h"
}  // namespace shaders

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::GeometryShaderKey;
using rex::gpu::PipelineGeometryShader;
using rex::gpu::d3d12::BuildGeometryShader;
using rex::test::WARPDepthDraw;
using rex::test::WARPDevice;
using rex::xenos::PrimitiveType;
using rex::xenos::RegisterFile;
namespace draw_state = rex::gpu::draw_state;
namespace reg = rex::xenos::reg;

constexpr u32 kTargetSize = 8;
/** The clear value, which no draw stores. */
constexpr f32 kUncovered = 1.0f;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

/** Three corners of the middle 4 by 4 pixels at one depth, behind the user clip plane if any. */
std::vector<u8> CompileCorners(f32 depth, u32 user_clip_plane_count) {
  std::string hlsl =
      std::format("#define DEPTH ({})\n#define PLANES {}\n", depth, user_clip_plane_count);
  hlsl += R"(
struct Output {
  float4 position : SV_Position;
#if PLANES
  float plane : SV_ClipDistance;
#endif
};
Output main(uint index : SV_VertexID) {
  Output output;
  output.position = float4(index == 1 ? 0.5 : -0.5, index == 2 ? -0.5 : 0.5, DEPTH, 1);
#if PLANES
  output.plane = -1;
#endif
  return output;
}
)";
  return WARPDevice::CompileVertexShader(hlsl);
}

}  // namespace

REX_TEST_CASE("Rectangles past the near, far and user clip planes are drawn whole", "[gpu]") {
  REQUIRE_WARP(device);
  struct Case {
    f32 depth;
    u32 user_clip_planes;
  };
  for (const Case& test : {Case{1.5f, 0}, Case{-0.5f, 0}, Case{0.5f, 1}}) {
    for (const PrimitiveType type : {PrimitiveType::kRectangleList, PrimitiveType::kTriangleList}) {
      CAPTURE(test.depth, test.user_clip_planes, type);
      auto regs = std::make_unique<RegisterFile>();
      reg::PA_CL_CLIP_CNTL clip{};
      clip.dx_clip_space_def = 1;
      clip.ucp_ena = test.user_clip_planes;
      Write(*regs, clip);
      reg::VGT_DRAW_INITIATOR initiator{};
      initiator.prim_type = type;
      Write(*regs, initiator);

      GeometryShaderKey key;
      key.type = PipelineGeometryShader::kRectangleList;
      key.user_clip_plane_count = rex::BitCount(draw_state::GetUserClipPlanes(*regs));
      WARPDepthDraw draw;
      draw.vertex_shader = CompileCorners(test.depth, key.user_clip_plane_count);
      if (draw.vertex_shader.empty()) {
        SKIP("No shader compiler");
      }
      if (type == PrimitiveType::kRectangleList) {
        BuildGeometryShader(key, draw.geometry_shader);
      }
      draw.max_depth = 0.5f;
      draw.depth_clip = draw_state::IsClippedByPlanes(*regs);
      const std::vector<f32> depths = device.RunDepth(draw, kTargetSize, kTargetSize);
      for (u32 y = 0; y < kTargetSize; ++y) {
        for (u32 x = 0; x < kTargetSize; ++x) {
          CAPTURE(x, y);
          const bool covered =
              type == PrimitiveType::kRectangleList && x >= 2 && x < 6 && y >= 2 && y < 6;
          CHECK(depths[y * kTargetSize + x] ==
                Catch::Approx(covered ? std::clamp(test.depth, 0.0f, 1.0f) * 0.5f : kUncovered));
        }
      }
    }
  }
}

REX_TEST_CASE("A positive float24 polygon offset is added to the stored depth", "[gpu]") {
  using rex::xenos::Register;
  REQUIRE_WARP(device);
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_format = rex::xenos::DepthRenderTargetFormat::kD24FS8;
  Write(*regs, depth_info);
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  mode.poly_offset_back_enable = 1;
  Write(*regs, mode);
  reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  for (const f32 offset : {0.01f, 2.0f}) {
    (*regs)[Register::PA_SU_POLY_OFFSET_FRONT_OFFSET] = std::bit_cast<u32>(offset);
    (*regs)[Register::PA_SU_POLY_OFFSET_BACK_OFFSET] = std::bit_cast<u32>(offset);
    draw_state::HostViewport viewport{};
    viewport.z_max = 0.5f;
    draw_state::OffsetFloat24ViewportDepth(
        draw_state::GetFloat24ViewportPolygonOffset(*regs, true, depth_control, false), false,
        viewport);
    for (const f32 depth : {0.02f, 0.3f, 0.45f, 0.6f}) {
      CAPTURE(offset, depth);
      WARPDepthDraw draw;
      draw.vertex_shader = CompileCorners(depth, 0);
      if (draw.vertex_shader.empty()) {
        SKIP("No shader compiler");
      }
      draw.min_depth = viewport.z_min;
      draw.max_depth = viewport.z_max;
      draw.depth_bias = draw_state::GetD3D10DepthBias(*regs, true, depth_control, false).constant;
      const std::vector<f32> depths = device.RunDepth(draw, kTargetSize, kTargetSize);
      // The host stores half of the guest depth.
      CHECK(depths[2 * kTargetSize + 2] * 2.0f ==
            Catch::Approx(std::min(depth + offset, 1.0f)).epsilon(0.0).margin(0x1p-21));
    }
  }
}

REX_TEST_CASE("DXBC rounds exported float24 depth like the CPU conversion", "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  namespace ucode = rex::xenos::ucode;
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  REQUIRE_WARP(device);
  XenosOwner settings;
  // max oDepth.x, c0, c0.
  const std::vector<u32> words = corpus::AssembleExecs({corpus::Alu(
      ucode::AluVectorOpcode::kMax, std::to_underlying(ucode::ExportRegister::kPSDepth), true,
      0b0001, {0, false}, {0, false}, {0, true})});
  WARPDepthDraw draw;
  draw.vertex_shader = CompileCorners(0.5f, 0);
  if (draw.vertex_shader.empty()) {
    SKIP("No shader compiler");
  }
  draw.pixel_shader = rex::test::TranslateDXBC(
      words, rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, [](Modification& modification) {
        modification.pixel.interpolator_mask = 0;
        modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
      });
  // Ties above even and odd values, their neighbors, denormal 20e4 values and 1.
  for (const u32 depth :
       {0x3F000003u, 0x3F000004u, 0x3F000005u, 0x3F00000Cu, 0x3E028284u, 0x3B008084u, 0x38BC6FE4u,
        0x37FDE010u, 0x37FDE030u, 0x3F7FFFFCu, 0x3F800000u}) {
    CAPTURE(depth);
    draw.constants[0] = {std::bit_cast<f32>(depth), 0.0f, 0.0f, 0.0f};
    const std::vector<f32> depths = device.RunDepth(draw, kTargetSize, kTargetSize);
    CHECK(depths[2 * kTargetSize + 2] * 2.0f ==
          rex::xenos::Float20e4To32(rex::xenos::Float32To20e4(std::bit_cast<f32>(depth), true)));
  }
}

REX_TEST_CASE("The float24 rounding pixel shader rounds depth like the CPU conversion", "[gpu]") {
  REQUIRE_WARP(device);
  // Ties above even and odd values, their neighbors, denormal 20e4 values and 1.
  for (const u32 bits :
       {0x3F000003u, 0x3F000004u, 0x3F000005u, 0x3F00000Cu, 0x3E028284u, 0x3B008084u, 0x38BC6FE4u,
        0x37FDE010u, 0x37FDE030u, 0x3F7FFFFCu, 0x3F800000u}) {
    CAPTURE(bits);
    const f32 guest_depth = std::bit_cast<f32>(bits);
    WARPDepthDraw draw;
    // The vertex shader outputs what the pixel shader declares, with half of the guest depth.
    draw.vertex_shader = WARPDevice::CompileVertexShader(std::format(R"(
struct Output {{
  float4 interpolators[16] : TEXCOORD0;
  float3 point_parameters : TEXCOORD16;
  float4 position : SV_Position;
}};
Output main(uint index : SV_VertexID) {{
  Output output = (Output)0;
  output.position = float4(index == 1 ? 0.5 : -0.5, index == 2 ? -0.5 : 0.5, {:.17g}, 1);
  return output;
}}
)",
                                                                     guest_depth * 0.5f));
    if (draw.vertex_shader.empty()) {
      SKIP("No shader compiler");
    }
    draw.pixel_shader.assign(std::begin(shaders::kFloat24RoundPS),
                             std::end(shaders::kFloat24RoundPS));
    const std::vector<f32> depths = device.RunDepth(draw, kTargetSize, kTargetSize);
    CHECK(depths[2 * kTargetSize + 2] * 2.0f ==
          rex::xenos::Float20e4To32(rex::xenos::Float32To20e4(guest_depth, true)));
  }
}
