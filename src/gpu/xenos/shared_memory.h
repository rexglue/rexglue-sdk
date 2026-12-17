/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <rex/memory.h>
#include <rex/platform/lock_order.h>
#include <rex/guest.h>
#include <rex/types.h>
#include <rex/utility.h>
#include "gpu/xenos/submission_page_tracker.h"
#include "gpu/xenos/xenos_export.h"

namespace rex::gpu {

/**
 * Manages memory for unconverted textures, resolve targets, vertex and index buffers that shaders
 * access by guest physical address, tracked per system page.
 */
class REX_GPU_XENOS_API SharedMemory : public rex::NonCopyable, public IPhysicalWriteListener {
 public:
  static constexpr u32 kBufferSizeLog2 = 29;
  static constexpr u32 kBufferSize = 1 << kBufferSizeLog2;

  virtual ~SharedMemory();
  /** Implementations call it from their ClearCache. */
  virtual void ClearCache();
  void SetSystemPageFlagsValidWithGPUDataWritten();
  void InvalidateAllPages();

  using GlobalWatchCallback = void (*)(void* context, u32 address_first, u32 address_last,
                                       bool invalidated_by_gpu);
  using GlobalWatchHandle = void*;
  /**
   * Registers a callback invoked when the GPU memory copy is invalidated by the CPU, or by the GPU
   * when triggered explicitly such as by a resolve. It fires for memory the GPU emulation did not
   * use, such as when the title changes the protection of a range containing the watched range.
   * The callback runs with the memory watch lock held.
   *
   * @param callback_context The context passed to the callback.
   */
  GlobalWatchHandle RegisterGlobalWatch(GlobalWatchCallback callback, void* callback_context);
  void UnregisterGlobalWatch(GlobalWatchHandle handle);
  using WatchCallback = void (*)(void* context, void* data, u64 argument, bool invalidated_by_gpu);
  using WatchHandle = void*;
  /**
   * Registers a callback invoked when the range is invalidated in the GPU memory copy, firing in
   * the same cases as RegisterGlobalWatch. The callback runs with the memory watch lock held and
   * must not watch or unwatch ranges. The watch is cancelled after the callback and the handle
   * becomes invalid.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   * @param callback The callback to invoke.
   * @param callback_context The subsystem pointer, for example the texture cache.
   * @param callback_data The object, for example a texture.
   * @param callback_argument Subsystem or object specific data.
   */
  WatchHandle WatchMemoryRange(const ScopeGuard& lock, u32 start, u32 length,
                               WatchCallback callback, void* callback_context, void* callback_data,
                               u64 callback_argument);

  /**
   * Takes the memory watch lock that guards page validity, watches and the texture state that
   * watch callbacks update.
   */
  ScopeGuard AcquireLock() const { return write_watch_.LockWriteWatches(); }
  /**
   * Removes a watch while the caller holds the lock. A watch fires and is removed under the same
   * lock, so a caller that reads its handle under the lock never removes a fired watch again.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   * @param handle The watch to remove, not yet fired.
   */
  void UnwatchMemoryRange(const ScopeGuard& lock, WatchHandle handle);

  /**
   * Uploads new data for ranges that changed and makes the host GPU memory backing them resident.
   * Takes no lock when every page is valid.
   *
   * @param ranges The ranges as start and length pairs.
   */
  bool RequestRanges(const std::pair<u32, u32>* ranges, size_t count);
  bool RequestRange(u32 start, u32 length);

  /**
   * Marks the range as modified by the CPU and invalidates GPU written pages inside it. Unless
   * exact_range or exact write invalidation is set, the range widens to the nearest GPU written
   * pages within its 64-page block. Called with the memory watch lock held.
   *
   * @param exact_range True to invalidate only the pages in the range.
   * @return The invalidated range as start address and length.
   */
  PhysicalRange OnPhysicalWrite(PhysicalRange range, bool exact_range) override;

  /**
   * Makes a CPU write fault invalidate only its pages instead of widening to the nearest GPU
   * written pages. Takes the memory watch lock.
   */
  void SetExactWriteInvalidation(bool exact);

  /**
   * Returns a count that grows each time pages may lose their valid state other than by a GPU
   * write, as on a CPU write. A caller that saw the same count before its last request knows no
   * requested page has been invalidated since. Takes no lock.
   */
  u64 GetInvalidationGeneration() const {
    return invalidation_generation_.load(std::memory_order_acquire);
  }

  /**
   * Marks the range as containing GPU generated data such as resolves. It triggers modification
   * callbacks, makes the range valid so pages are not copied from main memory until the CPU
   * modifies them, and protects it. RequestRange must run before the GPU writes, so the CPU data is
   * loaded into the parts of touched pages that the writes leave intact.
   */
  void RangeWrittenByGPU(u32 start, u32 length);

  /**
   * Records a store of the command processor to guest memory. Fetches see it after
   * ApplyCommandProcessorWrites, as on the console after a fetch cache invalidate. Runs on the GPU
   * thread.
   */
  void RangeWrittenByCommandProcessor(u32 start, u32 length);

