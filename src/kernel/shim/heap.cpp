#include "kernel/shim/heap.h"

#include <algorithm>
#include <cstring>

#include <tlsf.h>

#include <rex/math.h>
#include <rex/ppc/hook.h>
#include "kernel/shim/function.h"
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"

#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace {

struct SizeHeader {
  u64 requested_size;
  u64 reserved;
};
static_assert(sizeof(SizeHeader) == rex::kernel::GuestAllocator::kBlockAlignment,
              "SizeHeader must be exactly 1 block alignment unit");

constexpr u32 kHeaderSize = rex::kernel::GuestAllocator::kBlockAlignment;
constexpr u32 kMinSegmentSize = 4u * 1024u * 1024u;
constexpr u32 kSegmentStep = 64u * 1024u;
// Covers the alignment gap and the block headers that TLSF adds to a request.
constexpr u32 kBlockSlack = 64;

constexpr u32 kHeapGrowable = 0x00000002;
constexpr u32 kHeapLimitStep = 1024u * 1024u;
constexpr u32 kDefaultHeapLimit = 4u * 1024u * 1024u;

constexpr u32 kHeapZeroMemory = 0x00000008;
constexpr u32 kHeapReallocInPlaceOnly = 0x00000010;

constexpr u32 kMaxBlockSize = 0xFFFF0000;

/** Returns the limit of a heap of RtlCreateHeap, 0 for a heap that grows. */
u32 GetHeapLimit(u32 flags, u32 reserve_size, u32 commit_size) {
  if (flags & kHeapGrowable) {
    return 0;
  }
  u64 limit = rex::AlignUp<u64>(reserve_size, kSegmentStep);
  if (reserve_size == 0) {
    limit = commit_size == 0 ? kDefaultHeapLimit : rex::AlignUp<u64>(commit_size, kHeapLimitStep);
  }
  return static_cast<u32>(std::min<u64>(limit, UINT32_MAX));
}

}  // namespace

