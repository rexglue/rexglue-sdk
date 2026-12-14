/**
 * @file        tests/unit/gpu/scaled_lines_test.cpp
 * @brief       Lines one guest pixel wide from the Vulkan line geometry shader at resolution scale.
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
#include <limits>
#include <map>
#include <vector>

#include <catch2/catch_approx.hpp>

#include <rex/settings_registry.h>

#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/vulkan/builtin_geometry_shader.h"
#include "gpu/xenos/vulkan/scaled_line_expansion.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::vulkan::ExpandScaledLine;
using Corners = std::array<std::array<f32, 4>, 4>;
using Positions = std::array<std::array<f32, 4>, 2>;

/**
 * The point_screen_diameter_to_ndc_radius system constant of a draw at a scale with a guest
 * viewport of 1024x512 pixels, exact in binary at any scale.
 */
std::array<f32, 2> HalfPixelNdc(u32 scale) {
  return {static_cast<f32>(scale) / static_cast<f32>(1024 * scale),
          static_cast<f32>(scale) / static_cast<f32>(512 * scale)};
}

/** Host pixels between two clip space positions on each axis, in the 1024x512 guest viewport. */
std::array<f32, 2> HostPixels(const std::array<f32, 4>& a, const std::array<f32, 4>& b, u32 scale) {
  return {(b[0] / b[3] - a[0] / a[3]) * 0.5f * static_cast<f32>(1024 * scale),
          (b[1] / b[3] - a[1] / a[3]) * 0.5f * static_cast<f32>(512 * scale)};
}

struct VulkanOwner : rex::gpu::vulkan::VulkanSettings {
  VulkanOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~VulkanOwner() { REX_SETTINGS().Unregister(*this); }
};

}  // namespace

REX_TEST_CASE("A scaled line is a quad one guest pixel wide across it",
              "[gpu][vulkan][resolution_scale][lines]") {
  for (u32 scale : {1u, 2u, 3u}) {
    CAPTURE(scale);
    std::array<f32, 2> half_pixel_ndc = HalfPixelNdc(scale);
    REQUIRE(half_pixel_ndc[0] == 1.0f / 1024.0f);
    REQUIRE(half_pixel_ndc[1] == 1.0f / 512.0f);
    Corners corners;

    // Horizontal, at W 2: the sides are a guest pixel apart vertically, each end keeps Z and W.
    REQUIRE(ExpandScaledLine(Positions{{{-1.0f, 0.5f, 0.25f, 2.0f}, {1.0f, 0.5f, 0.75f, 2.0f}}},
                             half_pixel_ndc, corners));
    CHECK(corners[0] == std::array<f32, 4>{-1.0f, 0.5f - 2.0f / 512.0f, 0.25f, 2.0f});
    CHECK(corners[1] == std::array<f32, 4>{-1.0f, 0.5f + 2.0f / 512.0f, 0.25f, 2.0f});
    CHECK(corners[2] == std::array<f32, 4>{1.0f, 0.5f - 2.0f / 512.0f, 0.75f, 2.0f});
    CHECK(corners[3] == std::array<f32, 4>{1.0f, 0.5f + 2.0f / 512.0f, 0.75f, 2.0f});
    CHECK(HostPixels(corners[0], corners[1], scale) == std::array<f32, 2>{0.0f, f32(scale)});
    CHECK(HostPixels(corners[0], corners[2], scale) == std::array<f32, 2>{f32(512 * scale), 0.0f});

    // Along +Y: the first side of each end is at +X.
    REQUIRE(ExpandScaledLine(Positions{{{0.25f, -0.5f, 0.0f, 1.0f}, {0.25f, 0.5f, 0.0f, 1.0f}}},
                             half_pixel_ndc, corners));
    CHECK(corners[0] == std::array<f32, 4>{0.25f + 1.0f / 1024.0f, -0.5f, 0.0f, 1.0f});
    CHECK(corners[1] == std::array<f32, 4>{0.25f - 1.0f / 1024.0f, -0.5f, 0.0f, 1.0f});
    CHECK(corners[2] == std::array<f32, 4>{0.25f + 1.0f / 1024.0f, 0.5f, 0.0f, 1.0f});
    CHECK(corners[3] == std::array<f32, 4>{0.25f - 1.0f / 1024.0f, 0.5f, 0.0f, 1.0f});
    CHECK(HostPixels(corners[1], corners[0], scale) == std::array<f32, 2>{f32(scale), 0.0f});

    // Diagonal in screen space, though not in NDC with the 2:1 viewport: still a guest pixel
    // wide, across the line in screen space.
    REQUIRE(ExpandScaledLine(Positions{{{0.0f, 0.0f, 0.0f, 1.0f}, {0.25f, 0.5f, 0.0f, 1.0f}}},
                             half_pixel_ndc, corners));
    std::array<f32, 2> across = HostPixels(corners[0], corners[1], scale);
    CHECK(across[0] == Catch::Approx(-f32(scale) / std::sqrt(2.0f)));
    CHECK(across[1] == Catch::Approx(f32(scale) / std::sqrt(2.0f)));
    std::array<f32, 2> along = HostPixels(corners[0], corners[2], scale);
    CHECK(along[0] * across[0] + along[1] * across[1] == Catch::Approx(0.0f).margin(1e-3));
  }
}

