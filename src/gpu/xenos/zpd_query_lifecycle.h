/**
 * @file        gpu/xenos/zpd_query_lifecycle.h
 * @brief       Host occlusion query lifecycle for guest ZPD BEGIN and END reports.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <bit>
#include <limits>
#include <span>
#include <unordered_map>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

/** 0xFFFFFEED, which Direct3D stores in a report before D3DISSUE_END, as read from guest memory. */
inline constexpr u32 kZpdReportEndMarker = std::byteswap(0xFFFFFEEDu);

/** Reports whether a ZPD report holds the D3DISSUE_END marker. Older Direct3D uses ZFail. */
inline bool IsZpdEndReport(const xenos::DepthSampleCounts& counts) {
  return counts.ZPass_A == kZpdReportEndMarker || counts.ZPass_B == kZpdReportEndMarker ||
         counts.ZFail_A == kZpdReportEndMarker || counts.ZFail_B == kZpdReportEndMarker;
}

/**
 * One guest occlusion query, from its BEGIN report to its END report, measured as host query
 * segments. A segment closes at every submission end and the next one opens with the next
 * submission, so a query may span submissions. The END report may be at another address than the
 * BEGIN report: Direct3D gives each its own block. Guest misuse never disables host queries; a
 * host failure disables them for the session. A host may also keep segments inside render passes
 * (OnPassBegin, OnPassEnd); a query that saw no render pass then measured nothing.
 *
 * The host, a backend adapter, provides:
 * - bool BeginSubmission(): opens a submission if none is open.
 * - bool OpenSegment(u32& host_index): begins a host query in the open submission. Leaving
 *   host_index at kNoSegment defers the segment to the next OnPassBegin.
 * - void EndSegment(u32 host_index, bool keep): ends it, and when keep is set copies its result.
 * - bool RetireLater(std::span<const u32> host_indices): takes over the END report, writing it
 *   once the copies complete; false to resolve now.
 * - bool Resolve(std::span<const u32> host_indices, u64& host_samples): waits for the copies and
 *   sums them.
 * - void WriteZero(), WriteFake(), WriteResult(u64 host_samples): write the event's report.
 * - void OnDisabled(DisableReason reason).
 */
class ZpdQueryLifecycle {
 public:
  // Segments may follow render passes, so a query can need many.
  static constexpr u32 kMaxSegments = 256;
  static constexpr u32 kNoSegment = std::numeric_limits<u32>::max();

  enum class DisableReason : u8 {
    kNone,
    kSubmission,
    kReadback,
  };

  static constexpr const char* GetDisableReasonName(DisableReason reason) {
    switch (reason) {
      case DisableReason::kSubmission:
        return "submission";
      case DisableReason::kReadback:
        return "readback";
      default:
        return "none";
    }
  }

  struct Stats {
    u64 begins = 0;
    u64 ends = 0;
    u64 restarts = 0;
    u64 unpaired_ends = 0;
    u64 splits = 0;
    u64 lossy_ends = 0;
    u64 deferred_ends = 0;
    u64 fallbacks = 0;
    u64 pipeline_awaits = 0;
    u64 pass_segments = 0;
    u64 empty_ends = 0;
  };

  bool IsActive() const { return active_; }
  bool IsDisabled() const { return disable_reason_ != DisableReason::kNone; }
  bool IsLossy() const { return lossy_; }
  bool HasOpenSegment() const { return open_segment_ != kNoSegment; }
  /** Whether draws now add to a host count the END will report. */
  bool IsMeasuring() const { return active_ && !lossy_; }
  DisableReason GetDisableReason() const { return disable_reason_; }
  u32 GetBeginAddress() const { return begin_address_; }
  u32 GetOpenSegment() const { return open_segment_; }
  std::span<const u32> GetClosedSegments() const { return {segments_.data(), segment_count_}; }
  const Stats& GetStats() const { return stats_; }

  /** Forgets everything, the sticky disable included. For a new device. */
  void Reset() { *this = {}; }

