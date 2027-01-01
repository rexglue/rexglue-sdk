/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        kernel/heap.h
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/memory/virtual_memory.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/platform/lock_order.h>
#include <rex/types.h>

namespace rex::kernel {

inline constexpr u32 kPageSize4KiB = 4 * 1024;

/** The large page size and title allocation granularity, in bytes. */
inline constexpr u32 kPageSize64KiB = 64 * 1024;

inline constexpr u32 kPageSize16MiB = 16 * 1024 * 1024;

class TitleRuntime;

}  // namespace rex::kernel

namespace rex::kernel::detail {

/**
 * The alignment a guest pointer to T must have, 1 for void and function types.
 *
 * @tparam IsOpaque True when T has no alignment.
 */
template <typename T, bool IsOpaque = std::is_void_v<T> || std::is_function_v<T>>
struct PointeeAlignment {
  static constexpr u32 kValue = 1;
};

/** The alignment a guest pointer to T must have. */
template <typename T>
struct PointeeAlignment<T, false> {
  static constexpr u32 kValue = static_cast<u32>(alignof(T));
};

/** What a checked access to guest memory reads. */
struct GuestMapping {
  u8* membase; /**< The guest virtual membase. */
  /**
   * The current protection of each 4 KiB page of the 4 GiB address space, 0 in no heap and on an
   * uncommitted page.
   */
  const std::atomic<u8>* page_access;
};

/** Returns the end of the guest address space heap that holds the address, 0 when none does. */
constexpr u32 GetHeapEnd(u32 address) {
  if (address < 0x40000000) {
    return 0x40000000;
  }
  if (address < 0x7F000000) {
    return 0x7F000000;
  }
  if (address < 0x80000000 || address >= 0xFFD00000) {
    return 0;
  }
  if (address < 0x90000000) {
    return 0x90000000;
  }
  if (address < 0xA0000000) {
    return 0xA0000000;
  }
  if (address < 0xC0000000) {
    return 0xC0000000;
  }
  if (address < 0xE0000000) {
    return 0xE0000000;
  }
  return 0xFFD00000;
}

/** True when a heap of the guest address space holds the address. */
inline bool IsHeapAddress(u32 address) {
  return GetHeapEnd(address) != 0;
}

/** True when a heap holds the address and its page grants every required bit. */
inline bool IsPageAccessible(const std::atomic<u8>* page_access, u32 address, u32 required) {
  return (page_access[address >> 12].load(std::memory_order_acquire) & required) == required &&
         (required != 0 || IsHeapAddress(address));
}

/**
 * Translates a guest virtual address to a host pointer only when the title could access it.
 *
 * @return The host pointer, null when the address is 0, misaligned, in no heap, or on a page that
 * lacks a required bit.
 */
template <typename T>
T TryTranslateGuest(const GuestMapping& mapping, u32 address, u32 required) {
  static_assert(std::is_pointer_v<T>, "TryTranslateVirtual returns a pointer type");
  constexpr u32 kAlignment = PointeeAlignment<std::remove_pointer_t<T>>::kValue;
  if (address == 0 || address % kAlignment != 0 ||
      !IsPageAccessible(mapping.page_access, address, required)) {
    return nullptr;
  }
  return rex::memory::GuestToHostPointer<T>(mapping.membase, address);
}

/** Pointers into the kernel library that each binary reads without a call. */
struct RuntimeSlots {
  /** Set from Initialize of the guest address space to its destructor. */
  std::atomic<const GuestMapping*> process_mapping;
  /** Set while GetProcessRuntime returns a runtime. */
  std::atomic<const GuestMapping*> title_mapping;
  /** The runtime GetProcessRuntime returns. */
  std::atomic<TitleRuntime*> runtime;
};

/** Returns the slots, which exist for the life of the process. Cold. */
REX_KERNEL_API const RuntimeSlots& GetRuntimeSlots();

/** The slots as GetRuntimeSlots returns them, one copy for each binary. */
inline constinit std::atomic<const RuntimeSlots*> kept_runtime_slots{nullptr};

/** Returns the slots without a call after the first one in a binary. */
inline const RuntimeSlots& GetKeptRuntimeSlots() {
  const RuntimeSlots* slots = kept_runtime_slots.load(std::memory_order_relaxed);
  if (slots == nullptr) [[unlikely]] {
    slots = &GetRuntimeSlots();
    kept_runtime_slots.store(slots, std::memory_order_relaxed);
  }
  return *slots;
}

/** Returns the mapping of the guest address space, null when none exists. */
inline const GuestMapping* GetGuestMapping() {
  return GetKeptRuntimeSlots().process_mapping.load(std::memory_order_acquire);
}

/** Returns the mapping of the guest address space of the process runtime, null without one. */
inline const GuestMapping* GetTitleGuestMapping() {
  return GetKeptRuntimeSlots().title_mapping.load(std::memory_order_acquire);
}

}  // namespace rex::kernel::detail

namespace rex::kernel {

class GuestAllocator;
class GuestAddressSpace;
class WorkspaceHeap;
class KernelPool;

/** Selects the heap that Alloc takes memory from and what it counts the pages as. */
enum SystemHeapFlag : u8 {
  kSystemHeapVirtual = 1 << 0,
  kSystemHeapPhysical = 1 << 1,
  /** Counts the pages against the title budget. */
  kSystemHeapTitle = 1 << 2,