namespace rex::kernel::shim {

void* GuestHeap::GuestToHost(u32 guest_addr) const {
  return rex::memory::GuestToHostPointer<void*>(membase_, guest_addr);
}

u32 GuestHeap::HostToGuestAddress(void* host_ptr) const {
  return rex::memory::HostToGuestAddress(membase_, host_ptr);
}

bool GuestHeap::Init(u32 heap_size_bytes, rex::kernel::GuestAddressSpace* memory,
                     u32 growth_size_bytes, u32 limit_bytes) {
  memory_ = memory;
  auto* mem = memory_;
  if (!mem) {
    REXKRNL_FAIL(false, "shim_heap: memory is null");
  }

  membase_ = mem->GetVirtualMembase();
  if (!membase_) {
    REXKRNL_FAIL(false, "shim_heap: virtual_membase is null");
  }

  initial_segment_size_ =
      heap_size_bytes == 0
          ? 0
          : rex::AlignUp<u32>(std::max(heap_size_bytes, kMinSegmentSize), kHeaderSize);
  growth_segment_size_ = growth_size_bytes;
  limit_ = limit_bytes;

  std::lock_guard lock(mutex_);
  segments_.clear();
  if (initial_segment_size_ != 0 && !AllocateSegmentLocked(initial_segment_size_)) {
    return false;
  }

  const auto diagnostics = GetStatsLocked();
  REXKRNL_DEBUG("shim_heap: initialized with {} segment(s), capacity={}MB", segments_.size(),
                diagnostics.capacity >> 20);
  return true;
}

void GuestHeap::Shutdown() {
  std::lock_guard lock(mutex_);
  segments_.clear();
}

u32 GuestHeap::Alloc(u32 size, bool zero) {
  std::lock_guard lock(mutex_);
  return AllocLocked(size, zero);
}

void GuestHeap::Free(u32 guest_addr) {
  if (!guest_addr)
    return;
  std::lock_guard lock(mutex_);
  auto* segment = FindSegmentByGuestLocked(guest_addr);
  if (!segment || guest_addr < segment->GetBase() + kHeaderSize) {
    REXKRNL_WARN("rexshim_RtlFreeHeap: skipping OOB ptr 0x{:08X}", guest_addr);
    return;
  }

  segment->Free(GuestToHost(guest_addr - kHeaderSize));
}

u32 GuestHeap::GetSize(u32 guest_addr) {
  if (!guest_addr)
    return ~0u;

  std::lock_guard lock(mutex_);
  auto* segment = FindSegmentByGuestLocked(guest_addr);
  if (!segment || guest_addr < segment->GetBase() + kHeaderSize) {
    return ~0u;
  }

  auto* hdr = static_cast<SizeHeader*>(GuestToHost(guest_addr - kHeaderSize));
  return static_cast<u32>(hdr->requested_size);
}

u32 GuestHeap::Realloc(u32 guest_addr, u32 new_size, bool zero_new, bool in_place_only) {
  if (new_size > kMaxBlockSize) {
    return 0;
  }
  std::lock_guard lock(mutex_);
  if (!guest_addr) {
    return AllocLocked(new_size, zero_new);
  }
  if (new_size == 0)
    new_size = 1;

  auto* segment = FindSegmentByGuestLocked(guest_addr);
  if (!segment || guest_addr < segment->GetBase() + kHeaderSize) {
    REXKRNL_WARN("rexshim_RtlReAllocateHeap: OOB ptr 0x{:08X}, treating as new alloc({})",
                 guest_addr, new_size);
    return AllocLocked(new_size, zero_new);
  }

  void* real_host = GuestToHost(guest_addr - kHeaderSize);

  auto* old_hdr = static_cast<SizeHeader*>(real_host);
  u32 old_size = static_cast<u32>(old_hdr->requested_size);
  const u64 old_block_size = tlsf_block_size(real_host);
  if (new_size + kHeaderSize > old_block_size &&
      (in_place_only || IsOverLimitLocked(new_size + kHeaderSize, old_block_size))) {
    return 0;
  }
  void* new_ptr = segment->Reallocate(real_host, new_size + kHeaderSize);
  if (!new_ptr) {
    u32 new_guest = AllocLocked(new_size, false, old_block_size);
    if (!new_guest) {
      REXKRNL_WARN("rexshim_RtlReAllocateHeap: Reallocate({}) failed", new_size);
      return 0;
    }

    void* new_user_ptr = GuestToHost(new_guest);
    void* old_user_ptr = GuestToHost(guest_addr);
    u32 copy_size = std::min(old_size, new_size);
    std::memcpy(new_user_ptr, old_user_ptr, copy_size);
    if (zero_new && new_size > old_size) {
      std::memset(static_cast<u8*>(new_user_ptr) + old_size, 0, new_size - old_size);
    }

    segment->Free(real_host);
    return new_guest;
  }

  auto* new_hdr = static_cast<SizeHeader*>(new_ptr);
  new_hdr->requested_size = new_size;

  void* user_ptr = static_cast<u8*>(new_ptr) + kHeaderSize;
  if (zero_new && new_size > old_size) {
    std::memset(static_cast<u8*>(user_ptr) + old_size, 0, new_size - old_size);
  }

  return HostToGuestAddress(user_ptr);
}

bool GuestHeap::AllocateSegmentLocked(u32 segment_size_bytes) {
  auto* mem = memory_;
  if (!mem) {
    REXKRNL_FAIL(false, "shim_heap: kernel memory is null during segment allocation");
  }

  segment_size_bytes = rex::AlignUp<u32>(segment_size_bytes, kSegmentStep);

  // The system heap range is shared with kernel bookkeeping allocations and cannot hold a segment.
  auto segment = kernel::GuestAllocator::Create(*mem, segment_size_bytes, kHeaderSize, false,
                                                kernel::kPageSize4KiB, 0, kernel::GuestPool::kHeap);
  if (!segment) {
    REXKRNL_FAIL(false, "shim_heap: segment allocation of {} bytes failed", segment_size_bytes);
  }

  const u32 guest_base = (*segment)->GetBase();
  REXKRNL_DEBUG("shim_heap: added segment guest=0x{:08X}-0x{:08X} size={}KB", guest_base,
                guest_base + segment_size_bytes, segment_size_bytes / 1024);
  segments_.push_back(std::move(*segment));
  return true;
}

bool GuestHeap::IsOverLimitLocked(u32 alloc_size, u64 released) const {
  return limit_ != 0 &&
         GetStatsLocked().allocated - released + rex::AlignUp<u64>(alloc_size, kHeaderSize) >
             limit_;
}

u32 GuestHeap::AllocLocked(u32 size, bool zero, u64 released) {
  if (size > kMaxBlockSize) {
    return 0;
  }
  if (size == 0) {
    size = 1;
  }

  const u32 alloc_size = size + kHeaderSize;
  if (IsOverLimitLocked(alloc_size, released)) {
    return 0;
  }
  auto try_allocate_in_segment = [&](kernel::GuestAllocator& segment) -> u32 {
    void* ptr = segment.Allocate(alloc_size);
    if (!ptr) {
      return 0;
    }

    auto* hdr = static_cast<SizeHeader*>(ptr);
    hdr->requested_size = size;
    hdr->reserved = 0;

    void* user_ptr = static_cast<u8*>(ptr) + kHeaderSize;
    if (zero) {
      std::memset(user_ptr, 0, size);
    }
    return HostToGuestAddress(user_ptr);
  };

  for (auto& segment : segments_) {
    if (u32 addr = try_allocate_in_segment(*segment)) {
      return addr;
    }
  }

  // A new TLSF pool holds its control data, and TLSF rounds a search up by 1/32 of the size.
  const u64 required_segment =
      u64{alloc_size} + alloc_size / 32 + kBlockSlack + tlsf_size() + tlsf_pool_overhead();
  const u64 segment_size = rex::AlignUp<u64>(
      std::max({u64{initial_segment_size_}, u64{growth_segment_size_}, required_segment}),
      kSegmentStep);
  if (segment_size > kMaxBlockSize || !AllocateSegmentLocked(static_cast<u32>(segment_size))) {
    const auto diagnostics = GetStatsLocked();
    bool invariants_ok = true;
    for (const auto& segment : segments_) {
      invariants_ok = invariants_ok && segment->IsConsistent();
    }
    const u64 free_bytes = diagnostics.capacity - diagnostics.allocated;
    REXKRNL_WARN(
        "rexshim_RtlAllocateHeap: Allocate({}) failed (segments={}, capacity={}MB, "
        "allocated={}MB, free={}MB, oom_count={}, invariants_ok={})",
        size, segments_.size(), diagnostics.capacity >> 20, diagnostics.allocated >> 20,
        free_bytes >> 20, diagnostics.oom_count, invariants_ok);
    return 0;
  }

  if (u32 addr = try_allocate_in_segment(*segments_.back())) {
    return addr;
  }

  const auto diagnostics = GetStatsLocked();
  const u64 free_bytes = diagnostics.capacity - diagnostics.allocated;
  REXKRNL_WARN(
      "rexshim_RtlAllocateHeap: allocation failed after growth for {} bytes "
      "(segments={}, capacity={}MB, allocated={}MB, free={}MB, oom_count={})",
      size, segments_.size(), diagnostics.capacity >> 20, diagnostics.allocated >> 20,
      free_bytes >> 20, diagnostics.oom_count);
  return 0;
}

kernel::GuestAllocator* GuestHeap::FindSegmentByGuestLocked(u32 guest_addr) {
  auto it = std::ranges::find_if(
      segments_, [&](const auto& segment) { return segment->Contains(guest_addr); });
  return it != segments_.end() ? it->get() : nullptr;
}

kernel::GuestAllocator::AllocatorStats GuestHeap::GetStatsLocked() const {
  kernel::GuestAllocator::AllocatorStats diagnostics{};
  for (const auto& segment : segments_) {
    const auto d = segment->GetStats();
    diagnostics.capacity += d.capacity;
    diagnostics.allocated += d.allocated;
    diagnostics.peak_allocated += d.peak_allocated;
    diagnostics.peak_request_size = std::max(diagnostics.peak_request_size, d.peak_request_size);
    diagnostics.oom_count += d.oom_count;
  }
  return diagnostics;
}

void PrivateHeapRegistry::ReadTitleImage(const ppc::PPCImage& image) {
  for (const ppc::PPCOriginalFunction* row = image.shim_originals;
       row != nullptr && row->name != nullptr; ++row) {
    const std::string_view name = row->name;
    if (name == "RtlCreateHeap") {
      create_ = row->function;
    } else if (name == "RtlDestroyHeap") {
      destroy_ = row->function;
    }
  }
}

void PrivateHeapRegistry::Shutdown() {
  std::unique_lock lock(mutex_);
  has_heaps_.store(false, std::memory_order_relaxed);
  heaps_.clear();
  process_heap_created_.store(false, std::memory_order_relaxed);
  create_ = nullptr;
  destroy_ = nullptr;
}

void PrivateHeapRegistry::Create(::PPCContext& ctx, u8* base,
                                 rex::kernel::GuestAddressSpace* memory) {
  const u32 flags = ctx.r3.u32;
  const u32 heap_base = ctx.r4.u32;
  const u32 reserve_size = ctx.r5.u32;
  const u32 commit_size = ctx.r6.u32;
  const bool process_heap = !process_heap_created_.exchange(true, std::memory_order_relaxed);
  create_(ctx, base);
  const u32 handle = ctx.r3.u32;
  if (handle == 0) {
    return;
  }
  std::shared_ptr<GuestHeap> heap;
  if (!process_heap && heap_base == 0) {
    heap = std::make_shared<GuestHeap>();
    if (!heap->Init(0, memory, kSegmentStep, GetHeapLimit(flags, reserve_size, commit_size))) {
      heap.reset();
    }
  }
  Exchange(handle, std::move(heap));
}

void PrivateHeapRegistry::Destroy(::PPCContext& ctx, u8* base) {
  // The heap is removed before the original can hand the handle to another thread.
  const std::shared_ptr<GuestHeap> heap = Exchange(ctx.r3.u32, nullptr);
  destroy_(ctx, base);
}

std::shared_ptr<GuestHeap> PrivateHeapRegistry::Find(u32 handle) const {
  std::shared_lock lock(mutex_);
  const auto found = heaps_.find(handle);
  return found != heaps_.end() ? found->second : nullptr;
}

std::shared_ptr<GuestHeap> PrivateHeapRegistry::Exchange(u32 handle,
                                                         std::shared_ptr<GuestHeap> heap) {
  std::unique_lock lock(mutex_);
  std::shared_ptr<GuestHeap> previous;
  if (const auto found = heaps_.find(handle); found != heaps_.end()) {
    previous = std::move(found->second);
    heaps_.erase(found);
  }
  if (heap != nullptr) {
    heaps_.emplace(handle, std::move(heap));
  }
  has_heaps_.store(!heaps_.empty(), std::memory_order_relaxed);
  return previous;
}

namespace {

/** Runs a call on the private heap of a handle, or on the default heap when it has none. */
template <typename Call>
u32 CallOnHeap(u32 handle, Call call) {
  rex::kernel::TitleState& state = rex::kernel::GetCurrentState();
  if (!state.private_heaps.IsEmpty()) [[unlikely]] {
    if (const std::shared_ptr<GuestHeap> heap = state.private_heaps.Find(handle)) {
      return call(*heap);
    }
  }
  return call(state.heap);
}

}  // namespace

REX_SHIM_FN(RtlAllocateHeap, u32, u32 hHeap, u32 dwFlags, u32 dwBytes) {
  return CallOnHeap(
      hHeap, [&](GuestHeap& heap) { return heap.Alloc(dwBytes, dwFlags & kHeapZeroMemory); });
}

REX_SHIM_FN(RtlFreeHeap, u32, u32 hHeap, [[maybe_unused]] u32 dwFlags, u32 ptr) {
  return CallOnHeap(hHeap, [&](GuestHeap& heap) {
    heap.Free(ptr);
    return 1u;
  });
}

REX_SHIM_FN(RtlSizeHeap, u32, u32 hHeap, [[maybe_unused]] u32 dwFlags, u32 ptr) {
  return CallOnHeap(hHeap, [&](GuestHeap& heap) { return heap.GetSize(ptr); });
}

REX_SHIM_FN(RtlReAllocateHeap, u32, u32 hHeap, u32 dwFlags, u32 ptr, u32 dwBytes) {
  return CallOnHeap(hHeap, [&](GuestHeap& heap) {
    return heap.Realloc(ptr, dwBytes, dwFlags & kHeapZeroMemory, dwFlags & kHeapReallocInPlaceOnly);
  });
}

REX_SHIM_FN_RAW(RtlCreateHeap) {
  rex::kernel::TitleState& state = rex::kernel::GetCurrentState();
  state.private_heaps.Create(ctx, base, state.GetAddressSpace());
}

REX_SHIM_FN_RAW(RtlDestroyHeap) {
  rex::kernel::GetCurrentState().private_heaps.Destroy(ctx, base);
}

bool InitHeap(u32 shim_heap_segment_mb, rex::kernel::GuestAddressSpace* memory) {
  TitleRuntime* runtime = REX_RUNTIME();
  if (!runtime) {
    REXKRNL_FAIL(false, "shim_heap: no runtime is set up");
  }
  return StateOf(*runtime).heap.Init(shim_heap_segment_mb * 1024u * 1024u, memory);
}

void ShutdownHeap() {
  if (TitleRuntime* runtime = REX_RUNTIME()) {
    StateOf(*runtime).heap.Shutdown();
  }
}

}  // namespace rex::kernel::shim