  /**
   * Handles one EVENT_WRITE_ZPD.
   *
   * @param is_end Whether the report holds the D3DISSUE_END marker.
   * @param address The report address, kept for BEGIN.
   * @param host_queries Whether host queries may run now; when not, an active query is dropped.
   */
  template <typename Host>
  void OnEvent(Host& host, bool is_end, u32 address, bool host_queries) {
    if (!host_queries || IsDisabled()) {
      Abandon(host);
      WriteFallback(host, is_end);
      return;
    }
    if (!is_end) {
      ++stats_.begins;
      if (active_) {
        // A BEGIN before the END of the previous query restarts it.
        ++stats_.restarts;
        Abandon(host);
      }
      host.WriteZero();
      if (!host.BeginSubmission()) {
        Disable(host, DisableReason::kSubmission);
        return;
      }
      active_ = true;
      begin_address_ = address;
      OpenSegmentNow(host);
      return;
    }
    if (!active_) {
      // An END without a BEGIN: nothing was measured.
      ++stats_.unpaired_ends;
      WriteFallback(host, true);
      return;
    }
    ++stats_.ends;
    if (HasOpenSegment()) {
      host.EndSegment(open_segment_, true);
      segments_[segment_count_++] = open_segment_;
      open_segment_ = kNoSegment;
    }
    const bool lossy = lossy_;
    std::array<u32, kMaxSegments> segments = segments_;
    const u32 segment_count = segment_count_;
    Finish();
    if (lossy) {
      ++stats_.lossy_ends;
      WriteFallback(host, true);
      return;
    }
    if (!segment_count) {
      // Every segment was deferred to a render pass that never began.
      ++stats_.empty_ends;
      host.WriteResult(0);
      return;
    }
    const std::span<const u32> closed(segments.data(), segment_count);
    if (host.RetireLater(closed)) {
      ++stats_.deferred_ends;
      return;
    }
    u64 host_samples = 0;
    if (!host.Resolve(closed, host_samples)) {
      Disable(host, DisableReason::kReadback);
      WriteFallback(host, true);
      return;
    }
    host.WriteResult(host_samples);
  }

  /** Opens the next segment of an active query. Call when a submission opens. */
  template <typename Host>
  void OnSubmissionBegin(Host& host) {
    if (active_ && !HasOpenSegment() && !lossy_) {
      OpenSegmentNow(host);
    }
  }

  /**
   * Closes the open segment and keeps its result. Call before a submission ends.
   *
   * @return Whether a segment was closed, which splits the query across submissions.
   */
  template <typename Host>
  bool OnSubmissionEnd(Host& host) {
    if (!HasOpenSegment()) {
      return false;
    }
    host.EndSegment(open_segment_, true);
    segments_[segment_count_++] = open_segment_;
    open_segment_ = kNoSegment;
    ++stats_.splits;
    return true;
  }

  /** Opens a deferred segment of an active query. Call once a render pass has begun. */
  template <typename Host>
  void OnPassBegin(Host& host) {
    OnSubmissionBegin(host);
  }

  /**
   * Closes the open segment and keeps its result. Call before a render pass ends, for a segment
   * that began inside it.
   */
  template <typename Host>
  bool OnPassEnd(Host& host) {
    if (!HasOpenSegment()) {
      return false;
    }
    host.EndSegment(open_segment_, true);
    segments_[segment_count_++] = open_segment_;
    open_segment_ = kNoSegment;
    ++stats_.pass_segments;
    return true;
  }

  /** A draw in the query waited for its pipeline instead of being skipped. */
  void CountPipelineAwait() { ++stats_.pipeline_awaits; }

  /** Drops the active query, ending its open segment without a result. */
  template <typename Host>
  void Abandon(Host& host) {
    if (HasOpenSegment()) {
      host.EndSegment(open_segment_, false);
    }
    Finish();
  }

  /** Drops the active query and falls back for the rest of the session. */
  template <typename Host>
  void Disable(Host& host, DisableReason reason) {
    Abandon(host);
    if (!IsDisabled()) {
      disable_reason_ = reason;
      host.OnDisabled(reason);
    }
  }

 private:
  template <typename Host>
  void OpenSegmentNow(Host& host) {
    // Past kMaxSegments the count is unknown, and the END falls back.
    u32 host_index = kNoSegment;
    if (segment_count_ >= kMaxSegments || !host.OpenSegment(host_index)) {
      lossy_ = true;
      return;
    }
    open_segment_ = host_index;
  }

