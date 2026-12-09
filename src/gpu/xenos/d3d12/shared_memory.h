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
#include "gpu/xenos/host/d3d12/d3d12_api.h"
#include "gpu/xenos/host/d3d12/d3d12_upload_buffer_pool.h"

namespace rex::gpu::d3d12 {

class D3D12CommandProcessor;

class D3D12SharedMemory : public SharedMemory {
 public:
  D3D12SharedMemory(D3D12CommandProcessor& command_processor, IPhysicalMemory& memory,
                    IPhysicalWriteWatch& watch);
  ~D3D12SharedMemory() override;

  bool Initialize();
  void Shutdown(bool from_destructor = false);
  void ClearCache() override;

  ID3D12Resource* GetBuffer() const { return buffer_; }
  /**
   * True when the buffer is placed on a heap opened from a host view of guest memory: uploads only
   * mark pages valid, and GPU writes land in guest memory once their submission completes.
   */
  bool IsZeroCopy() const { return zero_copy_; }
  D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const { return buffer_gpu_address_; }

  void CompletedSubmissionUpdated();
  void BeginSubmission();

  // RequestRange can leave the buffer in copy destination state, so it precedes UseFor*.

  /** Makes the buffer usable for vertices, indices and texture untiling. */
  void UseForReading() {
    // Vertex fetch is also allowed in pixel shaders.
    CommitUAVWritesAndTransitionBuffer(D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }
  /** Makes the buffer usable for texture tiling after a resolve. */
  void UseForWriting() {
    CommitUAVWritesAndTransitionBuffer(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  /** Makes the buffer usable as a source for copy commands. */
  void UseAsCopySource() { CommitUAVWritesAndTransitionBuffer(D3D12_RESOURCE_STATE_COPY_SOURCE); }
  /** Makes the buffer usable as a destination for copy commands. */
  void UseAsCopyDestination() {
    CommitUAVWritesAndTransitionBuffer(D3D12_RESOURCE_STATE_COPY_DEST);
  }
  /**
   * Marks UAV writes to the buffer by draws or dispatches, so the next UseForWriting issues a
   * UAV barrier ordering overlapping UAV writes and reads.
   */
  void MarkUAVWritesCommitNeeded() {
    if (buffer_state_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
      buffer_uav_writes_commit_needed_ = true;
    }
  }

  void WriteRawSRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  void WriteRawUAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  /**
   * Writes a typed SRV descriptor. The smallest supported format is 32 bit, from
   * D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP.
   *
   * @param handle Destination CPU descriptor.
   * @param element_size_bytes_pow2 Log2 of the element size in bytes, 2 to 4.
   */
  void WriteUintPow2SRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle, u32 element_size_bytes_pow2);
  void WriteUintPow2UAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle, u32 element_size_bytes_pow2);

 protected:
  bool AllocateSparseHostGPUMemoryRange(u32 offset_allocations, u32 length_allocations) override;

  bool UploadRanges(const std::vector<std::pair<u32, u32>>& upload_page_ranges) override;

 private:
  D3D12CommandProcessor& command_processor_;

  /** Places the buffer on a heap opened from a host view of guest memory. */
  bool TryInitializeZeroCopy();
  /** The guest memory view the imported heap is opened from, unmapped after the heap is gone. */
  IPhysicalMemory::HostMapping host_view_;
  ID3D12Heap* host_view_heap_ = nullptr;
  bool zero_copy_ = false;

  /** The 512 MB tiled buffer. */
  ID3D12Resource* buffer_ = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS buffer_gpu_address_ = 0;
  std::vector<ID3D12Heap*> buffer_tiled_heaps_;
  D3D12_RESOURCE_STATES buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  bool buffer_uav_writes_commit_needed_ = false;
  void CommitUAVWritesAndTransitionBuffer(D3D12_RESOURCE_STATES new_state);

  /** Views in the non shader visible descriptor heap, copied for binding. */
  enum class BufferDescriptorIndex : u8 {
    kRawSRV,
    kR32UintSRV,
    kR32G32UintSRV,
    kR32G32B32A32UintSRV,
    kRawUAV,
    kR32UintUAV,
    kR32G32UintUAV,
    kR32G32B32A32UintUAV,

    kCount,
  };
  ID3D12DescriptorHeap* buffer_descriptor_heap_ = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE buffer_descriptor_heap_start_;

  std::unique_ptr<gpu::d3d12::D3D12UploadBufferPool> upload_buffer_pool_;
};

}  // namespace rex::gpu::d3d12
