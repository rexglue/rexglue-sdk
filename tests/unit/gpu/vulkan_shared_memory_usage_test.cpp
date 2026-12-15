/**
 * @file        tests/unit/gpu/vulkan_shared_memory_usage_test.cpp
 * @brief       The barrier scopes of the Vulkan shared memory usages.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/vulkan/shared_memory_usage.h"

using rex::gpu::vulkan::GetSharedMemoryUsageMasks;
using rex::gpu::vulkan::SharedMemoryUsage;
using rex::gpu::vulkan::SharedMemoryUsageMasks;

namespace {

constexpr VkPipelineStageFlags kVertexFragmentStages =
    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags kAllGuestStages =
    kVertexFragmentStages | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
    VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
constexpr VkAccessFlags kWriteAccess = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

}  // namespace

REX_TEST_CASE("A Vulkan resolve into shared memory is a compute shader write", "[gpu][vulkan]") {
  for (VkPipelineStageFlags guest_stages : {kVertexFragmentStages, kAllGuestStages}) {
    SharedMemoryUsageMasks masks =
        GetSharedMemoryUsageMasks(SharedMemoryUsage::kComputeWrite, guest_stages);
    CHECK(masks.stage_mask == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    CHECK(masks.access_mask == VK_ACCESS_SHADER_WRITE_BIT);
  }
}

REX_TEST_CASE("Every writing shared memory usage carries a write access", "[gpu][vulkan]") {
  // A barrier only makes the writes of its source access scope available.
  for (SharedMemoryUsage usage :
       {SharedMemoryUsage::kGuestDrawReadWrite, SharedMemoryUsage::kComputeWrite,
        SharedMemoryUsage::kTransferDestination}) {
    CAPTURE(static_cast<int>(usage));
    CHECK((GetSharedMemoryUsageMasks(usage, kVertexFragmentStages).access_mask & kWriteAccess) !=
          0);
  }
  CHECK((GetSharedMemoryUsageMasks(SharedMemoryUsage::kRead, kVertexFragmentStages).access_mask &
         kWriteAccess) == 0);
}

REX_TEST_CASE("The other shared memory usages keep their masks", "[gpu][vulkan]") {
  SharedMemoryUsageMasks read =
      GetSharedMemoryUsageMasks(SharedMemoryUsage::kRead, kAllGuestStages);
  CHECK(read.stage_mask == (VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | kAllGuestStages |
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT));
  CHECK(read.access_mask ==
        (VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT));

  SharedMemoryUsageMasks draw =
      GetSharedMemoryUsageMasks(SharedMemoryUsage::kGuestDrawReadWrite, kAllGuestStages);
  CHECK(draw.stage_mask == (VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | kAllGuestStages));
  CHECK(draw.access_mask ==
        (VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT));

  SharedMemoryUsageMasks upload =
      GetSharedMemoryUsageMasks(SharedMemoryUsage::kTransferDestination, kAllGuestStages);
  CHECK(upload.stage_mask == VK_PIPELINE_STAGE_TRANSFER_BIT);
  CHECK(upload.access_mask == VK_ACCESS_TRANSFER_WRITE_BIT);
}

REX_TEST_CASE("The scope of every shared memory usage holds each of them", "[gpu][vulkan]") {
  const SharedMemoryUsageMasks all =
      rex::gpu::vulkan::GetAllSharedMemoryUsageMasks(kAllGuestStages);
  for (SharedMemoryUsage usage :
       {SharedMemoryUsage::kRead, SharedMemoryUsage::kGuestDrawReadWrite,
        SharedMemoryUsage::kComputeWrite, SharedMemoryUsage::kTransferDestination}) {
    const SharedMemoryUsageMasks masks = GetSharedMemoryUsageMasks(usage, kAllGuestStages);
    CHECK((all.stage_mask & masks.stage_mask) == masks.stage_mask);
    CHECK((all.access_mask & masks.access_mask) == masks.access_mask);
  }
}

REX_TEST_CASE("A memexporting draw orders earlier guest draw reads before its writes",
              "[gpu][vulkan][memexport]") {
  using rex::gpu::vulkan::GetSharedMemoryUsageBarrier;
  using rex::gpu::vulkan::SharedMemoryUsageBarrier;
  constexpr SharedMemoryUsage kDraw = SharedMemoryUsage::kGuestDrawReadWrite;
  // An earlier draw that wrote nothing still read its indices and vertices from the buffer.
  CHECK(GetSharedMemoryUsageBarrier(kDraw, 0, kDraw, 0x200) ==
        SharedMemoryUsageBarrier::kWrittenRange);
  CHECK(GetSharedMemoryUsageBarrier(kDraw, 0, kDraw, 0) == SharedMemoryUsageBarrier::kNone);
  CHECK(GetSharedMemoryUsageBarrier(kDraw, 0x100, kDraw, 0x200) ==
        SharedMemoryUsageBarrier::kLastWrittenRange);
  CHECK(GetSharedMemoryUsageBarrier(kDraw, 0x100, kDraw, 0) ==
        SharedMemoryUsageBarrier::kLastWrittenRange);
  CHECK(GetSharedMemoryUsageBarrier(SharedMemoryUsage::kRead, 0, kDraw, 0) ==
        SharedMemoryUsageBarrier::kWholeBuffer);
  CHECK(GetSharedMemoryUsageBarrier(kDraw, 0, SharedMemoryUsage::kRead, 0) ==
        SharedMemoryUsageBarrier::kWholeBuffer);
  // Other usages never read what they may overwrite in the same usage.
  for (SharedMemoryUsage usage : {SharedMemoryUsage::kRead, SharedMemoryUsage::kComputeWrite,
                                  SharedMemoryUsage::kTransferDestination}) {
    CAPTURE(static_cast<int>(usage));
    CHECK(GetSharedMemoryUsageBarrier(usage, 0, usage,
                                      usage == SharedMemoryUsage::kRead ? 0 : 0x200) ==
          SharedMemoryUsageBarrier::kNone);
  }
}
