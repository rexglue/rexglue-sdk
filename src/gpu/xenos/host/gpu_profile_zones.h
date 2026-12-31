/**
 * @file        gpu/xenos/host/gpu_profile_zones.h
 * @brief       GPU zones of a queue in the Tracy profiler.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform/perf.h>

#ifdef REXGLUE_ENABLE_PROFILING

#include <algorithm>
#include <chrono>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <tracy/TracyC.h>

#include <rex/logging/log_category.h>
#include <rex/types.h>
#include "gpu/xenos/gpu_timestamp_ring.h"
#include "gpu/xenos/host/gpu_zone_ring.h"

namespace rex::gpu {

/**
 * A Tracy GPU context and the timestamp queries of its zones. Every submission is one outer zone.
 * The results go to Tracy after the submission completes. Zones exist only for the submissions
 * begun with a connected profiler. Not thread safe.
 *
 * @tparam Timestamps The timestamp queries of the graphics API, with kContextType or
 * GetContextType().
 */
template <typename Timestamps>
class GPUProfileZones {
 public:
  /** The query numbers of Tracy have 16 bits. */
  static constexpr u32 kQueryCount = 32768;

  /**
   * Creates the queries and the Tracy context when Tracy runs. Tracy sends the context again for
   * every connection, so it exists before the first one.
   *
   * @param name The context name in the capture.
   * @param args The arguments of Timestamps::Initialize after the query count.
   */
  template <typename... Args>
  void Initialize(std::string_view name, Args&&... args) {
    if (!TracyIsStarted) {
      return;
    }
    if (!timestamps_.Initialize(kQueryCount, std::forward<Args>(args)...)) {
      timestamps_.Shutdown();
      REXGPU_WARN("No timestamp queries for {}, a capture leaves out its GPU zones", name);
      return;
    }
    ring_ = GPUZoneRing(kQueryCount);
    busy_time_.Configure(timestamps_.GetValidBits(), timestamps_.GetNsPerTick());
    context_ = tracy::GetGpuCtxCounter().fetch_add(1);
    const std::optional<u64> clock = timestamps_.ReadClock();
    calibrated_ = clock.has_value();
    created_ = std::chrono::steady_clock::now();
    ___tracy_emit_gpu_new_context_serial({
        .gpuTime = static_cast<i64>(clock.value_or(0)),
        .period = static_cast<f32>(timestamps_.GetNsPerTick()),
        .context = context_,
        .flags = static_cast<u8>(calibrated_ ? tracy::GpuContextCalibration : 0),
        .type = static_cast<u8>(GetContextType()),
    });
    ___tracy_emit_gpu_context_name_serial(
        {.context = context_, .name = name.data(), .len = static_cast<u16>(name.size())});
    usable_ = true;
  }

  /** Releases the queries. The GPU must have completed every submission or be lost. */
  void Shutdown() {
    timestamps_.Shutdown();
    *this = GPUProfileZones();
  }

  /** Stops the zones for good, after a lost device or a failed submit. */
  void Stop() {
    usable_ = false;
    recording_ = false;
  }

  /** True when a profiler takes zones now. */
  bool IsConnected() const { return usable_ && REX_PROFILE_IS_CONNECTED(); }

  /**
   * Begins the outer zone of a submission. Does nothing without a connected profiler. When the
   * free queries do not suffice, the submission has no zones.
   *
   * @param list The open command list, outside a render pass.
   * @param submission The submission number, above the previous one.
   * @param zone_count The zones that Begin can add. It refuses more.
   * @param location The source location of the outer zone.
   */
  void BeginSubmission(Timestamps::CommandList list, u64 submission, u32 zone_count,
                       const tracy::SourceLocationData* location) {
    if (!IsConnected()) {
      return;
    }
    const u64 connection = tracy::GetProfiler().ConnectionId();
    Calibrate(connection);
    if (!ring_.Open(submission, connection, 2 * (zone_count + 1))) {
      if (!full_logged_) {
        full_logged_ = true;
        REXGPU_WARN("Every timestamp query is in use, the capture lacks GPU zones");
      }
      return;
    }
    list_ = list;
    recording_ = true;
    open_zones_ = 0;
    timestamps_.Reset(list, ring_.GetOpen().first, ring_.GetOpen().capacity);
    Begin(location);
  }

  /** Ends the outer zone of the submission. */
  void EndSubmission() {
    if (!recording_) {
      return;
    }
    End();
    timestamps_.Resolve(list_, ring_.GetOpen().first, ring_.GetOpen().used);
    ring_.Close();
    recording_ = false;
  }

  /**
   * Begins a zone in the command list of the submission.
   *
   * @param location The source location, which stays valid until the profiler stops.
   * @return The zone for End, 0 when the submission has no zones or no free queries.
   */
  u32 Begin(const tracy::SourceLocationData* location) {
    const std::optional<u32> query = WriteBeginQuery();
    if (!query) {
      return 0;
    }
    if (HasConnection(ring_.GetOpen().connection)) {
      ___tracy_emit_gpu_zone_begin_serial({.srcloc = reinterpret_cast<u64>(location),
                                           .queryId = static_cast<u16>(*query),
                                           .context = context_});
    }
    return 1;
  }