  /**
   * Invalidates the pages of the recorded command processor stores, except the ones holding data
   * the GPU wrote. Runs on the GPU thread, also before the GPU writes memory.
   */
  void ApplyCommandProcessorWrites();

  /**
   * Returns true when every page of the range holds the current guest data, uploaded or written by
   * the GPU and not invalidated by the CPU since.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   * @param start The first byte of the range.
   * @param length The range length in bytes.
   * @return True when no page of the range is invalid.
   */
  bool IsRangeValid(const ScopeGuard& lock, u32 start, u32 length) const;

  /**
   * Returns true when any page of the range holds data the GPU wrote rather than a copy of guest
   * memory.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   * @param start The first byte of the range.
   * @param length The range length in bytes.
   */
  bool IsRangeGPUWritten(const ScopeGuard& lock, u32 start, u32 length) const;

  /**
   * Returns the number of GPU writes so far, for WasRangeWrittenByGPUSince.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   */
  u64 GetGPUWriteCount([[maybe_unused]] const ScopeGuard& lock) const { return gpu_write_count_; }

  /**
   * Returns true when the GPU wrote any page of the range since GetGPUWriteCount returned
   * write_count, or when that was too many writes ago to tell.
   *
   * @param lock The lock from AcquireLock, held by the caller.
   * @param write_count A value GetGPUWriteCount returned.
   * @param start The first byte of the range.
   * @param length The range length in bytes.
   */
  bool WasRangeWrittenByGPUSince(const ScopeGuard& lock, u64 write_count, u32 start,
                                 u32 length) const;

  IPhysicalMemory& GetMemory() const { return physical_memory_; }

 protected:
  /**
   * Starts recording the pages each submission requests or writes, for IsUploadBeforeUse. Every
   * read and write of the GPU must then request its range in the submission that makes it. Runs on
   * the GPU thread, as the functions below.
   */
  void TrackSubmissionPages();
  bool IsTrackingSubmissionPages() const { return submission_pages_.has_value(); }
  /** Forgets the pages of the last submission. */
  void ClearSubmissionPages();
  /**
   * For UploadRanges, whether no command recorded in the submission uses any page to upload, so
   * the copies give the same result before the whole submission.
   */
  bool IsUploadBeforeUse() const { return upload_before_use_; }

  SharedMemory(IPhysicalMemory& memory, IPhysicalWriteWatch& watch);
  /** Implementations call it from their initialization. */
  void InitializeCommon();
  void InitializeSparseHostGPUMemory(u32 granularity_log2);
  /** Runs last in implementation shutdown and in the destructor. */
  void ShutdownCommon();

  /** Sparse allocations are 4 MB. */
  static constexpr u32 kHostGPUMemoryOptimalSparseAllocationLog2 = 22;
  static_assert(kHostGPUMemoryOptimalSparseAllocationLog2 <= kBufferSizeLog2);

  u32 GetPageSizeLog2() const { return page_size_log2_; }

  u32 GetHostGPUMemorySparseGranularityLog2() const {
    return host_gpu_memory_sparse_granularity_log2_;
  }

  /**
   * Allocates a range of sparse host GPU memory. Allocations in the host buffer are aligned the
   * same way as in guest physical memory. A 64 KB allocation can represent 0-64 KB, 64-128 KB and
   * 128-192 KB of guest memory, but not 16-80 KB.
   *
   * @param offset_allocations The offset of the range in allocations.
   * @param length_allocations The length of the range in allocations.
   */
  virtual bool AllocateSparseHostGPUMemoryRange(u32 offset_allocations, u32 length_allocations);

  /**
   * Marks the memory range as updated and protects it.
   *
   * @param written_by_gpu True when the range holds GPU written data.
   */
  void MarkRangeValid(u32 start, u32 length, bool written_by_gpu);

  /**
   * Uploads a range of host pages, only when the sparse host GPU memory allocation succeeded. The
   * ranges are page granular and sorted by address.
   *
   * @param upload_page_ranges The page ranges as start and count pairs.
   */
  virtual bool UploadRanges(const std::vector<std::pair<u32, u32>>& upload_page_ranges) = 0;

 private:
  IPhysicalMemory& physical_memory_;
  IPhysicalWriteWatch& write_watch_;

  /** Log2 of the system page size, the invalidation granularity. */
  u32 page_size_log2_;

  bool AllocateHostGPUMemory(u32 start, u32 length);

  /**
   * Returns true when every page of the range is valid, without taking the lock. Runs on the GPU
   * thread only.
   *
   * @param start The first byte of the range, in bounds.
   * @param length The range length in bytes, not zero.
   */
  bool AreAllPagesValidUnlocked(u32 start, u32 length);
  /** Like AreAllPagesValidUnlocked, for at least one page of the range. */
  bool IsAnyPageValidUnlocked(u32 page_first, u32 page_last);