REX_TEST_CASE("Scaled lines of zero length or with a NaN draw nothing",
              "[gpu][vulkan][resolution_scale][lines]") {
  Corners corners;
  CHECK_FALSE(ExpandScaledLine(Positions{{{0.5f, 0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 2.0f}}},
                               HalfPixelNdc(2), corners));
  f32 nan = std::numeric_limits<f32>::quiet_NaN();
  CHECK_FALSE(ExpandScaledLine(Positions{{{nan, 0.5f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f}}},
                               HalfPixelNdc(2), corners));
}

namespace {

struct Instruction {
  spv::Op op;
  std::vector<u32> operands;
};

std::vector<Instruction> Parse(const std::vector<u32>& words) {
  std::vector<Instruction> instructions;
  REQUIRE(words.size() > 5);
  for (size_t i = 5; i < words.size();) {
    u32 count = words[i] >> 16;
    REQUIRE(count != 0);
    REQUIRE(i + count <= words.size());
    instructions.push_back(
        {static_cast<spv::Op>(words[i] & 0xFFFF),
         std::vector<u32>(words.begin() + static_cast<std::ptrdiff_t>(i + 1),
                          words.begin() + static_cast<std::ptrdiff_t>(i + count))});
    i += count;
  }
  return instructions;
}

std::vector<u32> BuildLineGeometryShader(u32 interpolator_count, u32 user_clip_plane_count) {
  rex::gpu::vulkan::GeometryShaderKey key;
  key.type = rex::gpu::vulkan::PipelineGeometryShader::kLineList;
  key.interpolator_count = interpolator_count;
  key.user_clip_plane_count = user_clip_plane_count;
  return rex::gpu::vulkan::BuildGeometryShader(key,
                                               rex::gpu::SPIRVShaderTranslator::Features(true));
}

}  // namespace

REX_TEST_CASE("The line geometry shader turns each line into a strip of 4 vertices",
              "[gpu][vulkan][resolution_scale][lines]") {
  for (u32 user_clip_plane_count : {0u, 2u}) {
    CAPTURE(user_clip_plane_count);
    std::vector<Instruction> instructions =
        Parse(BuildLineGeometryShader(3, user_clip_plane_count));
    std::map<u32, u32> execution_modes;
    std::map<spv::Op, u32> counts;
    for (const Instruction& instruction : instructions) {
      ++counts[instruction.op];
      if (instruction.op == spv::OpExecutionMode) {
        execution_modes[instruction.operands[1]] =
            instruction.operands.size() > 2 ? instruction.operands[2] : 0;
      }
    }
    CHECK(execution_modes.count(static_cast<u32>(spv::ExecutionModeInputLines)));
    CHECK(execution_modes.count(static_cast<u32>(spv::ExecutionModeOutputTriangleStrip)));
    CHECK(execution_modes.at(static_cast<u32>(spv::ExecutionModeOutputVertices)) == 4);
    CHECK(execution_modes.at(static_cast<u32>(spv::ExecutionModeInvocations)) == 1);
    CHECK(counts[spv::OpEmitVertex] == 4);
    CHECK(counts[spv::OpEndPrimitive] == 1);
    // The 3 interpolators of each of the 4 vertices.
    CHECK(counts[spv::OpStore] == 4 * (3 + 1 + (user_clip_plane_count ? 1 : 0)));
  }
}

REX_TEST_CASE("Scaled lines one guest pixel wide are off unless set",
              "[gpu][vulkan][resolution_scale][lines][settings]") {
  VulkanOwner settings;
  CHECK_FALSE(settings.resolution_scale_wide_lines.Get());
  CHECK(settings.resolution_scale_wide_lines.GetDefaultText() == "false");
}
