/**
 * @file        gpu/xenos/d3d12/buffer_range_readback.h
 * @brief       Copies of buffer ranges into host memory from any thread.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <functional>
#include <span>

#include <rex/guest.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "gpu/xenos/host/d3d12/d3d12_api.h"

namespace rex::gpu::d3d12 {

/**
 * Copies buffer ranges into host memory, or waits for the queue, with a command list, a fence and a
 * readback buffer of its own. The calling thread need not be the one recording submissions, but
 * only one may call at a time.
 */
class BufferRangeReadback : public rex::NonCopyable {
 public:
  /** Returns where a range goes, or null to skip it. */
  using DestinationFunction = std::function<u8*(PhysicalRange range)>;

  /** Waits until the GPU completed everything the queue got before the call. */
  bool AwaitQueue(ID3D12Device* device, ID3D12CommandQueue* queue);

  /**
   * Copies ranges of a buffer once the GPU completed everything the queue got before the call.
   *
   * @param source The buffer, which is in the common state between command lists, as every buffer.
   * @param heap_flags Flags of the readback buffer's heap.
   * @param buffer_size The size of a new readback buffer for a byte count, at least the count.
   * @return False when the ranges were not copied.
   */
  bool Copy(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* source,
            std::span<const PhysicalRange> ranges, D3D12_HEAP_FLAGS heap_flags,
            const std::function<u32(u32 length)>& buffer_size,
            const DestinationFunction& get_destination);

  /** Releases everything. Every copy is awaited, so nothing is in flight. */
  void Shutdown();

 private:
  bool EnsureFence(ID3D12Device* device);
  bool EnsureCommandList(ID3D12Device* device);
  bool EnsureBuffer(ID3D12Device* device, u32 size, D3D12_HEAP_FLAGS heap_flags);

  Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
  u64 fence_value_ = 0;
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> command_allocator_;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list_;
  Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
  const u8* mapping_ = nullptr;
  u32 buffer_size_ = 0;
};

}  // namespace rex::gpu::d3d12
