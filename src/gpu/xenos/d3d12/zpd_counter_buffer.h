/**
 * @file        gpu/xenos/d3d12/zpd_counter_buffer.h
 * @brief       The buffer of the occlusion sample counters the ROV pixel shaders add to.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstddef>
#include <cstring>
#include <span>
#include <utility>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
// clang-format on

#include <rex/types.h>

#include "gpu/xenos/zpd_interlock_counter.h"

namespace rex::gpu::d3d12 {

/**
 * The zpd_interlock_counter slots, one per host occlusion query index. The owner pushes the
 * transition barriers and records the copies:
 *
 * - D3D12_RESOURCE_STATE_COPY_DEST to clear a slot when its query begins,
 * - D3D12_RESOURCE_STATE_UNORDERED_ACCESS for draws, which need no barriers between them since the
 *   shaders only add,
 * - D3D12_RESOURCE_STATE_COPY_SOURCE to copy a slot to the readback buffer when its query ends.
 */
class ZpdCounterBuffer {
 public:
  /** Returns false, creating nothing, if an allocation fails. */
  bool Create(ID3D12Device* device, D3D12_HEAP_FLAGS heap_flags, u32 slot_count) {
    Release();
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> zeros;
    const u64 size = u64{zpd_interlock_counter::kSlotBytes} * slot_count;
    void* zeros_mapping = nullptr;
    const D3D12_RANGE read_range = {};
    if (!CreateBuffer(device, size, D3D12_HEAP_TYPE_DEFAULT, heap_flags,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST,
                      buffer) ||
        !CreateBuffer(device, zpd_interlock_counter::kSlotBytes, D3D12_HEAP_TYPE_UPLOAD, heap_flags,
                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, zeros) ||
        FAILED(zeros->Map(0, &read_range, &zeros_mapping))) {
      return false;
    }
    std::memset(zeros_mapping, 0, zpd_interlock_counter::kSlotBytes);
    zeros->Unmap(0, nullptr);
    buffer_ = std::move(buffer);
    zeros_ = std::move(zeros);
    size_ = static_cast<u32>(size);
    state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    return true;
  }

  /** Must not be called while the GPU uses the buffer. */
  void Release() {
    buffer_.Reset();
    zeros_.Reset();
    size_ = 0;
  }

  bool IsCreated() const { return buffer_ != nullptr; }
  ID3D12Resource* Get() const { return buffer_.Get(); }
  u32 GetSize() const { return size_; }

  /** Sets the state the buffer is in after the owner's barrier, returns the one before it. */
  D3D12_RESOURCE_STATES SetState(D3D12_RESOURCE_STATES state) {
    return std::exchange(state_, state);
  }

  /** Calls copy with CopyBufferRegion arguments to clear a slot. */
  template <typename CopyBufferRegion>
  void Clear(u32 slot, CopyBufferRegion&& copy) const {
    copy(buffer_.Get(), UINT64{zpd_interlock_counter::kSlotBytes} * slot, zeros_.Get(), UINT64{0},
         UINT64{zpd_interlock_counter::kSlotBytes});
  }

  /** Calls copy with CopyBufferRegion arguments to copy the counters of a slot to readback. */
  template <typename CopyBufferRegion>
  void CopyToReadback(u32 slot, ID3D12Resource* readback, CopyBufferRegion&& copy) const {
    for (const zpd_interlock_counter::ReadbackCopy& region :
         zpd_interlock_counter::GetReadbackCopies(slot)) {
      copy(readback, UINT64{region.dest_offset}, buffer_.Get(), UINT64{region.source_offset},
           UINT64{sizeof(u32)});
    }
  }

  /** The samples of a slot in the mapped readback buffer. */
  static u64 GetResult(const void* readback_mapping, u32 slot) {
    return zpd_interlock_counter::SumReadbackSlot(
        std::span<const u32, zpd_interlock_counter::kCopies>(
            static_cast<const u32*>(readback_mapping) +
                std::size_t{slot} * zpd_interlock_counter::kCopies,
            zpd_interlock_counter::kCopies));
  }

 private:
  static bool CreateBuffer(ID3D12Device* device, u64 size, D3D12_HEAP_TYPE heap_type,
                           D3D12_HEAP_FLAGS heap_flags, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES state,
                           Microsoft::WRL::ComPtr<ID3D12Resource>& buffer_out) {
    D3D12_HEAP_PROPERTIES heap_properties = {};
    heap_properties.Type = heap_type;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return SUCCEEDED(device->CreateCommittedResource(&heap_properties, heap_flags, &desc, state,
                                                     nullptr, IID_PPV_ARGS(&buffer_out)));
  }

  Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
  /** A slot of zeros in an upload heap. */
  Microsoft::WRL::ComPtr<ID3D12Resource> zeros_;
  u32 size_ = 0;
  D3D12_RESOURCE_STATES state_ = D3D12_RESOURCE_STATE_COPY_DEST;
};

}  // namespace rex::gpu::d3d12
