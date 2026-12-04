/**
 * @file        tests/unit/base/fault_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstdint>

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/memory/virtual_memory.h>
#include <rex/platform/exception_handler.h>
#include <rex/types.h>

namespace {

using rex::memory::PageAccess;

struct WatchedPage {
  rex::u8* page = nullptr;
  size_t size = 0;
  rex::u64 faults = 0;
};

/** Allows writes to the page again after a fault inside it, as a write watch does. */
bool AllowWrites(rex::platform::Exception* ex, void* data) {
  auto* watched = static_cast<WatchedPage*>(data);
  if (ex->GetCode() != rex::platform::Exception::Code::kAccessViolation) {
    return false;
  }
  const auto fault = static_cast<uintptr_t>(ex->GetFaultAddress());
  const auto base = reinterpret_cast<uintptr_t>(watched->page);
  if (fault < base || fault - base >= watched->size) {
    return false;
  }
  ++watched->faults;
  return rex::memory::Protect(watched->page, watched->size, PageAccess::kReadWrite, nullptr);
}

}  // namespace

REX_TEST_CASE("A write fault on a watched page", "[base][crash][benchmark]") {
  WatchedPage watched;
  watched.size = rex::memory::GetPageSize();
  watched.page = static_cast<rex::u8*>(rex::memory::AllocFixed(
      nullptr, watched.size, rex::memory::AllocationType::kReserveCommit, PageAccess::kReadWrite));
  REQUIRE(watched.page);
  rex::platform::ExceptionHandler::Install(AllowWrites, &watched);
  auto* word = reinterpret_cast<volatile rex::u32*>(watched.page);
  BENCHMARK("baseline: make the page read only and writable again, no fault") {
    rex::memory::Protect(watched.page, watched.size, PageAccess::kReadOnly, nullptr);
    return rex::memory::Protect(watched.page, watched.size, PageAccess::kReadWrite, nullptr);
  };
  BENCHMARK("make the page read only, then a write faults and the handler allows it") {
    rex::memory::Protect(watched.page, watched.size, PageAccess::kReadOnly, nullptr);
    *word = *word + 1;
    return *word;
  };
  rex::platform::ExceptionHandler::Uninstall(AllowWrites, &watched);
  const rex::u64 faults = watched.faults;
  CHECK(rex::memory::DeallocFixed(watched.page, watched.size,
                                  rex::memory::DeallocationType::kRelease));
  WARN("faults the handler resolved: " << faults);
  CHECK(faults > 0);
}
