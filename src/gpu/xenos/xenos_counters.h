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

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include <rex/types.h>
#include "gpu/xenos/gpu_timestamp_ring.h"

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
    {"shared_memory_early_uploads"},
    {"shared_memory_write_invalidations"},
    {"shared_memory_write_faults"},
    {"vertex_fetch_range_requests"},
    {"pipelines_created_on_gpu_thread"},
    {"pipelines_bound_late"},
    {"gpu_submissions"},
    {"render_passes_begun"},
    {"render_targets_created"},
    {"render_targets_reused"},
    {"render_targets_live", platform::CounterType::kGauge},
    {"render_target_memory_bytes", platform::CounterType::kGauge},
    {"textures_loaded"},
    {"texture_load_bytes"},
    {"texture_binding_resets"},
    {"extent_estimator_vs_indices"},
    {"extent_estimator_vs_executions"},
    {"async_placeholder_draws_skipped"},
    {"frames_skipped_incomplete"},
    {"cp_idle_us"},
    {"gpu_wait_us"},
    {"gpu_busy_us"},
    {"gpu_timed_submissions"},
    {"gpu_untimed_submissions"},
    {"pm4_read_ptr_writebacks"},
    {"pm4_burst_dwords"},
    {"host_viewport_recomputed"},
    {"zpd_events"},
    {"zpd_host_results"},
    {"zpd_query_splits"},
    {"viz_query_events"},
    {"viz_predicated_draws"},
    {"extent_events"},
    {"screen_extent_vertices"},
    {"memexport_whole_memory_draws"},
    {"memexport_readback_changed_bytes"},
    {"memexport_index_snapshots"},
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

/** Adds GPU timestamp ring totals to the GPU time counters and checks the first results. */
class GPUTimeCounters {
 public:
  /** Results checked before trusting the timestamps. */
  static constexpr u64 kCheckedResults = 64;

  /**
   * Adds totals to gpu_busy_us, gpu_timed_submissions and gpu_untimed_submissions. The part of
   * the busy time below a microsecond carries over to the next call. Logs once when a submission
   * first finds every slot busy, since gpu_busy_us then leaves it out.
   *
   * @return False once, when more than half of the first kCheckedResults results are untimed.
   * Submissions without a slot have no results and are not checked.
   */
  bool Add(const GPUTimestampRing::Totals& totals) {
    busy_ns_rest_ += totals.busy_ns;
    const f64 busy_us = std::floor(busy_ns_rest_ / 1000.0);
    busy_ns_rest_ -= busy_us * 1000.0;
    AddTo(busy_us_id_, "gpu_busy_us", static_cast<i64>(busy_us));
    AddTo(timed_id_, "gpu_timed_submissions", static_cast<i64>(totals.timed));
    AddTo(untimed_id_, "gpu_untimed_submissions", static_cast<i64>(totals.untimed));
    if (totals.no_slot != 0 && !no_slot_logged_) {
      no_slot_logged_ = true;
      REXGPU_WARN(
          "perf.gpu_timing: every timestamp slot was busy, gpu_busy_us leaves out the untimed "
          "submissions");
    }
    if (checked_ >= kCheckedResults) {
      return true;
    }
    const u64 untimed_results = totals.untimed - std::min(totals.no_slot, totals.untimed);
    checked_ += totals.timed + untimed_results;
    checked_untimed_ += untimed_results;
    return checked_ < kCheckedResults || checked_untimed_ * 2 <= checked_;
  }

 private:
  static void AddTo(std::optional<platform::CounterID>& id, const char* name, i64 delta) {
    if (!id) {
      id = platform::FindCounter(name);
    }
    if (id) {
      platform::IncrementCounter(*id, delta);
    }
  }

  std::optional<platform::CounterID> busy_us_id_;
  std::optional<platform::CounterID> timed_id_;
  std::optional<platform::CounterID> untimed_id_;
  f64 busy_ns_rest_ = 0.0;
  u64 checked_ = 0;
  u64 checked_untimed_ = 0;
  bool no_slot_logged_ = false;
};

}  // namespace rex::gpu