  kSystemHeapDefault = kSystemHeapVirtual,
};

/** The system heap interface XAM allocates from. */
class ISystemHeap {
 public:
  virtual ~ISystemHeap() = default;

  /**
   * Allocates memory for the system.
   *
   * @param system_heap_flags SystemHeapFlag bits.
   */
  virtual u32 Alloc(u32 size, u32 alignment = 0x20, u32 system_heap_flags = kSystemHeapDefault) = 0;

  /**
   * Frees memory allocated with Alloc.
   *
   * @param out_region_size Receives the size of the freed region.
   */
  virtual void Free(u32 address, u32* out_region_size = nullptr) = 0;

  [[nodiscard]] virtual bool IsAddressMapped(u32 address) const = 0;

  /**
   * Allocates contiguous physical memory for the title. Free releases it.
   *
   * @param size The size in bytes, rounded up to the page size.
   * @param page_size The page size in bytes: 4 KiB, 64 KiB or 16 MiB.
   * @param protect MemoryProtectFlag bits.
   * @param min_address The lowest acceptable physical address.
   * @param max_address The highest acceptable physical address.
   * @param alignment The alignment in bytes, rounded up to the page size.
   * @return The base address, or 0 when no memory is available.
   */
  virtual u32 AllocPhysical(u32 size, u32 page_size, u32 protect, u32 min_address, u32 max_address,
                            u32 alignment) = 0;
};

enum class HeapType : u8 {
  kGuestVirtual,
  kGuestXEX, /**< Memory that executable images are mapped into. */
  kGuestPhysical,
};

enum MemoryAllocationFlag : u8 {
  kMemoryAllocationReserve = 1 << 0,
  kMemoryAllocationCommit = 1 << 1,
  /** Counts the newly committed pages against the title memory budget. */
  kMemoryAllocationTitle = 1 << 2,
};

enum MemoryProtectFlag : u8 {
  kMemoryProtectRead = 1 << 0,
  kMemoryProtectWrite = 1 << 1,
  kMemoryProtectNoCache = 1 << 2,
  kMemoryProtectWriteCombine = 1 << 3,

  kMemoryProtectNoAccess = 0,
};

/** Equivalent to the Win32 MEMORY_BASIC_INFORMATION struct. */
struct HeapRegionInfo {
  u32 base_address; /**< Base address of the queried pages. */
  /** Base address of the allocation range that contains base_address. */
  u32 allocation_base;
  /** Protection when the region was first allocated. */
  u32 allocation_protect;
  /** Size in bytes when the region was first allocated. */
  u32 allocation_size;
  /** Size in bytes from base_address of the pages with identical attributes. */
  u32 region_size;
  /** Commit, free or reserve state of the pages. */
  u32 state;
  u32 protect; /**< Current protection, MemoryProtectFlag bits. */
};

union PageEntry {
  u64 qword; /**< The whole entry read or written as one 64 bit value. */
  struct {
    /** Base page of the allocated region in pages of the heap's page size. */
    u64 base_address : 20;
    /** Page count of the allocated region in pages of the heap's page size. */
    u64 region_page_count : 20;
    /** MemoryProtectFlag bits given at allocation. */
    u64 allocation_protect : 4;
    /** MemoryProtectFlag bits as of the last Protect. */
    u64 current_protect : 4;
    /** MemoryAllocationFlag bit mask of the page state. */
    u64 state : 2;
    /** Set on a committed page that counts against the title memory budget. */
    u64 title : 1;
    u64 reserved : 13;
  };
};
static_assert(sizeof(PageEntry) == 8);

class REX_EXPORT_TYPE_INFO BaseHeap {
 public:
  /** Does not release committed pages, which Dispose does. */
  REX_KERNEL_API virtual ~BaseHeap();

  /** Returns the heap offset relative to membase, without the host_address_offset adjustment. */
  u32 GetHeapBase() const { return heap_base_; }

  u32 GetHeapSize() const { return heap_size_; }

  u32 GetPageSize() const { return page_size_; }

  HeapType GetHeapType() const { return heap_type_; }

  /**
   * Returns the offset added to guest addresses to get host addresses, excluding membase.
   */
  u32 GetHostAddressOffset() const { return host_address_offset_; }

  /** Translates an offset from the heap base to a host pointer. */
  template <typename T = u8*>
  T TranslateRelative(size_t relative_address) const {
    return reinterpret_cast<T>(membase_ + heap_base_ + host_address_offset_ + relative_address);
  }

  /** Disposes and decommits all memory and clears the page table. */
  REX_KERNEL_API virtual void Dispose();

  u32 GetTotalPageCount() const { return static_cast<u32>(page_table_.size()); }

  u32 GetUnreservedPageCount() const { return unreserved_page_count_; }

  u32 GetReservedPageCount() const { return GetTotalPageCount() - GetUnreservedPageCount(); }

  u32 GetCommittedPages() const { return committed_pages_.load(std::memory_order_relaxed); }

  /**
   * Plots the committed bytes on the profiler graph. Does nothing for a heap that views another.
   */
  REX_KERNEL_API void PlotProfile() const;

  /**
   * Allocates pages anywhere in the heap. Fails when not enough contiguous pages are found.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down True to allocate from the top of the heap.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API virtual bool Alloc(u32 size, u32 alignment, u32 allocation_type, u32 protect,
                                    bool top_down, u32* out_address);

  /**
   * Allocates pages at an address. Fails when the pages are allocated.
   *
   * @param base_address Guest address to allocate at.
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   */
  REX_KERNEL_API virtual bool AllocFixed(u32 base_address, u32 size, u32 alignment,
                                         u32 allocation_type, u32 protect);

