/**
 * @file        gpu/xenos/host/d3d12/d3d12_gpu_timestamps.h
 * @brief       Timestamp queries of a Direct3D 12 queue.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <optional>
#include <span>

#include <d3d12.h>
#include <wrl/client.h>

#include <rex/types.h>

namespace rex::gpu::d3d12 {

/** A timestamp query heap and the buffer its results are read from. */
class D3D12GPUTimestamps {
 public:
  using CommandList = ID3D12GraphicsCommandList*;

  /**
   * Creates the heap and the buffer.
   *
   * @param query_count The queries of the heap.
   * @param queue The queue of the command lists, which outlives this object.
   * @return False when the queue has no timestamps or the device is lost.
   */
  bool Initialize(u32 query_count, ID3D12Device* device, ID3D12CommandQueue* queue) {
    UINT64 frequency = 0;
    if (FAILED(device->GetDeviceRemovedReason()) ||
        FAILED(queue->GetTimestampFrequency(&frequency)) || frequency == 0) {
      return false;
    }
    const D3D12_QUERY_HEAP_DESC heap_desc = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, query_count, 0};
    const D3D12_HEAP_PROPERTIES readback = {
        D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC buffer_desc = {};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = sizeof(u64) * query_count;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap_))) ||
        FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&buffer_)))) {
      return false;
    }
    queue_ = queue;
    ns_per_tick_ = 1.0e9 / static_cast<f64>(frequency);
    return true;
  }

  void Shutdown() {
    buffer_.Reset();
    heap_.Reset();
  }

  f64 GetNsPerTick() const { return ns_per_tick_; }

  /** Returns the timestamp bits that the queue writes. */
  static constexpr u32 GetValidBits() { return 64; }

  /** Returns the GPU time now, or empty when the queue does not give it. */
  std::optional<u64> ReadClock() const {
    UINT64 gpu_ticks = 0;
    UINT64 cpu_ticks = 0;
    if (FAILED(queue_->GetClockCalibration(&gpu_ticks, &cpu_ticks))) {
      return std::nullopt;
    }
    return gpu_ticks;
  }

  /** Prepares queries for Write, for which Direct3D 12 needs no command. */
  static void Reset(CommandList /*list*/, u32 /*first*/, u32 /*count*/) {}

  /** Writes the time at which the GPU has completed the commands before this one. */
  void Write(CommandList list, u32 query) const {
    list->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query);
  }

  /** Copies written queries to where Read finds them. */
  void Resolve(CommandList list, u32 first, u32 count) const {
    list->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count, buffer_.Get(),
                           sizeof(u64) * first);
  }

  /**
   * Reads queries after the command list that resolved them has completed.
   *
   * @param ticks Receives one time per query from first on.
   * @return False when the device is lost.
   */
  bool Read(u32 first, std::span<u64> ticks) const {
    const D3D12_RANGE read = {sizeof(u64) * first, sizeof(u64) * (first + ticks.size())};
    void* mapping = nullptr;
    if (FAILED(buffer_->Map(0, &read, &mapping))) {
      return false;
    }
    std::copy_n(static_cast<const u64*>(mapping) + first, ticks.size(), ticks.data());
    const D3D12_RANGE written = {};
    buffer_->Unmap(0, &written);
    return true;
  }

 private:
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
  ID3D12CommandQueue* queue_ = nullptr;
  f64 ns_per_tick_ = 1.0;
};

}  // namespace rex::gpu::d3d12