/**
 * @file        gpu/xenos/d3d12/buffer_range_readback.cpp
 * @brief       Copies of buffer ranges into host memory from any thread.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include "gpu/xenos/d3d12/buffer_range_readback.h"

#include <cstring>

#include <rex/logging/log_category.h>

#include "gpu/xenos/host/d3d12/d3d12_objects.h"

namespace rex::gpu::d3d12 {

bool BufferRangeReadback::AwaitQueue(ID3D12Device* device, ID3D12CommandQueue* queue) {
  if (!EnsureFence(device)) {
    return false;
  }
  const u64 fence_value = ++fence_value_;
  // Without an event, SetEventOnCompletion returns once the fence reached the value.
  if (FAILED(queue->Signal(fence_.Get(), fence_value)) ||
      FAILED(fence_->SetEventOnCompletion(fence_value, nullptr))) {
    return false;
  }
  // A removed device reports UINT64_MAX, though the GPU never ran the work.
  return fence_->GetCompletedValue() != UINT64_MAX;
}

bool BufferRangeReadback::Copy(ID3D12Device* device, ID3D12CommandQueue* queue,
                               ID3D12Resource* source, std::span<const PhysicalRange> ranges,
                               D3D12_HEAP_FLAGS heap_flags,
                               const std::function<u32(u32 length)>& buffer_size,
                               const DestinationFunction& get_destination) {
  u32 length = 0;
  for (const PhysicalRange& range : ranges) {
    length += range.length;
  }
  if (!length) {
    return false;
  }
  if (length > buffer_size_ && !EnsureBuffer(device, buffer_size(length), heap_flags)) {
    return false;
  }
  if (!EnsureCommandList(device) || FAILED(command_allocator_->Reset()) ||
      FAILED(command_list_->Reset(command_allocator_.Get(), nullptr))) {
    return false;
  }
  // The source is promoted from the common state, where every buffer is between command lists.
  u64 buffer_offset = 0;
  for (const PhysicalRange& range : ranges) {
    command_list_->CopyBufferRegion(buffer_.Get(), buffer_offset, source, range.address,
                                    range.length);
    buffer_offset += range.length;
  }
  if (FAILED(command_list_->Close())) {
    return false;
  }
  ID3D12CommandList* const command_lists[] = {command_list_.Get()};
  queue->ExecuteCommandLists(1, command_lists);
  if (!AwaitQueue(device, queue)) {
    return false;
  }
  const u8* bytes = mapping_;
  for (const PhysicalRange& range : ranges) {
    if (u8* destination = get_destination(range)) {
      std::memcpy(destination, bytes, range.length);
    }
    bytes += range.length;
  }
  return true;
}

void BufferRangeReadback::Shutdown() {
  if (mapping_) {
    buffer_->Unmap(0, nullptr);
    mapping_ = nullptr;
  }
  buffer_.Reset();
  buffer_size_ = 0;
  command_list_.Reset();
  command_allocator_.Reset();
  fence_.Reset();
  fence_value_ = 0;
}

bool BufferRangeReadback::EnsureFence(ID3D12Device* device) {
  if (!fence_ && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
    REXGPU_ERROR("Failed to create the Direct3D 12 buffer range readback fence");
    return false;
  }
  return true;
}

bool BufferRangeReadback::EnsureCommandList(ID3D12Device* device) {
  if (command_list_) {
    return true;
  }
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&command_allocator_))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, command_allocator_.Get(),
                                       nullptr, IID_PPV_ARGS(&command_list_))) ||
      FAILED(command_list_->Close())) {
    REXGPU_ERROR("Failed to create the Direct3D 12 buffer range readback command list");
    command_list_.Reset();
    command_allocator_.Reset();
    return false;
  }
  return true;
}

bool BufferRangeReadback::EnsureBuffer(ID3D12Device* device, u32 size,
                                       D3D12_HEAP_FLAGS heap_flags) {
  // No copy into the old buffer is in flight, as every copy is awaited.
  if (mapping_) {
    buffer_->Unmap(0, nullptr);
    mapping_ = nullptr;
  }
  buffer_.Reset();
  buffer_size_ = 0;
  D3D12_RESOURCE_DESC buffer_desc;
  objects::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateCommittedResource(&objects::kHeapPropertiesReadback, heap_flags,
                                             &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&buffer_)))) {
    REXGPU_ERROR("Failed to create a {} MB Direct3D 12 buffer range readback buffer", size >> 20);
    return false;
  }
  const D3D12_RANGE read_range = {0, size};
  void* mapping = nullptr;
  if (FAILED(buffer_->Map(0, &read_range, &mapping))) {
    REXGPU_ERROR("Failed to map the Direct3D 12 buffer range readback buffer");
    buffer_.Reset();
    return false;
  }
  mapping_ = static_cast<const u8*>(mapping);
  buffer_size_ = size;
  return true;
}

}  // namespace rex::gpu::d3d12