  /**
   * Allocates pages within an address range. Fails when not enough contiguous pages are found.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down True to allocate from the top of the range.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API virtual bool AllocRange(u32 low_address, u32 high_address, u32 size, u32 alignment,
                                         u32 allocation_type, u32 protect, bool top_down,
                                         u32* out_address);

  /**
   * Allocates from the system portion, the top of a virtual heap. A physical heap uses Alloc.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down True to allocate from the top of the heap.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API virtual bool AllocSystemRange(u32 size, u32 alignment, u32 allocation_type,
                                               u32 protect, bool top_down, u32* out_address);

  /** Decommits pages in the given range. Partially overlapped pages are decommitted. */
  REX_KERNEL_API virtual bool Decommit(u32 address, u32 size);

  /**
   * Decommits and releases pages in the given range. Partially overlapped pages are released.
   *
   * @param out_region_size Receives the size of the released region.
   */
  REX_KERNEL_API virtual bool Release(u32 address, u32* out_region_size = nullptr);

  /**
   * Releases the pages of a range inside one region, trimming or splitting it. Partially
   * overlapped pages are released. Only for a heap whose regions need no parent heap.
   *
   * @param size Size of the range in bytes, not 0.
   * @param out_address Receives the guest address of the first released page.
   * @param out_size Receives the size of the released pages in bytes.
   * @return True on success, false when the range is not all inside one allocated region.
   */
  REX_KERNEL_API bool ReleaseRange(u32 address, u32 size, u32* out_address, u32* out_size);

  /**
   * Modifies the protection mode of pages within the given range.
   *
   * @param protect MemoryProtectFlag bits.
   * @param old_protect Receives the previous protection.
   */
  REX_KERNEL_API virtual bool Protect(u32 address, u32 size, u32 protect,
                                      u32* old_protect = nullptr);

  /**
   * Returns information about the given region of pages.
   *
   * @param out_info Receives the region information.
   */
  REX_KERNEL_API bool QueryRegionInfo(u32 base_address, HeapRegionInfo* out_info);

  /**
   * Returns the size of the region containing the given address.
   *
   * @param out_size Receives the size in bytes.
   */
  REX_KERNEL_API bool QuerySize(u32 address, u32* out_size);

  /**
   * Returns the current protection mode of the region containing the given address.
   *
   * @param out_protect Receives the MemoryProtectFlag bits.
   */
  bool QueryProtect(u32 address, u32* out_protect) {
    u32 state;
    return QueryProtect(address, out_protect, &state);
  }

  /**
   * Returns the current protection mode and the state of the page containing the given address.
   *
   * @param out_protect Receives the MemoryProtectFlag bits.
   * @param out_state Receives the MemoryAllocationFlag bits of the page state.
   */
  bool QueryProtect(u32 address, u32* out_protect, u32* out_state) {
    const u32 page_number = (address - heap_base_) >> page_size_shift_;
    if (page_number >= page_table_.size()) {
      LogQueryProtectOutOfRange();
      *out_protect = 0;
      *out_state = 0;
      return false;
    }
    PageEntry page_entry;
    page_entry.qword =
        std::atomic_ref<u64>(page_table_[page_number].qword).load(std::memory_order_acquire);
    *out_protect = page_entry.current_protect;
    *out_state = page_entry.state;
    return true;
  }

  /**
   * Returns the strictest readability and writability for the range, no access on an uncommitted
   * page.
   */
  REX_KERNEL_API rex::memory::PageAccess QueryRangeAccess(u32 low_address, u32 high_address);

  /**
   * Returns the host access for a host page, the union of the committed title protection of its
   * guest pages. A write watched page stays read only. The caller holds the heap mutex and, when
   * guest pages are smaller than host pages, the memory watch lock.
   *
   * @param host_page_number Host page number from the heap host base, with GetHostAddressOffset().
   */
  REX_KERNEL_API rex::memory::PageAccess GetHostPageAccess(u32 host_page_number) const;

  /**
   * Reapplies the host access the heap grants to a faulting host page, under the heap mutex. The
   * caller holds the memory watch lock.
   *
   * @param is_write True for a write, false for a read.
   * @return True when the heap allows the access and the host page now permits it.
   */
  REX_KERNEL_API bool ReapplyHostPageAccess(void* host_address, bool is_write);

 protected:
  friend class PhysicalHeap;

  REX_KERNEL_API BaseHeap();

  /**
   * Returns the union of the committed guest protection of the guest pages in a host page, ignoring
   * write watches. The caller holds the same locks as for GetHostPageAccess.
   *
   * @param host_page_number Host page number from the heap host base, with GetHostAddressOffset().
   * @return The host access the guest protection allows.
   */
  REX_KERNEL_API rex::memory::PageAccess GetHostPageGuestAccess(u32 host_page_number) const;

  /**
   * Reconciles host page access with guest page protection. The caller holds the memory watch lock
   * when guest pages are smaller than host pages.
   *
   * @param start_page_number First guest page of the range.
   * @param end_page_number Last guest page of the range.
   * @return True when the host protection was updated.
   */
  REX_KERNEL_API bool SyncHostPageAccess(u32 start_page_number, u32 end_page_number);