  /**
   * Finds the pages of sorted, merged ranges that are not valid, and uploads them.
   *
   * @param merged The ranges as start and length pairs, in bounds, sorted and not overlapping.
   * @param merged_count The number of ranges.
   * @param request_count The number of ranges that were requested, for the profile plot.
   * @return Whether the upload succeeded.
   */
  bool UploadMergedRanges(const std::pair<u32, u32>* merged, size_t merged_count,
                          size_t request_count);
  /** Marks the pages of a range the GPU uses, when they are tracked. */
  void NoteSubmissionUse(u32 start, u32 length);
  std::optional<SubmissionPageTracker> submission_pages_;
  bool upload_before_use_ = false;

  u32 host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;
  std::vector<u64> host_gpu_memory_sparse_allocated_;
  u32 host_gpu_memory_sparse_allocations_ = 0;
  u32 host_gpu_memory_sparse_used_bytes_ = 0;

  ScopeGuard write_listener_;
  bool write_listener_registered_ = false;
  /** Guarded by the memory watch lock. */
  bool exact_write_invalidation_ = false;
  /** Grows after pages are invalidated other than by a GPU write. */
  std::atomic<u64> invalidation_generation_{0};

  /** Ranges to upload, generated by RequestRanges. */
  std::vector<std::pair<u32, u32>> upload_ranges_;
  /** Ranges merged by RequestRanges, used only on the GPU thread. */
  std::vector<std::pair<u32, u32>> merged_ranges_;

  static constexpr size_t kMaxCommandProcessorWrites = 64;
  /** First and last pages of the command processor stores not applied, for the GPU thread. */
  std::vector<std::pair<u32, u32>> command_processor_writes_;

  // Members below are guarded by the memory watch lock.

  /**
   * Pages whose buffer contents are in sync with guest memory. Written under the lock through
   * atomic_ref so the GPU thread can also read it without the lock.
   */
  std::vector<u64> system_page_flags_valid_;
  std::vector<u64> system_page_flags_valid_and_gpu_written_;
  u32 num_system_page_flags_ = 0;

  /** First and last pages of the latest GPU writes, at the write count modulo the size. */
  static constexpr u32 kGPUWriteHistorySize = 4096;
  std::vector<std::pair<u32, u32>> gpu_write_history_ =
      std::vector<std::pair<u32, u32>>(kGPUWriteHistorySize);
  u64 gpu_write_count_ = 0;
  /** Requires the lock from AcquireLock. */
  void RecordGPUWrite(u32 page_first, u32 page_last) {
    gpu_write_history_[gpu_write_count_++ % kGPUWriteHistorySize] = {page_first, page_last};
  }

  struct GlobalWatch {
    GlobalWatchCallback callback;
    void* callback_context;
  };
  std::vector<std::unique_ptr<GlobalWatch>> global_watches_;
  struct WatchNode;
  struct WatchRange {
    union {
      struct {
        WatchCallback callback;
        void* callback_context;
        void* callback_data;
        u64 callback_argument;
        WatchNode* node_first;
        u32 page_first;
        u32 page_last;
      };
      WatchRange* next_free;
    };
  };
  /**
   * Node for faster checking of watches when pages are written. All 512 MB are split into equally
   * sized buckets, then ranges are checked linearly.
   */
  struct WatchNode {
    union {
      struct {
        WatchRange* range;
        /** Link to another node of this watched range in the next bucket. */
        WatchNode* range_node_next;
        /** Links to nodes of other watched ranges in the bucket. */
        WatchNode* bucket_node_previous;
        WatchNode* bucket_node_next;
      };
      WatchNode* next_free;
    };
  };
  static constexpr u32 kWatchBucketSizeLog2 = 22;
  static constexpr u32 kWatchBucketCount = 1 << (kBufferSizeLog2 - kWatchBucketSizeLog2);
  WatchNode* watch_buckets_[kWatchBucketCount] = {};
  /** Pool sizes for WatchRanges and WatchNodes. */
  static constexpr u32 kWatchRangePoolSize = 8192;
  static constexpr u32 kWatchNodePoolSize = 8192;
  std::vector<std::unique_ptr<WatchRange[]>> watch_range_pools_;
  std::vector<std::unique_ptr<WatchNode[]>> watch_node_pools_;
  u32 watch_range_current_pool_allocated_ = 0;
  u32 watch_node_current_pool_allocated_ = 0;
  WatchRange* watch_range_first_free_ = nullptr;
  WatchNode* watch_node_first_free_ = nullptr;
  /** Triggers the global and per range watches, removing the triggered range watches. */
  void FireWatches(u32 page_first, u32 page_last, bool invalidated_by_gpu);
  void FireWatchesLocked(u32 page_first, u32 page_last, bool invalidated_by_gpu);
  /** Unlinks and frees the range and its nodes. Requires the lock from AcquireLock. */
  void UnlinkWatchRange(WatchRange* range);
};

}  // namespace rex::gpu
