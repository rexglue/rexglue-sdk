/**
 * @file        kernel/workspace_heap.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/kernel/heap.h>
#include <rex/kernel/guest_allocator.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform/perf.h>
#include <rex/kernel/types/status.h>

namespace rex::kernel {

namespace {

constexpr u32 kDefaultSize = 384 * 1024;
constexpr u32 kMinimumSize = 256 * 1024;
constexpr u32 kSizeStep = 16 * 1024;
[[maybe_unused]] constexpr const char* kPoolName = "Guest workspace";

}  // namespace

/**
 * Hands out blocks of an offset range, taking the smallest free range that fits. It never touches
 * the memory its ranges cover. The heap locks it.
 */
struct WorkspaceHeap::FreeList {
  /** Size and alignment of every block, in bytes. */
  static constexpr u32 kGranule = 16;

  /**
   * @param range_size The size of the range in bytes, rounded down to kGranule.
   */
  explicit FreeList(u32 range_size) : size(range_size & ~(kGranule - 1)) {
    if (size) {
      AddFree(0, size);
    }
  }

  void AddFree(u32 offset, u32 length) {
    free_by_address.emplace(offset, length);
    free_by_size.emplace(length, offset);
  }

  void RemoveFree(const std::map<u32, u32>::iterator& it) {
    free_by_size.erase({it->second, it->first});
    free_by_address.erase(it);
  }

  /**
   * Takes a block from the smallest free range that holds it.
   *
   * @param bytes The size in bytes, rounded up to kGranule and at least kGranule.
   * @return The offset of the block, a multiple of kGranule, or nothing when no free range fits.
   */
  std::optional<u32> Allocate(u32 bytes) {
    bytes = std::max(bytes, 1u);
    if (bytes > size) {
      return std::nullopt;
    }
    bytes = (bytes + kGranule - 1) & ~(kGranule - 1);
    const auto best = free_by_size.lower_bound({bytes, 0});
    if (best == free_by_size.end()) {
      return std::nullopt;
    }
    const u32 offset = best->second;
    const u32 range_size = best->first;
    RemoveFree(free_by_address.find(offset));
    if (range_size > bytes) {
      AddFree(offset + bytes, range_size - bytes);
    }
    blocks.emplace(offset, bytes);
    allocated += bytes;
    return offset;
  }

  /**
   * Returns a block and joins it with the free ranges next to it.
   *
   * @param offset An offset from Allocate.
   * @return The size of the block in bytes, or nothing when the offset is not a live block.
   */
  std::optional<u32> Free(u32 offset) {
    const auto block = blocks.find(offset);
    if (block == blocks.end()) {
      return std::nullopt;
    }
    const u32 block_size = block->second;
    blocks.erase(block);
    allocated -= block_size;

    u32 start = offset;
    u32 length = block_size;
    const auto next = free_by_address.find(offset + block_size);
    if (next != free_by_address.end()) {
      length += next->second;
      RemoveFree(next);
    }
    const auto after = free_by_address.lower_bound(offset);
    if (after != free_by_address.begin()) {
      const auto previous = std::prev(after);
      if (previous->first + previous->second == offset) {
        start = previous->first;
        length += previous->second;
        RemoveFree(previous);
      }
    }
    AddFree(start, length);
    return block_size;
  }

  u32 size;
  u32 allocated = 0;
  std::map<u32, u32> free_by_address;         /**< Offset to size of each free range. */
  std::set<std::pair<u32, u32>> free_by_size; /**< Size and offset of each free range. */
  std::map<u32, u32> blocks;                  /**< Offset to size of each live block. */
};

WorkspaceHeap::WorkspaceHeap(Key, GuestAddressSpace& memory, u32 base, u32 size)
    : memory_(memory), base_(base), size_(size), free_list_(std::make_unique<FreeList>(size)) {
  std::lock_guard lock(memory_.allocators_mutex_);
  memory_.workspaces_.push_back(this);
}

WorkspaceHeap::~WorkspaceHeap() {
  {
    std::lock_guard lock(memory_.allocators_mutex_);
    std::erase(memory_.workspaces_, this);
  }
  memory_.LookupHeap(base_)->Release(base_);
}

Result<std::unique_ptr<WorkspaceHeap>> WorkspaceHeap::Create(GuestAddressSpace& memory, u32 size) {
  BaseHeap* heap = memory.LookupHeapByType(false, kPageSize4KiB);
  u32 base = 0;
  if (!heap ||
      !heap->Alloc(size, kPageSize4KiB,
                   kMemoryAllocationReserve | kMemoryAllocationCommit | kMemoryAllocationTitle,
                   kMemoryProtectRead | kMemoryProtectWrite, true, &base)) {
    return Err<std::unique_ptr<WorkspaceHeap>>(StatusError(X_STATUS_NO_MEMORY));
  }
  return std::make_unique<WorkspaceHeap>(Key{}, memory, base, size);
}

u32 WorkspaceHeap::ResolveSize(u32 header_size) {
  if (!header_size) {
    return kDefaultSize;
  }
  return rex::RoundUpNonZero(std::max(header_size, kMinimumSize), kSizeStep);
}

u32 WorkspaceHeap::GetSize() const {
  return size_;
}

u32 WorkspaceHeap::GetAllocated() const {
  std::lock_guard lock(mutex_);
  return free_list_->allocated;
}

Result<u32> WorkspaceHeap::Allocate(u32 size, bool zero) {
  size = std::max(size, 1u);
  std::lock_guard lock(mutex_);
  const std::optional<u32> offset = free_list_->Allocate(size);
  if (!offset) {
    return Err<u32>(StatusError(X_STATUS_NO_MEMORY));
  }
  const u32 address = base_ + *offset;
  void* block = memory_.TranslateVirtual(address);
  if (zero) {
    std::memset(block, 0, size);
  }
  REX_PROFILE_ALLOC_NAMED(block, size, kPoolName);
  return address;
}

void WorkspaceHeap::Free(u32 address) {
  if (!address) {
    return;
  }
  if (address < base_ || address - base_ >= size_) {
    REXSYS_WARN("Workspace free of {:#010x} is outside {:#010x}+{:#x}, ignored", address, base_,
                size_);
    return;
  }
  std::lock_guard lock(mutex_);
  if (!free_list_->Free(address - base_)) {
    REXSYS_WARN("Workspace free of {:#010x} is not a live block, ignored", address);
    return;
  }
  REX_PROFILE_FREE_NAMED(memory_.TranslateVirtual(address), kPoolName);
}

}  // namespace rex::kernel