  /**
   * Takes the memory watch lock for operations that reconcile host page access.
   *
   * @return The held lock, or an empty lock when guest pages are at least host page sized.
   */
  REX_KERNEL_API virtual std::unique_lock<rex::platform::RankedMutex> AcquireHostPageReconcileLock()
      const;

  /**
   * Returns the first address of the range reserved for system allocations, the end of the heap for
   * a heap without a reserved range. Title allocations end one byte below it.
   */
  REX_KERNEL_API u32 GetSystemRangeBase() const;

  REX_KERNEL_API bool AllocFixedLocked(u32 base_address, u32 size, u32 alignment,
                                       u32 allocation_type, u32 protect);

  REX_KERNEL_API bool AllocRangeLocked(u32 low_address, u32 high_address, u32 size, u32 alignment,
                                       u32 allocation_type, u32 protect, bool top_down,
                                       u32* out_address);

  REX_KERNEL_API bool DecommitLocked(u32 address, u32 size);

  REX_KERNEL_API bool ReleaseLocked(u32 address, u32* out_region_size);

  REX_KERNEL_API bool ReleaseRangeLocked(u32 address, u32 size, u32* out_address, u32* out_size);

  REX_KERNEL_API bool ProtectLocked(u32 address, u32 size, u32 protect, u32* old_protect);

  /**
   * Checks that a range can be protected: it is not empty, lies inside the heap, stays in one
   * region and is committed. The caller holds heap_mutex_.
   *
   * @param address The first address of the range.
   * @param size The size of the range in bytes.
   * @param out_start_page The page number holding the first byte.
   * @param out_end_page The page number holding the last byte.
   * @return True when the range can be protected.
   */
  REX_KERNEL_API bool CheckProtectRangeLocked(u32 address, u32 size, u32* out_start_page,
                                              u32* out_end_page);

  /**
   * Reports whether a host page is write watched, so SyncHostPageAccess and ProtectLocked must not
   * give write access to it. Only PhysicalHeap tracks this.
   *
   * @return True when the page is watched.
   */
  virtual bool IsHostPageWriteWatched([[maybe_unused]] u32 host_page_number) const { return false; }

  /**
   * Counts a page as committed and reports it to the profiler memory pool of the heap.
   */
  REX_KERNEL_API void OnPageCommitted(u32 page_number);

  /**
   * Counts a page as decommitted and reports it to the profiler memory pool of the heap.
   */
  REX_KERNEL_API void OnPageDecommitted(u32 page_number);

  /**
   * Writes a page table entry, then the access byte of each 4 KiB page it covers, 0 for an
   * uncommitted page. The caller holds the heap mutex.
   */
  REX_KERNEL_API void StorePageEntry(u32 page_number, PageEntry entry);

  /**
   * Initializes the heap properties and allocates the page table.
   *
   * @param heap_base The heap offset relative to membase.
   * @param host_address_offset The offset added to guest addresses to give host addresses.
   */
  REX_KERNEL_API void Initialize(kernel::GuestAddressSpace* memory, u8* membase, HeapType heap_type,
                                 u32 heap_base, u32 heap_size, u32 page_size,
                                 u32 host_address_offset = 0);

  kernel::GuestAddressSpace*
      memory_; /**< Guest address space that owns the heap, source of the host page size. */
  u8* membase_;
  HeapType heap_type_;
  u32 heap_base_;
  u32 heap_size_;
  u32 page_size_;
  /** Base 2 logarithm of page_size_, shifts a heap offset into a page number. */
  u32 page_size_shift_ = 0;
  /** Offset added to guest addresses to give host addresses, given to Initialize. */
  u32 host_address_offset_;
  u32 unreserved_page_count_ = 0;
  /** Number of committed pages, changed with the heap mutex held. */
  std::atomic<u32> committed_pages_{0};
  /** Profiler memory pool of the heap, null for a heap that views the memory of another heap. */
  const char* profile_pool_ = nullptr;
  const char* profile_plot_ = nullptr;
  std::recursive_mutex heap_mutex_; /**< Guards the page table and the counters of the heap. */
  std::vector<PageEntry> page_table_;
  /** The access bytes of the address space, null for the heap of the physical membase. */
  std::atomic<u8>* page_access_ = nullptr;

 private:
  REX_KERNEL_API void LogQueryProtectOutOfRange() const;
};

class REX_EXPORT_TYPE_INFO VirtualHeap : public BaseHeap {
 public:
  REX_KERNEL_API VirtualHeap();
  REX_KERNEL_API ~VirtualHeap() override;

  /**
   * Initializes the heap properties and allocates the page table.
   *
   * @param heap_base The heap offset relative to membase.
   */
  REX_KERNEL_API void Initialize(kernel::GuestAddressSpace* memory, u8* membase, HeapType heap_type,
                                 u32 heap_base, u32 heap_size, u32 page_size);
};

/**
 * A heap for memory mapped to physical ranges, used by hardware wired to memory. It allocates
 * through a parent heap in the guest virtual address space, 1:1 with the physical address space.
 */
class REX_EXPORT_TYPE_INFO PhysicalHeap : public BaseHeap {
 public:
  REX_KERNEL_API PhysicalHeap();
  REX_KERNEL_API ~PhysicalHeap() override;

