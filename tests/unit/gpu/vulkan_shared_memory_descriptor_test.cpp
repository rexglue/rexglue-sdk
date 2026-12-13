/**
 * @file        tests/unit/gpu/vulkan_shared_memory_descriptor_test.cpp
 * @brief       The rules for the Vulkan descriptor over all of shared memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/vulkan/shared_memory_descriptor.h"

using rex::u64;
using rex::gpu::SharedMemory;
using rex::gpu::vulkan::CanBindWholeSharedMemory;
using rex::gpu::vulkan::UseWholeSharedMemoryDescriptor;

REX_TEST_CASE("The whole shared memory is bound only within maxStorageBufferRange",
              "[gpu][vulkan]") {
  constexpr u64 kBufferSize = SharedMemory::kBufferSize;
  STATIC_REQUIRE(kBufferSize == u64{512} * 1024 * 1024);
  // The device default and the spec minimum.
  CHECK_FALSE(CanBindWholeSharedMemory(u64{1} << 27, kBufferSize));
  CHECK_FALSE(CanBindWholeSharedMemory(u64{256} * 1024 * 1024, kBufferSize));
  CHECK(CanBindWholeSharedMemory(u64{512} * 1024 * 1024, kBufferSize));
  CHECK(CanBindWholeSharedMemory(0xFFFFFFFF, kBufferSize));
}

REX_TEST_CASE("Only unscaled accesses use the whole shared memory descriptor", "[gpu][vulkan]") {
  CHECK_FALSE(UseWholeSharedMemoryDescriptor(true, true));
  CHECK_FALSE(UseWholeSharedMemoryDescriptor(true, false));
  CHECK_FALSE(UseWholeSharedMemoryDescriptor(false, false));
  CHECK(UseWholeSharedMemoryDescriptor(false, true));
}
