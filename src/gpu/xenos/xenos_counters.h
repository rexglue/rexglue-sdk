/**
 * @file        gpu/xenos/xenos_counters.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include <rex/types.h>

namespace rex::gpu {

/** A Xenos driver counter and how each frame treats it. */
struct XenosCounter {
  const char* name;
  platform::CounterType type = platform::CounterType::kAccumulator;
};

/** The Xenos driver counters, in registration order. */
inline constexpr auto kXenosCounters = std::to_array<XenosCounter>({
    {"draw_calls"},
    {"command_buffer_stalls"},
    {"vertices_processed"},
    {"texture_cache_hits"},
    {"texture_cache_misses"},
    {"pipeline_cache_hits"},
    {"pipeline_cache_misses"},
    {"texture_descriptor_sets_written"},
    {"constants_descriptor_sets_written"},
    {"descriptor_writes"},
    {"transient_descriptor_sets"},
    {"shared_memory_upload_bytes"},
    {"shared_memory_upload_ranges"},
    {"shared_memory_write_invalidations"},
    {"vertex_fetch_range_requests"},
    {"pipelines_created_on_gpu_thread"},
    {"gpu_submissions"},
    {"render_passes_begun"},
    {"render_targets_created"},
    {"render_targets_live", platform::CounterType::kGauge},
    {"textures_loaded"},
    {"texture_load_bytes"},
    {"texture_binding_resets"},
    {"extent_estimator_vs_executions"},
    {"async_placeholder_draws_skipped"},
    {"frames_skipped_incomplete"},
    {"cp_idle_us"},
    {"gpu_wait_us"},
});

/**
 * Registers the Xenos driver counters. Repeated calls change nothing. A counter that does not fit
 * the table logs a warning and is left out.
 */
inline void RegisterXenosCounters() {
  for (const XenosCounter& xenos_counter : kXenosCounters) {
    if (auto counter = platform::RegisterCounter(xenos_counter.name, xenos_counter.type);
        !counter) {
      REXGPU_WARN("{}", counter.error().message);
    }
  }
}

/**
 * Returns the microseconds elapsed since a host tick count, for the wait time counters.
 *
 * @param start_ticks A value of Clock::GetHostTickCount.
 */
inline i64 HostMicrosecondsSince(u64 start_ticks) {
  const u64 ticks = Clock::GetHostTickCount() - start_ticks;
  return static_cast<i64>(ticks * 1000000 / Clock::GetHostTickFrequency());
}

}  // namespace rex::gpu