  /**
   * Initializes the heap properties and allocates the page table.
   *
   * @param heap_base The heap offset relative to membase.
   * @param parent_heap The heap that performs allocation in the guest virtual address space.
   */
  REX_KERNEL_API void Initialize(kernel::GuestAddressSpace* memory, u8* membase, HeapType heap_type,
                                 u32 heap_base, u32 heap_size, u32 page_size,
                                 VirtualHeap* parent_heap);

  /**
   * Allocates pages in the parent heap and maps them at the matching address of this heap. A commit
   * then calls the write listeners for the whole range, watched or not.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down Ignored, allocation always runs from the top of the heap.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API bool Alloc(u32 size, u32 alignment, u32 allocation_type, u32 protect,
                            bool top_down, u32* out_address) override;
  /**
   * Allocates pages at the given address in the parent heap and in this heap. A commit of pages the
   * parent heap did not have committed then calls the write listeners for the whole range.
   *
   * @param base_address Guest address to allocate at.
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   */
  REX_KERNEL_API bool AllocFixed(u32 base_address, u32 size, u32 alignment, u32 allocation_type,
                                 u32 protect) override;
  /**
   * Allocates pages within an address range in the parent heap and in this heap. A commit then
   * calls the write listeners for the whole range, watched or not.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down True to allocate from the top of the range.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API bool AllocRange(u32 low_address, u32 high_address, u32 size, u32 alignment,
                                 u32 allocation_type, u32 protect, bool top_down,
                                 u32* out_address) override;
  /**
   * Allocates with Alloc, as physical heaps have no system portion.
   *
   * @param allocation_type MemoryAllocationFlag bits.
   * @param protect MemoryProtectFlag bits.
   * @param top_down Ignored, allocation always runs from the top of the heap.
   * @param out_address Receives the allocated guest address.
   */
  REX_KERNEL_API bool AllocSystemRange(u32 size, u32 alignment, u32 allocation_type, u32 protect,
                                       bool top_down, u32* out_address) override;
  /**
   * Decommits pages in the parent heap and in this heap, first calling the write listeners for
   * the whole range, watched or not.
   */
  REX_KERNEL_API bool Decommit(u32 address, u32 size) override;
  /**
   * Releases the region in the parent heap and in this heap, first calling the write listeners
   * for the whole range, watched or not.
   *
   * @param out_region_size Receives the size of the released region.
   */
  REX_KERNEL_API bool Release(u32 base_address, u32* out_region_size = nullptr) override;
  /**
   * Changes protection in the parent heap and in this heap. When the range becomes writable, it
   * invalidates the watched pages and arms the pages watched while the title could not write them.
   *
   * @param protect MemoryProtectFlag bits.
   * @param old_protect Receives the previous protection.
   */
  REX_KERNEL_API bool Protect(u32 address, u32 size, u32 protect,
                              u32* old_protect = nullptr) override;

  /**
   * Enables write invalidation notifications for the system pages of a physical range.
   *
   * @param enable_invalidation_notifications True to notify when the title writes the range.
   * @param enable_data_providers True to enable data providers, which are unsupported.
   */
  REX_KERNEL_API void EnableAccessCallbacks(u32 physical_address, u32 length,
                                            bool enable_invalidation_notifications,
                                            bool enable_data_providers);
  /**
   * Triggers the physical memory access callbacks of the watched pages in a range.
   *
   * @param unwatch_exact_range True to unwatch only the requested range.
   * @param unprotect True to restore host write access.
   * @return True when any page in the range was watched.
   */
  REX_KERNEL_API bool TriggerCallbacks(u32 virtual_address, u32 length, bool is_write,
                                       bool unwatch_exact_range, bool unprotect = true);

  /**
   * Same as TriggerCallbacks, called with the watch lock held.
   *
   * @param invalidate_unwatched True to call the callbacks even when no page in the range is
   * watched.
   */
  REX_KERNEL_API bool TriggerCallbacksLocked(u32 virtual_address, u32 length, bool is_write,
                                             bool unwatch_exact_range, bool unprotect = true,
                                             bool invalidate_unwatched = false);

  /**
   * Reports whether a page in a range is watched, or was watched while the title could not write
   * it. Called with the watch lock held.
   */
  REX_KERNEL_API bool IsWriteWatchRequestedLocked(u32 virtual_address, u32 length) const;

  /**
   * Ends the watches of the pages in a range without calling the callbacks, and restores host
   * write access to the watched pages the title can write. Called with the watch lock held.
   *
   * @return True when any page in the range was watched.
   */
  REX_KERNEL_API bool UnwatchLocked(u32 virtual_address, u32 length);

  /**
   * Translates a guest address in this heap to its physical address.
   *
   * @return The physical address, offset by 0x1000 in the 0xE0000000 view.
   */
  REX_KERNEL_API u32 GetPhysicalAddress(u32 address) const;

 protected:
  REX_KERNEL_API bool IsHostPageWriteWatched(u32 host_page_number) const override;

  /**
   * Takes the memory watch lock when this heap or its parent has guest pages smaller than host
   * pages.
   *
   * @return The held lock, or an empty lock when neither does.
   */
  REX_KERNEL_API std::unique_lock<rex::platform::RankedMutex> AcquireHostPageReconcileLock()
      const override;

  VirtualHeap* parent_heap_; /**< Virtual heap whose pages back this physical heap. */

  u32 system_page_size_;
  /** Number of host pages that cover the heap including host_address_offset_. */
  u32 system_page_count_;

