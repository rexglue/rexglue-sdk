/**
 * @file        kernel/shim/heap.h
 * @brief       Heap behind the shim Rtl heap routines
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include <rex/platform.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/ppc/image.h>
#include <rex/types.h>

namespace rex::kernel {
class GuestAddressSpace;
}  // namespace rex::kernel

namespace rex::kernel::shim {

/** The heap that serves the shim Rtl heap routines from guest memory. */
class GuestHeap {
 public:
  /** The smallest size of a segment after the first, unless Init gets another. */
  static constexpr u32 kDefaultGrowthSegmentSize = 64u * 1024u * 1024u;

  /**
   * Creates the heap and its first segment.
   *
   * @param heap_size_bytes The size of the first segment, 0 to add it with the first allocation.
   * @param memory The guest memory the segments are carved from.
   * @param growth_size_bytes The smallest size of a segment after the first.
   * @param limit_bytes The most bytes the blocks and their headers hold together, 0 for no limit.
   */
  bool Init(u32 heap_size_bytes, rex::kernel::GuestAddressSpace* memory,
            u32 growth_size_bytes = kDefaultGrowthSegmentSize, u32 limit_bytes = 0);

  void Shutdown();

  /**
   * Allocates a block.
   *
   * @return The guest address of the block, or 0 when the heap is full.
   */
  u32 Alloc(u32 size, bool zero = false);

  void Free(u32 guest_addr);

  /** Returns the requested size of a block, or 0xFFFFFFFF when the address is not a block. */
  u32 GetSize(u32 guest_addr);

  /**
   * Resizes a block, moving it when it cannot grow in place.
   *
   * @param in_place_only True to fail when the block cannot be resized at its address.
   * @return The guest address of the resized block, or 0 when the heap is full, the size is too
   * large or the block would move.
   */
  u32 Realloc(u32 guest_addr, u32 new_size, bool zero_new = false, bool in_place_only = false);

 private:
  mutable std::mutex mutex_;
  std::vector<std::unique_ptr<rex::kernel::GuestAllocator>> segments_;
  u8* membase_ = nullptr;
  u32 initial_segment_size_ = 0;
  u32 growth_segment_size_ = 0;
  u32 limit_ = 0;
  rex::kernel::GuestAddressSpace* memory_ = nullptr;

  void* GuestToHost(u32 guest_addr) const;
  u32 HostToGuestAddress(void* host_ptr) const;
  bool AllocateSegmentLocked(u32 segment_size_bytes);
  u32 AllocLocked(u32 size, bool zero = false, u64 released = 0);
  bool IsOverLimitLocked(u32 alloc_size, u64 released) const;
  rex::kernel::GuestAllocator* FindSegmentByGuestLocked(u32 guest_addr);
  rex::kernel::GuestAllocator::AllocatorStats GetStatsLocked() const;
};

/** The private heaps of a title, by the handle that the RtlCreateHeap of the title returned. */
class PrivateHeapRegistry {
 public:
  /** Reads the originals of RtlCreateHeap and RtlDestroyHeap from the image of a title. */
  void ReadTitleImage(const ppc::PPCImage& image);

  /** Releases every private heap and resets the state of the title. */
  void Shutdown();

  /**
   * Runs the RtlCreateHeap of the title and adds a private heap for the handle it returns. The
   * first call of a title and a call with a base address add none.
   *
   * @param memory The guest memory the heap is carved from.
   */
  void Create(::PPCContext& ctx, u8* base, rex::kernel::GuestAddressSpace* memory);

  /** Removes the heap of the handle, runs the RtlDestroyHeap of the title and releases the heap. */
  void Destroy(::PPCContext& ctx, u8* base);

  /** True when no handle has a private heap. */
  bool IsEmpty() const { return !has_heaps_.load(std::memory_order_relaxed); }

  /** Returns the private heap of a handle, null when it has none. */
  std::shared_ptr<GuestHeap> Find(u32 handle) const;

 private:
  /** Sets the heap of a handle, null for none, and returns the one it had. */
  std::shared_ptr<GuestHeap> Exchange(u32 handle, std::shared_ptr<GuestHeap> heap);

  std::atomic<bool> has_heaps_{false};
  std::atomic<bool> process_heap_created_{false};
  mutable std::shared_mutex mutex_;
  std::unordered_map<u32, std::shared_ptr<GuestHeap>> heaps_;
  PPCFunc* create_ = nullptr;
  PPCFunc* destroy_ = nullptr;
};

/**
 * Initializes the global shim heap.
 *
 * @param shim_heap_segment_mb The size of the first segment in MiB.
 * @param memory The guest memory the heap is carved from.
 */
bool InitHeap(u32 shim_heap_segment_mb, rex::kernel::GuestAddressSpace* memory);

void ShutdownHeap();

}  // namespace rex::kernel::shim