  /**
   * Begins a zone with a name made at run time.
   *
   * @param name The zone name, copied by the call.
   * @return The zone for End, 0 when the submission has no zones or no free queries.
   */
  u32 Begin(std::string_view name) {
    const std::optional<u32> query = WriteBeginQuery();
    if (!query) {
      return 0;
    }
    if (HasConnection(ring_.GetOpen().connection)) {
      const std::string_view file = __FILE__;
      const std::string_view function = __func__;
      const std::string_view zone = name.substr(0, kMaxNameLength);
      const u64 location =
          ___tracy_alloc_srcloc_name(__LINE__, file.data(), file.size(), function.data(),
                                     function.size(), zone.data(), zone.size(), 0);
      ___tracy_emit_gpu_zone_begin_alloc_serial(
          {.srcloc = location, .queryId = static_cast<u16>(*query), .context = context_});
    }
    return 1;
  }

  /** Ends the innermost zone. */
  void End() {
    if (!recording_ || open_zones_ == 0) {
      return;
    }
    --open_zones_;
    const u32 query = ring_.Take();
    timestamps_.Write(list_, query);
    if (HasConnection(ring_.GetOpen().connection)) {
      ___tracy_emit_gpu_zone_end_serial({.queryId = static_cast<u16>(query), .context = context_});
    }
  }

  /** Ends the innermost zone when Begin returned a zone. */
  void End(u32 zone) {
    if (zone != 0) {
      End();
    }
  }

  /**
   * Sends the timestamps of the completed submissions to Tracy.
   *
   * @param completed The last completed submission. UINT64_MAX is a lost device.
   */
  void CompleteSubmissions(u64 completed) {
    if (!usable_) {
      return;
    }
    if (completed == UINT64_MAX) {
      Stop();
      return;
    }
    while (const std::optional<GPUZoneRing::Range> range = ring_.PopCompleted(completed)) {
      ticks_.resize(range->used);
      if (timestamps_.Read(range->first, ticks_) && ticks_.front() != 0 &&
          ticks_.back() >= ticks_.front()) {
        last_ticks_ = ticks_.back();
        // A slot held only here is always free, however many submissions are in flight.
        busy_time_.BeginSubmission(range->submission);
        busy_time_.Complete(range->submission, ticks_.front(), ticks_.back());
      } else {
        // Tracy needs a time for every query before the query is used again.
        std::ranges::fill(ticks_, last_ticks_);
      }
      if (!HasConnection(range->connection)) {
        continue;
      }
      if (!calibrated_ && synced_connection_ != range->connection) {
        synced_connection_ = range->connection;
        ___tracy_emit_gpu_time_sync_serial(
            {.gpuTime = static_cast<i64>(ticks_.back()), .context = context_});
      }
      for (u32 i = 0; i < range->used; ++i) {
        ___tracy_emit_gpu_time_serial({.gpuTime = static_cast<i64>(ticks_[i]),
                                       .queryId = static_cast<u16>(range->first + i),
                                       .context = context_});
      }
    }
  }

  /** Returns the GPU busy time of the submissions completed since the last call. */
  f64 TakeBusyMilliseconds() { return busy_time_.TakeTotals().busy_ns / 1.0e6; }

 private:
  static constexpr auto kCalibrationInterval = std::chrono::seconds(1);
  static constexpr size_t kMaxNameLength = 1024;

  tracy::GpuContextType GetContextType() const {
    if constexpr (requires { timestamps_.GetContextType(); }) {
      return timestamps_.GetContextType();
    } else {
      return Timestamps::kContextType;
    }
  }

  /**
   * Writes the begin query of a new zone, or returns empty when the range cannot also hold the
   * end of that zone and of every open zone.
   */
  std::optional<u32> WriteBeginQuery() {
    if (!recording_ || ring_.GetFree() < open_zones_ + 2) {
      return std::nullopt;
    }
    ++open_zones_;
    const u32 query = ring_.Take();
    timestamps_.Write(list_, query);
    return query;
  }

  /** True while the profiler connection is the given one, not a later one. */
  static bool HasConnection(u64 connection) {
    return REX_PROFILE_IS_CONNECTED() && tracy::GetProfiler().ConnectionId() == connection;
  }

  /** Sends the relation of CPU and GPU time at most once per interval and for a new connection. */
  void Calibrate(u64 connection) {
    if (!calibrated_ || (calibrated_connection_ == connection &&
                         std::chrono::steady_clock::now() - calibration_ < kCalibrationInterval)) {
      return;
    }
    const std::optional<u64> clock = timestamps_.ReadClock();
    if (!clock) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    // A new connection starts from the times of the context.
    const auto previous = calibrated_connection_ == connection ? calibration_ : created_;
    ___tracy_emit_gpu_calibration_serial({
        .gpuTime = static_cast<i64>(*clock),
        .cpuDelta = std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous).count(),
        .context = context_,
    });
    calibration_ = now;
    calibrated_connection_ = connection;
  }

  Timestamps timestamps_;
  GPUZoneRing ring_;
  GPUTimestampRing busy_time_;
  Timestamps::CommandList list_ = {};
  std::vector<u64> ticks_;
  u64 last_ticks_ = 0;
  std::chrono::steady_clock::time_point created_;
  std::chrono::steady_clock::time_point calibration_;
  /** Connection numbers start at 1. */
  u64 calibrated_connection_ = 0;
  u64 synced_connection_ = 0;
  u32 open_zones_ = 0;
  u8 context_ = 0;
  bool usable_ = false;
  bool recording_ = false;
  bool calibrated_ = false;
  bool full_logged_ = false;
};

}  // namespace rex::gpu

#endif  // REXGLUE_ENABLE_PROFILING