  /**
   * Reports whether a guest page in a host page is committed.
   *
   * @param host_page_number Host page counted from the heap base, including the host offset.
   */
  REX_KERNEL_API bool HasCommittedGuestPage(u32 host_page_number) const;

  /**
   * Arms the watch of the host pages over a range of guest pages that were watched while the title
   * could not write them. Called with the watch lock and the heap lock held, before ProtectLocked
   * or a commit makes the guest pages writable, so the armed host pages go straight to read only.
   *
   * @param start_page_number First guest page of the range.
   * @param end_page_number Last guest page of the range.
   */
  REX_KERNEL_API void ArmPendingWatchesLocked(u32 start_page_number, u32 end_page_number);

  /** Alloc without the write listener call. */
  REX_KERNEL_API bool AllocPages(u32 size, u32 alignment, u32 allocation_type, u32 protect,
                                 u32* out_address);
  /**
   * AllocFixed without the write listener call.
   *
   * @param out_new_runs Receives the runs of the range, as view address and length, whose pages
   * were not committed in the parent heap.
   */
  REX_KERNEL_API bool AllocFixedPages(u32 base_address, u32 size, u32 alignment,
                                      u32 allocation_type, u32 protect,
                                      std::vector<std::pair<u32, u32>>* out_new_runs);
  /** AllocRange without the write listener call. */
  REX_KERNEL_API bool AllocRangePages(u32 low_address, u32 high_address, u32 size, u32 alignment,
                                      u32 allocation_type, u32 protect, bool top_down,
                                      u32* out_address);
  /**
   * Calls the write listeners for newly committed pages, watched or not. The GPU may have taken
   * them as valid while no title owned them, and such pages carry no write watch. Takes the watch
   * lock, so it runs with no heap lock held.
   */
  REX_KERNEL_API void InvalidateCommittedPages(u32 address, u32 size, u32 allocation_type);

  /** Watch flags for 64 system pages. */
  struct SystemPageFlagsBlock {
    /** Set bits mark the pages whose writes trigger invalidation callbacks. */
    u64 notify_on_invalidation;
    /**
     * Set bits mark committed pages watched while the title could not write them. A Protect that
     * makes them writable arms their watch.
     */
    u64 notify_on_write_enable;
  };

  /**
   * Converts a range of this heap to the host pages that cover it.
   *
   * @return False when no byte of the range is in the heap.
   */
  REX_KERNEL_API bool GetSystemPageRange(u32 virtual_address, u32 length, u32* out_first,
                                         u32* out_last) const;

  /**
   * Clears the watch flags of a run of host pages, first restoring host write access to the
   * watched pages the title can write when unprotect is true.
   */
  REX_KERNEL_API void UnwatchSystemPagesLocked(u32 system_page_first, u32 system_page_last,
                                               bool unprotect);

  /** Reports whether one of the flags is set for a host page in a range. */
  REX_KERNEL_API bool AnySystemPageFlag(u64 SystemPageFlagsBlock::* flags, u32 system_page_first,
                                        u32 system_page_last) const;

  /** Guarded by GuestAddressSpace::LockWatches(). */
  std::vector<SystemPageFlagsBlock> system_page_flags_;
};

enum class AccessViolationResult : u8 {
  /** The write watch resolved the fault, so the access runs again. */
  kResumed,
  /** The access reached a register block that generated code did not route. */
  kMMIOMiss,
  /** GuestAddressSpace makes no claim on the fault. */
  kUnhandled,
};

/**
 * The guest address space, backed by a memory mapped file at a fixed host address. It is split into
 * ranges, each a BaseHeap that is a VirtualHeap or a PhysicalHeap.
 */
class REX_EXPORT_TYPE_INFO GuestAddressSpace : public ISystemHeap {
 public:
  /** Constructs the memory system and registers it as the active instance. */
  REX_KERNEL_API GuestAddressSpace();
  REX_KERNEL_API ~GuestAddressSpace();

  /** Returns the kernel pool behind ExAllocatePoolTypeWithTag and the kernel object blocks. */
  KernelPool& GetPool() const { return *pool_; }

  /**
   * Initializes the memory system.
   *
   * @return False when the host address space cannot be reserved or the file mapping fails.
   */
  REX_KERNEL_API bool Initialize();

  /** Returns the path of the memory mapped file that backs all memory. */
  const std::filesystem::path& GetBackingFilePath() const { return file_name_; }

  u8* GetVirtualMembase() const { return virtual_membase_; }

  /** Returns what checked accesses read, valid while this object exists. */
  const detail::GuestMapping& GetMapping() const { return guest_mapping_; }

  /** Returns the translator for guest virtual addresses, which does not depend on this object. */
  rex::memory::GuestMembase GetMembase() const {
    return rex::memory::GuestMembase(virtual_membase_);
  }

  /**
   * Translates a guest virtual address to a host address, with the arithmetic recompiled code
   * uses. The contents at the host address are big endian.
   */
  template <typename T = u8*>
  T TranslateVirtual(u32 guest_address) const {
    assert(!LookupHeap(guest_address) ||
           LookupHeap(guest_address)->GetHostAddressOffset() ==
               rex::memory::detail::PhysicalHostOffset(guest_address));
    return rex::memory::GuestToHostPointer<T>(virtual_membase_, guest_address);
  }

