/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the usage barrier masks out of VulkanSharedMemory::Use
 */

#pragma once

#include <rex/assert.h>
#include <rex/types.h>

// The same core header configuration as gpu/xenos/host/vulkan/api.h, without the platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan_core.h>

namespace rex::gpu::vulkan {

enum class SharedMemoryUsage : u8 {
  /** Index buffer, vfetch, compute read, transfer source. */
  kRead,
  /** Index buffer, vfetch, memexport. */
  kGuestDrawReadWrite,
  kComputeWrite,
  kTransferDestination,
};

struct SharedMemoryUsageMasks {
  VkPipelineStageFlags stage_mask;
  VkAccessFlags access_mask;
};

/** The barrier scope of a shared memory usage. */
inline SharedMemoryUsageMasks GetSharedMemoryUsageMasks(SharedMemoryUsage usage,
                                                        VkPipelineStageFlags guest_shader_stages) {
  switch (usage) {
    case SharedMemoryUsage::kComputeWrite:
      return {VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT};
    case SharedMemoryUsage::kTransferDestination:
      return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    default:
      break;
  }
  SharedMemoryUsageMasks masks;
  masks.stage_mask = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | guest_shader_stages;
  masks.access_mask = VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
  switch (usage) {
    case SharedMemoryUsage::kRead:
      masks.stage_mask |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
      masks.access_mask |= VK_ACCESS_TRANSFER_READ_BIT;
      break;
    case SharedMemoryUsage::kGuestDrawReadWrite:
      masks.access_mask |= VK_ACCESS_SHADER_WRITE_BIT;
      break;
    default:
      REX_UNHANDLED_CASE(usage);
  }
  return masks;
}

/** The barrier scope of every shared memory usage. */
inline SharedMemoryUsageMasks GetAllSharedMemoryUsageMasks(
    VkPipelineStageFlags guest_shader_stages) {
  SharedMemoryUsageMasks all = {};
  for (SharedMemoryUsage usage :
       {SharedMemoryUsage::kRead, SharedMemoryUsage::kGuestDrawReadWrite,
        SharedMemoryUsage::kComputeWrite, SharedMemoryUsage::kTransferDestination}) {
    const SharedMemoryUsageMasks masks = GetSharedMemoryUsageMasks(usage, guest_shader_stages);
    all.stage_mask |= masks.stage_mask;
    all.access_mask |= masks.access_mask;
  }
  return all;
}

/** Which range a shared memory usage change has to put a barrier on. */
enum class SharedMemoryUsageBarrier : u8 {
  kNone,
  /** A usage change covers all earlier accesses. */
  kWholeBuffer,
  /** The writes of the last usage, which is the same as the new one. */
  kLastWrittenRange,
  /** Only an execution dependency is needed, ordering earlier reads before the new writes. */
  kWrittenRange,
};

inline SharedMemoryUsageBarrier GetSharedMemoryUsageBarrier(SharedMemoryUsage last_usage,
                                                            u32 last_written_size,
                                                            SharedMemoryUsage usage,
                                                            u32 written_size) {
  if (last_usage != usage) {
    return SharedMemoryUsageBarrier::kWholeBuffer;
  }
  if (last_written_size) {
    return SharedMemoryUsageBarrier::kLastWrittenRange;
  }
  // Guest draws also read indices and vertices that a later draw may export over.
  if (usage == SharedMemoryUsage::kGuestDrawReadWrite && written_size) {
    return SharedMemoryUsageBarrier::kWrittenRange;
  }
  return SharedMemoryUsageBarrier::kNone;
}

}  // namespace rex::gpu::vulkan