  template <typename Host>
  void WriteFallback(Host& host, bool is_end) {
    ++stats_.fallbacks;
    if (is_end) {
      host.WriteFake();
    } else {
      host.WriteZero();
    }
  }

  void Finish() {
    active_ = false;
    lossy_ = false;
    begin_address_ = 0;
    open_segment_ = kNoSegment;
    segment_count_ = 0;
  }

  std::array<u32, kMaxSegments> segments_{};
  u32 segment_count_ = 0;
  u32 open_segment_ = kNoSegment;
  u32 begin_address_ = 0;
  bool active_ = false;
  bool lossy_ = false;
  DisableReason disable_reason_ = DisableReason::kNone;
  Stats stats_;
};

/**
 * Whether a draw may be skipped while its pipeline is created asynchronously. A skipped draw adds
 * nothing to the query measuring it, so the guest would see its geometry as hidden.
 */
inline bool MaySkipDrawForPendingPipeline(const ZpdQueryLifecycle& lifecycle,
                                          bool lifecycle_enabled, bool await_enabled) {
  return !(lifecycle_enabled && await_enabled && lifecycle.IsMeasuring());
}

/**
 * Host occlusion query slots: whether a deferred retire still reads a slot's result, so the slot
 * must not be reused, and whether a slot was reset on the host after its last use.
 */
class ZpdQuerySlots {
 public:
  enum class State : u8 {
    /** Possibly used since its last reset: reset before the next use. */
    kUsed,
    /** A deferred retire reads its result. */
    kPending,
    /** Reset on the host after its result was read. */
    kReset,
  };

  /** Forgets everything; every slot needs a reset before its first use. */
  void Reset(u32 capacity) {
    states_.assign(capacity, State::kUsed);
    pending_count_ = 0;
  }

  u32 GetCapacity() const { return static_cast<u32>(states_.size()); }
  u32 GetPendingCount() const { return pending_count_; }
  State GetState(u32 index) const { return index < states_.size() ? states_[index] : State::kUsed; }
  bool IsPending(u32 index) const { return GetState(index) == State::kPending; }

  /**
   * Takes a slot for a new host query.
   *
   * @return Whether the slot was reset on the host, so it needs no reset before use.
   */
  bool TakeForUse(u32 index) {
    if (index >= states_.size()) {
      return false;
    }
    if (states_[index] == State::kPending) {
      --pending_count_;
    }
    const bool reset = states_[index] == State::kReset;
    states_[index] = State::kUsed;
    return reset;
  }

  void MarkPending(std::span<const u32> indices) {
    for (u32 index : indices) {
      if (index < states_.size() && states_[index] != State::kPending) {
        states_[index] = State::kPending;
        ++pending_count_;
      }
    }
  }

  /** Ends the deferred retire of the slots, which were reset on the host when reset is set. */
  void Release(std::span<const u32> indices, bool reset) {
    for (u32 index : indices) {
      if (index < states_.size() && states_[index] == State::kPending) {
        states_[index] = reset ? State::kReset : State::kUsed;
        --pending_count_;
      }
    }
  }

 private:
  std::vector<State> states_;
  u32 pending_count_ = 0;
};

/**
 * Orders deferred END report writes. Any later write to the same report, deferred or not,
 * supersedes a pending one, so a result that completes late never overwrites newer data.
 */
class ZpdReportRetires {
 public:
  /** Registers a deferred write and returns its sequence number. */
  u64 Add(u32 address) {
    const u64 sequence = ++sequence_;
    latest_[address] = sequence;
    return sequence;
  }

  /** Call before writing a report now. */
  void Supersede(u32 address) {
    if (!latest_.empty()) {
      latest_.erase(address);
    }
  }

  /** Ends a deferred write and returns whether it may still write its report. */
  bool Finish(u32 address, u64 sequence) {
    auto it = latest_.find(address);
    if (it == latest_.end() || it->second != sequence) {
      return false;
    }
    latest_.erase(it);
    return true;
  }

  /** Whether a deferred write to the report is still pending. */
  bool IsPending(u32 address) const { return latest_.contains(address); }
  size_t GetPendingReports() const { return latest_.size(); }
  void Reset() { latest_.clear(); }

 private:
  std::unordered_map<u32, u64> latest_;
  u64 sequence_ = 0;
};

}  // namespace rex::gpu