  /**
   * Translates a guest virtual address to a host pointer only when the title could access it.
   *
   * @param required The kMemoryProtect bits the page must grant, the read bit by default.
   * @return The host pointer, null when the address is 0, misaligned, in no heap, or on a page that
   * lacks a required bit.
   */
  template <typename T = u8*>
  T TryTranslateVirtual(u32 guest_address, u32 required = kMemoryProtectRead) const {
    return detail::TryTranslateGuest<T>(guest_mapping_, guest_address, required);
  }

  u8* GetPhysicalMembase() const { return physical_membase_; }

  /** Translates a guest physical address to a host pointer. The contents are big endian. */
  template <typename T = u8*>
  T TranslatePhysical(u32 guest_address) const {
    return reinterpret_cast<T>(physical_membase_ + (guest_address & 0x1FFFFFFF));
  }

  /**
   * Translates a host address to a guest virtual address.
   */
  REX_KERNEL_API u32 HostToGuestAddress(const void* host_address) const;

  /**
   * Returns the guest physical address for a guest virtual address, or UINT32_MAX when it cannot be
   * obtained.
   */
  REX_KERNEL_API u32 GetPhysicalAddress(u32 address) const;

  REX_KERNEL_API void Zero(u32 address, u32 size) const;

  REX_KERNEL_API void Fill(u32 address, u32 size, u8 value) const;

  /** Copies a non overlapping range of guest memory, like memcpy. */
  REX_KERNEL_API void Copy(u32 dest, u32 src, u32 size) const;

  /**
   * Resolves a host access violation inside guest memory.
   *
   * @param host_address The host address the access faulted on.
   * @param is_write True when the access was a write.
   * @return kMMIOMiss for a register block, kResumed when the write watch resolved the fault,
   *         otherwise kUnhandled.
   */
  REX_KERNEL_API AccessViolationResult HandleAccessViolation(void* host_address, bool is_write);

  /**
   * Callback for physical memory invalidation notifications. Callbacks are one shot, may fire
   * spuriously or more than once, and fire only for accesses through the guest virtual views of
   * physical memory, so a handler ignores pages it does not track and data providers write through
   * the host physical heap. A triggered page is unwatched in one guest view until requested again.
   * The granularity is 1 page, so a handler invalidates all data in every page from the one holding
   * the first written byte to the one holding the last. A write fault unprotects the shortest range
   * the callbacks return.
   *
   * @param context_ptr The context given at registration.
   * @param length The length of the watched region in bytes.
   * @param exact_range True when only the exact range is being unwatched.
   * @return The start and length of the smallest physical memory region around the watched region
   * that can be unwatched, or (0, UINT32_MAX) when it does not matter.
   */
  using PhysicalMemoryInvalidationCallback = std::pair<u32, u32> (*)(void* context_ptr,
                                                                     u32 physical_address_start,
                                                                     u32 length, bool exact_range);
  /**
   * Registers a physical memory invalidation callback.
   *
   * @return A handle for unregistering.
   */
  REX_KERNEL_API void* RegisterPhysicalMemoryInvalidationCallback(
      PhysicalMemoryInvalidationCallback callback, void* callback_context);
  /**
   * Unregisters a callback added with RegisterPhysicalMemoryInvalidationCallback.
   *
   * @param callback_handle The handle returned at registration.
   */
  REX_KERNEL_API void UnregisterPhysicalMemoryInvalidationCallback(void* callback_handle);

  /**
   * Enables physical memory access callbacks for a memory range, snapped to system page boundaries.
   */
  REX_KERNEL_API void EnablePhysicalMemoryAccessCallbacks(u32 physical_address, u32 length,
                                                          bool enable_invalidation_notifications,
                                                          bool enable_data_providers);

  /**
   * Allocates virtual memory from the system heap, kept apart from title memory but reachable with
   * normal guest virtual addresses. The heap commits whole 4 KiB pages. With kSystemHeapTitle the
   * budget counts each page that the call commits, and a free returns the same pages.
   *
   * @param system_heap_flags SystemHeapFlag bits.
   */
  REX_KERNEL_API u32 Alloc(u32 size, u32 alignment = 0x20,
                           u32 system_heap_flags = kSystemHeapDefault) override;

  REX_KERNEL_API void Free(u32 address, u32* out_region_size = nullptr) override;

  REX_KERNEL_API u32 AllocPhysical(u32 size, u32 page_size, u32 protect, u32 min_address,
                                   u32 max_address, u32 alignment) override;

  bool IsAddressMapped(u32 address) const override { return LookupHeap(address) != nullptr; }

  const BaseHeap* LookupHeap(u32 address) const {
    if (address < 0x40000000) {
      return &heaps_.v00000000;
    }
    if (address < 0x7F000000) {
      return &heaps_.v40000000;
    }
    if (address < 0x80000000 || address >= 0xFFD00000) {
      return nullptr;
    }
    if (address < 0x90000000) {
      return &heaps_.v80000000;
    }
    if (address < 0xA0000000) {
      return &heaps_.v90000000;
    }
    if (address < 0xC0000000) {
      return &heaps_.va0000000;
    }
    if (address < 0xE0000000) {
      return &heaps_.vc0000000;
    }
    return &heaps_.ve0000000;
  }

  BaseHeap* LookupHeap(u32 address) {
    return const_cast<BaseHeap*>(
        const_cast<const kernel::GuestAddressSpace*>(this)->LookupHeap(address));
  }

