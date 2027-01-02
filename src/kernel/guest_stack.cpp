#include "kernel/guest_stack.h"

#include <algorithm>
#include <limits>

#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>

namespace rex::kernel {

u32 ResolveGuestStackSize(u32 requested, u32 guest_default, u32 minimum) {
  const u32 fallback = guest_default ? guest_default : kDefaultGuestStackSize;
  const u32 size = requested ? requested : fallback;
  const u64 rounded = rex::RoundUpNonZero(u64{size}, u64{4096});
  const u64 limit = std::numeric_limits<u32>::max();
  return std::max(static_cast<u32>(std::min(rounded, limit)), minimum);
}

u32 ResolveTLSSlotCount(u32 xex_slot_count) {
  constexpr u32 kMaximumSlots = 256;
  if (xex_slot_count > kMaximumSlots) {
    REXSYS_ERROR("TLS slot count {} exceeds the {} slot process bitmap", xex_slot_count,
                 kMaximumSlots);
  }
  return std::min(rex::RoundUp(xex_slot_count, 4u), kMaximumSlots);
}

Result<GuestStack> AllocateGuestStack(GuestAddressSpace& memory, u32 size, u32 tls_size,
                                      bool title_memory) {
  BaseHeap* heap = memory.LookupHeap(KernelThread::kStackAddressRangeBegin);
  tls_size = rex::RoundUp(tls_size, 16u);
  const u64 rounded_size = rex::RoundUpNonZero(u64{size}, u64{4096});
  const u64 rounded_committed =
      rex::RoundUpNonZero(rounded_size + tls_size, u64{kGuestStackPageSize});
  const u64 rounded_alloc = rounded_committed + kGuestStackPageSize;
  if (rounded_alloc > heap->GetHeapSize()) {
    return Err<GuestStack>(StatusError(X_STATUS_NO_MEMORY));
  }
  size = static_cast<u32>(rounded_size);
  const u32 committed_size = static_cast<u32>(rounded_committed);
  const u32 alloc_size = static_cast<u32>(rounded_alloc);
  u32 alloc_base = 0;
  if (!heap->AllocRange(KernelThread::kStackAddressRangeBegin, KernelThread::kStackAddressRangeEnd,
                        alloc_size, kGuestStackPageSize, kMemoryAllocationReserve,
                        kMemoryProtectNoAccess, false, &alloc_base)) {
    return Err<GuestStack>(StatusError(X_STATUS_NO_MEMORY));
  }
  const u32 commit =
      kMemoryAllocationCommit | (title_memory ? static_cast<u32>(kMemoryAllocationTitle) : 0u);
  const u32 read_write = kMemoryProtectRead | kMemoryProtectWrite;
  if (!heap->AllocFixed(alloc_base + kGuestStackPageSize, committed_size, kGuestStackPageSize,
                        commit, read_write) ||
      !heap->AllocFixed(alloc_base, kGuestStackPageSize, kGuestStackPageSize,
                        kMemoryAllocationCommit, read_write) ||
      !heap->Protect(alloc_base, kGuestStackPageSize, kMemoryProtectNoAccess)) {
    heap->Release(alloc_base);
    return Err<GuestStack>(StatusError(X_STATUS_NO_MEMORY));
  }
  const u32 top = alloc_base + alloc_size;
  memory.Fill(alloc_base + kGuestStackPageSize, committed_size - tls_size, 0xBE);
  return GuestStack{alloc_base, top - tls_size - size, top - tls_size};
}

void FreeGuestStack(GuestAddressSpace& memory, u32 alloc_base) {
  if (alloc_base) {
    memory.LookupHeap(alloc_base)->Release(alloc_base);
  }
}

}  // namespace rex::kernel
