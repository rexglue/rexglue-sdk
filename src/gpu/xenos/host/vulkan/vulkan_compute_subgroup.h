/**
 * @file        gpu/xenos/host/vulkan/vulkan_compute_subgroup.h
 * @brief       Subgroup size requested for compute pipelines.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <span>

#include <rex/types.h>
#include "gpu/xenos/host/vulkan/api.h"

namespace rex::gpu::vulkan {

/** The invocations of an 8x8 workgroup, which one subgroup of this size runs. */
inline constexpr u32 kComputeSubgroupSize = 64;

/** Subgroup size control of a device, from VK_EXT_subgroup_size_control or Vulkan 1.3. */
struct SubgroupSizeControl {
  /** The subgroupSizeControl feature is enabled. */
  bool enabled = false;
  u32 min_size = 0;
  u32 max_size = 0;
  VkShaderStageFlags required_size_stages = 0;
};

/** The invocations in a workgroup of a SPIR-V compute shader, or 0 without a LocalSize. */
inline u32 GetLocalInvocationCount(std::span<const u32> spirv) {
  constexpr size_t kHeaderWords = 5;
  constexpr u32 kOpExecutionMode = 16;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kLocalSize = 17;
  for (size_t i = kHeaderWords; i < spirv.size();) {
    const u32 word_count = spirv[i] >> 16;
    const u32 opcode = spirv[i] & 0xFFFF;
    // Execution modes are before the first function.
    if (!word_count || word_count > spirv.size() - i || opcode == kOpFunction) {
      break;
    }
    if (opcode == kOpExecutionMode && word_count == 6 && spirv[i + 2] == kLocalSize) {
      return spirv[i + 3] * spirv[i + 4] * spirv[i + 5];
    }
    i += word_count;
  }
  return 0;
}

/**
 * Returns the subgroup size to require for a compute pipeline: 64 for workgroups of 64
 * invocations where the device has the choice, or 0 to leave it to the driver.
 */
inline u32 GetRequiredComputeSubgroupSize(const SubgroupSizeControl& control,
                                          std::span<const u32> spirv) {
  if (!control.enabled || !(control.required_size_stages & VK_SHADER_STAGE_COMPUTE_BIT) ||
      control.min_size == control.max_size || control.min_size > kComputeSubgroupSize ||
      control.max_size < kComputeSubgroupSize) {
    return 0;
  }
  return GetLocalInvocationCount(spirv) == kComputeSubgroupSize ? kComputeSubgroupSize : 0;
}

}  // namespace rex::gpu::vulkan