  REX_KERNEL_API BaseHeap* LookupHeapByType(bool physical, u32 page_size);

  /**
   * @param unreserved_pages Receives the unreserved page count.
   * @param reserved_pages Receives the reserved page count.
   * @param used_pages Receives the used page count.
   * @param reserved_bytes Receives the reserved size in bytes.
   */
  REX_KERNEL_API void GetHeapsPageStats(const BaseHeap* const* provided_heaps, size_t heaps_count,
                                        u32& unreserved_pages, u32& reserved_pages, u32& used_pages,
                                        u32& reserved_bytes);

  REX_KERNEL_API VirtualHeap* GetPhysicalHeap();

  /**
   * Sets the title memory budget.
   *
   * @param megabytes Budget in MiB, 0 for no cap.
   */
  REX_KERNEL_API void SetBudget(u32 megabytes);

  /** Returns the title pages counted against the budget. The count is in 4 KB units. */
  [[nodiscard]] REX_KERNEL_API u32 GetTitlePages() const;

  /**
   * @return The budget in 4 KB units, 0 when uncapped.
   */
  [[nodiscard]] REX_KERNEL_API u32 GetBudgetPages() const;

  /**
   * Plots heap, allocator pool and title memory use on the profiler graphs. Call it once per frame.
   */
  REX_KERNEL_API void PlotProfile();

  /**
   * Initializes the per module function dispatch table at table_base (IMAGE_BASE + IMAGE_SIZE
   * unless the module's config places it), indexed by (guest_addr - code_base) * 2. The function
   * table calls are internally locked and may be made from any thread.
   *
   * @param code_base The first guest address of the code.
   */
  REX_KERNEL_API bool InitializeFunctionTable(u32 code_base, u32 code_size, u32 table_base);
  /**
   * Removes the function table of a module and releases its pages.
   *
   * @param code_base The first guest address of the code, as given to InitializeFunctionTable.
   * @return False when no table is registered for code_base.
   */
  REX_KERNEL_API bool DestroyFunctionTable(u32 code_base);
  /**
   * Sets the host function for a guest address.
   *
   * @return False when guest_address is outside every registered module range.
   */
  REX_KERNEL_API bool SetFunction(u32 guest_address, PPCFunc* host_function);

  /**
   * Takes the lock that guards the physical memory watch state of the heaps and of every
   * registered invalidation callback client. It is a Leaf lock held while callbacks run, so
   * callbacks take no other ranked lock.
   */
  [[nodiscard]] std::unique_lock<rex::platform::RankedMutex> LockWatches() {
    return std::unique_lock(watch_mutex_);
  }

 private:
#if REX_PLATFORM_MAC
  int MapViewsMac();
#endif
  int MapViews(u8* mapping_base);
  void UnmapViews();
  bool ReserveMMIOBlocks() const;

  bool AccessViolationCallback(void* host_address, bool is_write);

  /**
   * Counts pages against the budget.
   *
   * @param pages Count in 4 KB units.
   * @return True when the budget had room.
   */
  bool ReserveBudgetPages(u32 pages);

  /**
   * @param pages Count in 4 KB units.
   */
  void ReleaseBudgetPages(u32 pages);

  std::filesystem::path file_name_;
  u32 system_page_size_ = 0;
  u32 system_allocation_granularity_ = 0;
  u8* virtual_membase_ = nullptr;
  u8* physical_membase_ = nullptr;
  std::unique_ptr<std::atomic<u8>[]> page_access_;
  detail::GuestMapping guest_mapping_{};

  struct FunctionTableEntry {
    u32 table_base;
    u32 code_base;
    u32 code_size;
    u32 thunk_reserve;
  };
  std::vector<FunctionTableEntry> function_tables_;
  mutable std::mutex function_tables_mutex_;

  rex::memory::FileMappingHandle mapping_ = rex::memory::kFileMappingHandleInvalid;
  u8* mapping_base_ = nullptr;
  union {
    struct {
      u8* v00000000;
      u8* v40000000;
      u8* v7f000000;
      u8* v80000000;
      u8* v90000000;
      u8* va0000000;
      u8* vc0000000;
      u8* ve0000000;
      u8* physical;
    };
    u8* all_views[9];
  } views_ = {{0, 0, 0, 0, 0, 0, 0, 0, 0}};

  struct {
    VirtualHeap v00000000;
    VirtualHeap v40000000;
    VirtualHeap v80000000;
    VirtualHeap v90000000;

    VirtualHeap physical;
    PhysicalHeap va0000000;
    PhysicalHeap vc0000000;
    PhysicalHeap ve0000000;
  } heaps_;

  friend class BaseHeap;
  friend class GuestAllocator;
  friend class WorkspaceHeap;

  friend class PhysicalHeap;
  rex::platform::RankedMutex watch_mutex_{rex::platform::LockRank::kLeaf};
  std::vector<std::unique_ptr<std::pair<PhysicalMemoryInvalidationCallback, void*>>>
      physical_memory_invalidation_callbacks_;
  std::atomic<u32> title_pages_{0};
  std::unique_ptr<KernelPool> pool_;
  std::atomic<u32> budget_pages_{0};
  std::mutex allocators_mutex_;
  std::vector<GuestAllocator*> allocators_;      /**< Every live guest allocator, for the plots. */
  std::vector<const WorkspaceHeap*> workspaces_; /**< Every live workspace, for the plots. */
};

}  // namespace rex::kernel
