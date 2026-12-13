/**
 * @file        gpu/xenos/vulkan/shared_memory_descriptor.h
 * @brief       When Vulkan texture loads and resolves use one descriptor over all of shared memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace rex::gpu::vulkan {

/** Whether one storage buffer descriptor can cover the whole shared memory buffer. */
constexpr bool CanBindWholeSharedMemory(u64 max_storage_buffer_range, u64 buffer_size) {
  return max_storage_buffer_range >= buffer_size;
}

/**
 * Whether a load source or a resolve destination uses the whole shared memory descriptor. Scaled
 * resolve data is in another buffer.
 */
constexpr bool UseWholeSharedMemoryDescriptor(bool scaled, bool set_exists) {
  return !scaled && set_exists;
}

}  // namespace rex::gpu::vulkan
