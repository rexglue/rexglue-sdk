/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "gpu/xenos/shared_memory.h"
#include <rex/memory.h>
#include "gpu/xenos/host/vulkan/vulkan_upload_buffer_pool.h"
#include "gpu/xenos/vulkan/shared_memory_usage.h"

namespace rex::gpu::vulkan {

class VulkanCommandProcessor;

class VulkanSharedMemory : public SharedMemory {
 public:
  VulkanSharedMemory(VulkanCommandProcessor& command_processor, IPhysicalMemory& memory,
                     IPhysicalWriteWatch& watch, VkPipelineStageFlags guest_shader_pipeline_stages);
  ~VulkanSharedMemory() override;

  bool Initialize();
  void Shutdown(bool from_destructor = false);

  /**
   * Whether uploads of pages a submission has not used yet are recorded ahead of it. Every draw
   * must then request its vertex buffers in its own submission.
   */
  bool HasEarlyUploads() const { return IsTrackingSubmissionPages(); }

  void CompletedSubmissionUpdated();
  void BeginSubmission();
  void EndSubmission();
  /** Records the early uploads of the submission, before its other commands. */
  void RecordEarlyUploads(VkCommandBuffer command_buffer);

  using Usage = SharedMemoryUsage;
  /**
   * Inserts the barrier for a usage change.
   *
   * @param written_range Byte offset and length the usage writes.
   */
  void Use(Usage usage, std::pair<u32, u32> written_range = {});

  VkBuffer GetBuffer() const { return buffer_; }

  /**
   * True when the buffer is imported guest memory: uploads only mark pages valid, and GPU writes
   * land in guest memory once their submission completes.
   */
  bool IsZeroCopy() const { return zero_copy_; }

 protected:
  bool AllocateSparseHostGPUMemoryRange(u32 offset_allocations, u32 length_allocations) override;

  bool UploadRanges(const std::vector<std::pair<u32, u32>>& upload_page_ranges) override;

 private:
  VulkanCommandProcessor& command_processor_;
  VkPipelineStageFlags guest_shader_pipeline_stages_;

  /** Imports a host view of guest memory as the buffer. False leaves nothing to clean up. */
  bool TryInitializeZeroCopy();

  VkBuffer buffer_ = VK_NULL_HANDLE;
  u32 buffer_memory_type_;
  /** One allocation, or every allocation so far when sparse. */
  std::vector<VkDeviceMemory> buffer_memory_;
  /** The guest memory view backing the imported buffer, unmapped after the memory is freed. */
  IPhysicalMemory::HostMapping host_view_;
  bool zero_copy_ = false;
  /** A usage since the last submission end wrote the buffer, which the host may read next. */
  bool written_since_submission_end_ = false;

  Usage last_usage_;
  std::pair<u32, u32> last_written_range_;

  std::unique_ptr<gpu::vulkan::VulkanUploadBufferPool> upload_buffer_pool_;
  std::vector<VkBufferCopy> upload_regions_;

  struct EarlyUpload {
    VkBuffer source;
    VkBufferCopy region;
  };
  /** Copies to other pages each, so in any order. */
  std::vector<EarlyUpload> early_uploads_;
};

}  // namespace rex::gpu::vulkan
