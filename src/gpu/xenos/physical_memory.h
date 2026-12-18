/**
 * @file        gpu/xenos/physical_memory.h
 * @brief       Pointer access to guest physical memory
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/guest.h>
#include <rex/types.h>

namespace rex::gpu {

/** Guest physical addresses mirror every 512 MB. */
inline constexpr u32 kPhysicalAddressMask = 0x1FFFFFFF;

/** kPhysicalAddressMask for addresses in dwords, as fetch and memexport constants hold them. */
inline constexpr u32 kPhysicalAddressDwordsMask = kPhysicalAddressMask >> 2;

/**
 * Returns the physical memory byte address the GPU accesses for a guest GPU address. Addresses at
 * 512 MB and up, such as the 0xC0000000 tail writeback and XPS ranges, mirror the lower 512 MB.
 */
constexpr u32 ToPhysicalAddress(u32 address) {
  return address & kPhysicalAddressMask;
}

/** ToPhysicalAddress for an address in dwords. */
constexpr u32 ToPhysicalAddressDwords(u32 address_dwords) {
  return address_dwords & kPhysicalAddressDwordsMask;
}

/**
 * Returns guest physical memory to read in place, or null when the range runs past physical memory.
 *
 * @param address The guest physical address, mirrored every 512 MB.
 * @param length The bytes the caller reads.
 */
template <typename T = u8>
const T* GetPhysicalForRead(IPhysicalMemory& memory, u32 address, u32 length) {
  auto span = memory.GetReadOnlyPhysicalSpan({address & kPhysicalAddressMask, length});
  return span ? reinterpret_cast<const T*>(span->data()) : nullptr;
}

/**
 * Returns guest physical memory to read in place up to its end, for readers that decode their own
 * length, or null when the span is unavailable.
 *
 * @param address The guest physical address, mirrored every 512 MB.
 */
template <typename T = u8>
const T* GetPhysicalToEndForRead(IPhysicalMemory& memory, u32 address) {
  const u32 masked = address & kPhysicalAddressMask;
  return GetPhysicalForRead<T>(memory, masked, kPhysicalAddressMask + 1 - masked);
}

/**
 * Returns guest physical memory to write in place, or null when the range runs past physical
 * memory.
 *
 * @param address The guest physical address, mirrored every 512 MB.
 * @param length The bytes the caller writes.
 */
template <typename T = u8>
T* GetPhysicalForWrite(IPhysicalMemory& memory, u32 address, u32 length) {
  auto span = memory.GetWritablePhysicalSpan({address & kPhysicalAddressMask, length});
  return span ? reinterpret_cast<T*>(span->data()) : nullptr;
}

/**
 * GetPhysicalForWrite for GPU output written to guest memory, such as resolve and memexport
 * readback. Writes through the pointer reach no write watch, so the listener (a cache of data
 * converted from guest memory) is told the range changed first. Shared memory is not told, as the
 * GPU already holds the data.
 *
 * @param listener The listener to notify, or null.
 * @param address The guest physical address, mirrored every 512 MB.
 * @param length The bytes the caller writes.
 */
template <typename T = u8>
T* GetPhysicalForWriteback(IPhysicalMemory& memory, IPhysicalWriteListener* listener, u32 address,
                           u32 length) {
  T* data = GetPhysicalForWrite<T>(memory, address, length);
  if (data && length && listener) {
    listener->OnPhysicalWrite({address & kPhysicalAddressMask, length}, true);
  }
  return data;
}

}  // namespace rex::gpu
