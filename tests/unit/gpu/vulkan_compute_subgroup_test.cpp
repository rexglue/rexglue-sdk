/**
 * @file        tests/unit/gpu/vulkan_compute_subgroup_test.cpp
 * @brief       Subgroup size requested for compute pipelines.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <vector>

#include "gpu/xenos/host/vulkan/vulkan_compute_subgroup.h"

using rex::u32;
using rex::gpu::vulkan::GetLocalInvocationCount;
using rex::gpu::vulkan::GetRequiredComputeSubgroupSize;
using rex::gpu::vulkan::SubgroupSizeControl;

namespace {

/** The start of a module up to its first function, with a workgroup of the size. */
std::vector<u32> MakeShader(u32 x, u32 y, u32 z) {
  return {0x07230203, 0x00010000, 0, 10, 0,
          // OpCapability Shader
          (2u << 16) | 17, 1,
          // OpExecutionMode %1 LocalSize x y z
          (6u << 16) | 16, 1, 17, x, y, z,
          // OpFunction
          (5u << 16) | 54, 2, 3, 0, 4};
}

constexpr SubgroupSizeControl kRdna = {
    .enabled = true,
    .min_size = 32,
    .max_size = 64,
    .required_size_stages = VK_SHADER_STAGE_COMPUTE_BIT,
};

}  // namespace

REX_TEST_CASE("SPIR-V workgroup sizes are read from the execution mode", "[gpu][vulkan]") {
  CHECK(GetLocalInvocationCount(MakeShader(8, 8, 1)) == 64);
  CHECK(GetLocalInvocationCount(MakeShader(4, 32, 1)) == 128);
  CHECK(GetLocalInvocationCount({}) == 0);
  // Without the execution mode, with another one, and cut short.
  std::vector<u32> shader = MakeShader(8, 8, 1);
  shader.erase(shader.begin() + 7, shader.begin() + 13);
  CHECK(GetLocalInvocationCount(shader) == 0);
  shader = MakeShader(8, 8, 1);
  shader[9] = 18;
  CHECK(GetLocalInvocationCount(shader) == 0);
  shader = MakeShader(8, 8, 1);
  shader.resize(11);
  CHECK(GetLocalInvocationCount(shader) == 0);
  // An instruction of no words ends the search.
  shader = MakeShader(8, 8, 1);
  shader[5] = 17;
  CHECK(GetLocalInvocationCount(shader) == 0);
}

REX_TEST_CASE("Subgroups of 64 are required where the device has the choice", "[gpu][vulkan]") {
  CHECK(GetRequiredComputeSubgroupSize(kRdna, MakeShader(8, 8, 1)) == 64);
  CHECK(GetRequiredComputeSubgroupSize(kRdna, MakeShader(32, 32, 1)) == 0);
  CHECK(GetRequiredComputeSubgroupSize(kRdna, MakeShader(4, 4, 1)) == 0);
  SubgroupSizeControl control = kRdna;
  control.enabled = false;
  CHECK(GetRequiredComputeSubgroupSize(control, MakeShader(8, 8, 1)) == 0);
  control = kRdna;
  control.required_size_stages = VK_SHADER_STAGE_FRAGMENT_BIT;
  CHECK(GetRequiredComputeSubgroupSize(control, MakeShader(8, 8, 1)) == 0);
  // One size only, 8 to 32, and sizes above.
  for (const auto& [min_size, max_size] :
       {std::array<u32, 2>{32, 32}, {64, 64}, {8, 32}, {128, 256}}) {
    control = kRdna;
    control.min_size = min_size;
    control.max_size = max_size;
    CHECK(GetRequiredComputeSubgroupSize(control, MakeShader(8, 8, 1)) == 0);
  }
}
