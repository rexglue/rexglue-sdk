/**
 * @file        kernel/shim/memory.cpp
 * @brief       Native memory operation hooks that replace recompiled PPC
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstring>

#include <simde/x86/sse2.h>

#include <rex/ppc/hook.h>
#include "kernel/shim/function.h"

namespace rex::kernel::shim {

namespace {

// Small blocks are filled here, without a call into the C runtime. Without the attribute, the
// compiler can turn the stores back into a memset call.
[[clang::no_builtin("memset")]] void* FillBytes(void* dst, int val, u32 n) {
  constexpr u32 kStore = sizeof(simde__m128i);
  constexpr u32 kSmallest = 2 * kStore;
  constexpr u32 kLargest = 1024;
  if (n < kSmallest || n > kLargest) {
    return std::memset(dst, val, n);
  }
  auto* const bytes = static_cast<u8*>(dst);
  const simde__m128i pattern = simde_mm_set1_epi8(static_cast<char>(val));
  for (u32 offset = 0; offset < n - kStore; offset += kStore) {
    simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(bytes + offset), pattern);
  }
  // The last store can overlap the one before it.
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(bytes + n - kStore), pattern);
  return dst;
}

}  // namespace

REX_SHIM_FN(memcpy, void*, void* dst, const void* src, u32 n) {
  return std::memcpy(dst, src, n);
}

REX_SHIM_FN(memmove, void*, void* dst, const void* src, u32 n) {
  return std::memmove(dst, src, n);
}

REX_SHIM_FN(memset, void*, void* dst, int val, u32 n) {
  return FillBytes(dst, val, n);
}

REX_SHIM_FN(memchr, void*, const void* ptr, int val, u32 n) {
  return const_cast<void*>(std::memchr(ptr, val, n));
}

REX_SHIM_FN(XMemSet128, void*, void* dst, int val, u32 n) {
  return std::memset(dst, val, n);
}

REX_SHIM_FN(memset_vmx, void*, void* dst, int val, u32 n) {
  return std::memset(dst, val, n);
}

REX_SHIM_FN(memcpy_s, int, void* dst, u32 dstsz, const void* src, u32 count) {
  if (count == 0)
    return 0;
  if (!dst)
    return 22;
  if (!src || dstsz < count) {
    std::memset(dst, 0, dstsz);
    return src ? 34 : 22;
  }
  std::memcpy(dst, src, count);
  return 0;
}

REX_SHIM_FN(memmove_s, int, void* dst, u32 dstsz, const void* src, u32 count) {
  if (count == 0)
    return 0;
  if (!dst || !src)
    return 22;
  if (dstsz < count)
    return 34;
  std::memmove(dst, src, count);
  return 0;
}

}  // namespace rex::kernel::shim
