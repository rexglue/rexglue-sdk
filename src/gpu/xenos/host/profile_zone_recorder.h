/**
 * @file        gpu/xenos/host/profile_zone_recorder.h
 * @brief       Profiler zones of the commands in a deferred command stream.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <vector>

#include <rex/types.h>
#include "gpu/xenos/host/deferred_stream.h"

namespace tracy {
struct SourceLocationData;
}  // namespace tracy

namespace rex::gpu {

/**
 * Writes the begin and end commands of nested profiler zones into a deferred stream. The begin
 * command has the source location of the zone as its argument. Without a connected profiler it
 * writes nothing. No zone stays open past the end of its submission.
 *
 * @tparam CommandType The command enum of the driver.
 * @tparam BeginCommand The command that begins a zone.
 * @tparam EndCommand The command that ends the innermost zone.
 */
template <typename CommandType, CommandType BeginCommand, CommandType EndCommand>
class ProfileZoneRecorder {
 public:
  /** @param stream The stream, which outlives the recorder. */
  explicit ProfileZoneRecorder(DeferredStream<CommandType>& stream) : stream_(stream) {}

  /**
   * Starts the zones of a submission.
   *
   * @param connected Whether a profiler takes the zones of this submission.
   */
  void BeginSubmission(bool connected) {
    connected_ = connected;
    zone_count_ = 0;
    run_ = 0;
    open_.clear();
  }

  /** Ends every open zone. */
  void EndSubmission() {
    while (!open_.empty()) {
      EndInnermost();
    }
  }

  /** Returns the zones begun in the submission. */
  u32 GetZoneCount() const { return zone_count_; }

  /**
   * Begins a zone inside the open ones.
   *
   * @param location The source location, which stays valid until the profiler stops.
   * @return The zone for End, 0 without a profiler.
   */
  u32 Begin(const tracy::SourceLocationData* location) {
    if (!connected_) [[likely]] {
      return 0;
    }
    *static_cast<const tracy::SourceLocationData**>(
        stream_.Write(BeginCommand, sizeof(const tracy::SourceLocationData*))) = location;
    ++zone_count_;
    open_.push_back(++last_zone_);
    return last_zone_;
  }

  /**
   * Ends a zone and the zones inside it. Does nothing when the zone has ended, as it has when its
   * submission ended first.
   */
  void End(u32 zone) {
    if (zone == 0) [[likely]] {
      return;
    }
    if (std::ranges::find(open_, zone) == open_.end()) {
      return;
    }
    // Zone numbers rise from the outermost to the innermost.
    while (!open_.empty() && open_.back() >= zone) {
      EndInnermost();
    }
  }

  /** Begins a run, a zone that stays open until EndRun, unless one is open. */
  void BeginRun(const tracy::SourceLocationData* location) {
    if (!connected_ || run_ != 0) [[likely]] {
      return;
    }
    run_ = Begin(location);
  }

  /** Ends the open run, if any. */
  void EndRun() { End(run_); }

 private:
  void EndInnermost() {
    stream_.Write(EndCommand, 0);
    if (open_.back() == run_) {
      run_ = 0;
    }
    open_.pop_back();
  }

  DeferredStream<CommandType>& stream_;
  bool connected_ = false;
  u32 zone_count_ = 0;
  u32 last_zone_ = 0;
  u32 run_ = 0;
  std::vector<u32> open_;
};

}  // namespace rex::gpu