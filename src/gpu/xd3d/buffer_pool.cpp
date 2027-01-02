/**
 * @file        gpu/xd3d/buffer_pool.cpp
 * @brief       Parts of larger host buffers for the vertex and index data of the title
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/buffer_pool.h"

#include <algorithm>
#include <iterator>

#include <rex/logging/log_category.h>
#include <rex/math.h>

#include "gpu/xd3d/frame_ring.h"
#include "gpu/xd3d/host_device.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kSliceAlignment = 16;
constexpr u32 kBlockSize = 4 * 1024 * 1024;
// A larger slice gets a host buffer of its own.
constexpr u32 kMaxSharedSize = 256 * 1024;
// A shared host buffer stays this long without a slice.
constexpr u64 kMaxEmptySubmits = 256;

constexpr const char* kName = "buffer data";

}  // namespace

std::optional<u32> BufferPool::FreeList::Allocate(u32 size) {
  const auto best = by_size_.lower_bound({size, 0});
  if (best == by_size_.end()) {
    return std::nullopt;
  }
  const auto [range_size, offset] = *best;
  Remove(by_offset_.find(offset));
  if (range_size > size) {
    Add(offset + size, range_size - size);
  }
  return offset;
}

void BufferPool::FreeList::Free(u32 offset, u32 size) {
  const auto next = by_offset_.lower_bound(offset);
  if (next != by_offset_.begin()) {
    if (const auto previous = std::prev(next); previous->first + previous->second == offset) {
      offset = previous->first;
      size += previous->second;
      Remove(previous);
    }
  }
  if (next != by_offset_.end() && next->first == offset + size) {
    size += next->second;
    Remove(next);
  }
  Add(offset, size);
}

void BufferPool::FreeList::Add(u32 offset, u32 size) {
  by_offset_.emplace(offset, size);
  by_size_.emplace(size, offset);
}

void BufferPool::FreeList::Remove(std::map<u32, u32>::iterator range) {
  by_size_.erase({range->second, range->first});
  by_offset_.erase(range);
}

BufferSlice BufferPool::TakeSlice(Block& block, u32 size) {
  const std::optional<u32> offset = block.free.Allocate(size);
  if (!offset) {
    return {};
  }
  ++block.slice_count;
  return {.buffer = block.buffer.get(),
          .offset = *offset,
          .size = size,
          .vertex_buffer_slot = block.vertex_buffer_slot,
          .address = block.address + *offset,
          .memory = block.memory != nullptr ? block.memory + *offset : nullptr};
}

BufferPool::Block* BufferPool::CreateBlock(HostDevice& host, nri::MemoryLocation location,
                                           u32 size) {
  Block block(location, size);
  const NRIFunctions& nri = GetNRI();
  block.buffer =
      host.CreateBuffer({.size = size,
                         .structureStride = {},
                         .usage = nri::BufferUsageBits::VERTEX | nri::BufferUsageBits::INDEX |
                                  nri::BufferUsageBits::SHADER_RESOURCE,
                         .byteAddress = true,
                         .shared = {}},
                        location, kName);
  if (block.buffer == nullptr) {
    return nullptr;
  }
  if (location != nri::MemoryLocation::DEVICE) {
    block.memory = static_cast<std::byte*>(nri.MapBuffer(*block.buffer, 0, nri::WHOLE_SIZE));
    if (block.memory == nullptr) {
      REXGPU_ERROR("Mapping {} bytes for buffers failed", size);
      return nullptr;
    }
  }
  block.address = nri.GetBufferDeviceAddress(*block.buffer);
  if (!host.IsVulkan()) {
    const NRIPtr<nri::Descriptor> view =
        host.CreateBufferView({.buffer = block.buffer.get(),
                               .type = nri::BufferView::BYTE_ADDRESS_BUFFER,
                               .offset = 0,
                               .size = size,
                               .format = {},
                               .structureStride = {}},
                              kName);
    block.vertex_buffer_slot = view != nullptr ? host.AllocateVertexBufferSlot(*view) : 0;
    if (block.vertex_buffer_slot == 0) {
      REXGPU_WARN_FIRST(4,
                        "No descriptor is left for new vertex buffers, shaders cannot read them");
    }
  }
  return &blocks_.emplace_back(std::move(block));
}

BufferSlice BufferPool::Allocate(HostDevice& host, nri::MemoryLocation location, u32 size) {
  const u32 slice_size = rex::AlignUp(std::max(size, 1u), kSliceAlignment);
  const bool shared = slice_size <= kMaxSharedSize;
  if (shared) {
    for (Block& block : blocks_) {
      if (block.location != location || block.size != kBlockSize) {
        continue;
      }
      if (const BufferSlice slice = TakeSlice(block, slice_size)) {
        return slice;
      }
    }
  }
  Block* const block = CreateBlock(host, location, shared ? kBlockSize : slice_size);
  return block != nullptr ? TakeSlice(*block, slice_size) : BufferSlice{};
}

void BufferPool::Free(const FrameRing& frames, BufferSlice& slice) {
  if (slice) {
    freed_.push_back({std::exchange(slice, {}), frames.GetSubmitValue()});
  }
}

void BufferPool::Update(FrameRing& frames) {
  const u64 submit = frames.GetSubmitValue();
  u64 completed = 0;
  auto freed = freed_.begin();
  for (; freed != freed_.end(); ++freed) {
    if (freed->last_use > completed && !frames.IsComplete(freed->last_use)) {
      break;
    }
    completed = freed->last_use;
    const auto block = std::ranges::find_if(blocks_, [&freed](const Block& other) {
      return other.buffer.get() == freed->slice.buffer;
    });
    block->free.Free(freed->slice.offset, freed->slice.size);
    --block->slice_count;
    block->last_use = submit;
  }
  freed_.erase(freed_.begin(), freed);
  std::erase_if(blocks_, [&](Block& block) {
    const u64 kept_submits = block.size == kBlockSize ? kMaxEmptySubmits : 0;
    if (block.slice_count != 0 || block.last_use + kept_submits > submit) {
      return false;
    }
    DestroyBlock(frames, block);
    return true;
  });
}

void BufferPool::Clear(FrameRing& frames) {
  for (Block& block : blocks_) {
    DestroyBlock(frames, block);
  }
  blocks_.clear();
  freed_.clear();
}

void BufferPool::DestroyBlock(FrameRing& frames, Block& block) {
  if (block.vertex_buffer_slot != 0) {
    frames.FreeVertexBufferSlotDeferred(block.vertex_buffer_slot);
  }
  frames.DestroyDeferred(std::move(block.buffer));
}

}  // namespace rex::gpu::xd3d
