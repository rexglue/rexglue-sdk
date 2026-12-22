/**
 * @file        tests/unit/gpu/dxbc_depth_test.cpp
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
#include <format>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>

#include <rex/bit.h>
#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "d3d12_warp_draw.h"
#include "gpu/xenos/d3d12/builtin_geometry_shader.h"
#include "gpu/xenos/draw_state.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::gpu::d3d12::BuildGeometryShader;
using rex::gpu::d3d12::GeometryShaderKey;
using rex::gpu::d3d12::PipelineGeometryShader;
using rex::test::WARPDepthDraw;
using rex::test::WARPDevice;
using rex::xenos::PrimitiveType;
using rex::xenos::RegisterFile;
namespace draw_state = rex::gpu::draw_state;
namespace reg = rex::xenos::reg;

constexpr u32 kTargetSize = 8;
/** The clear value, which no draw stores. */
constexpr f32 kUncovered = 1.0f;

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
