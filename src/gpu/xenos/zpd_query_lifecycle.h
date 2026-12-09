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

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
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
 * (OnPassBegin, OnPassEnd); a query that saw no render pass then measured nothing. Such a host
 * raises the query's segment limit to kMaxPassSegments, and once PassSegmentsExhausted it lets the
 * remaining segments span render passes.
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
 *
 * The running counter (OnRunningEvent) instead measures the interval between consecutive events
 * while any guest query is open, and writes every report with a running sum of the intervals,
 * in event order, so overlapping queries each get their own End - Begin. The sum restarts at 0
 * once no query is open, so a query that overlaps none gets 0 at BEGIN and its count at END.
 * It also needs:
 * - bool ResolveLater(std::span<const u32> host_indices, u64 ticket): calls OnIntervalResolved
 *   once the copies complete; false to resolve now.
 * - u32 NormalizeSamples(u64 host_samples), u32 FakeSamples().
 * - void WriteReport(u32 address, u32 samples, bool is_end),
 *   WriteReportFallback(u32 address, bool is_end).
 */
class ZpdQueryLifecycle {
 public:
  static constexpr u32 kMaxSegments = 64;
  // Segments may follow render passes, so such a query can need many.
  static constexpr u32 kMaxPassSegments = 256;
  // In-pass segments a query may use, leaving kMaxSegments for segments that span passes.
  static constexpr u32 kPassSegmentBudget = kMaxPassSegments - kMaxSegments;
  static constexpr u32 kNoSegment = std::numeric_limits<u32>::max();
  // Running counter: guest queries tracked as open at once.
  static constexpr u32 kMaxOpenQueries = 64;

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
    /** A query used its in-pass budget, and its remaining segments span render passes. */
    u64 pass_fallbacks = 0;
    /** Running counter: a BEGIN while another query was open. */
    u64 overlaps = 0;
    /** Running counter: reports written after a later event, behind an unresolved interval. */
    u64 queued_reports = 0;
  };

  bool IsActive() const { return active_; }
  bool IsDisabled() const { return disable_reason_ != DisableReason::kNone; }
  bool IsLossy() const { return lossy_; }
  u32 GetSegmentLimit() const { return segment_limit_; }
  bool HasOpenSegment() const { return open_segment_ != kNoSegment; }
  /** Whether draws now add to a host count the END will report. */
  bool IsMeasuring() const { return active_ && !lossy_; }
  DisableReason GetDisableReason() const { return disable_reason_; }
  u32 GetBeginAddress() const { return begin_address_; }
  u32 GetOpenSegment() const { return open_segment_; }
  std::span<const u32> GetClosedSegments() const { return {segments_.data(), segment_count_}; }
  const Stats& GetStats() const { return stats_; }
  bool IsRunning() const { return running_; }
  /** Running counter: guest queries open now. */
  u32 GetOpenQueries() const { return static_cast<u32>(open_.size()); }
  /** Running counter: reports not written yet. */
  size_t GetQueuedReports() const { return reports_.size(); }
  /** Running counter: the sum the next report starts from. */
  u32 GetRunningSamples() const { return counter_; }
  /** Whether an interval is measured or a query is open, so Abandon has something to drop. */
  bool IsTracking() const { return active_ || !open_.empty(); }

  /**
   * Whether an END marker at the address may be stale: no query is open, and an END report there
   * is not written yet, so the marker is the one that report still holds.
   */
  bool MayHoldStaleEndMarker(u32 address) const {
    if (!open_.empty()) {
      return false;
    }
    for (const RunningReport& report : reports_) {
      if (report.is_end && report.address == address) {
        return true;
      }
    }
    return false;
  }

  /** Forgets everything, the sticky disable included. For a new device. */
  void Reset() {
    // Tickets stay unique, so a late OnIntervalResolved never matches a new report.
    const u64 ticket = ticket_;
    *this = {};
    ticket_ = ticket;
  }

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
    std::array<u32, kMaxPassSegments> segments;
    const u32 segment_count = segment_count_;
    std::copy_n(segments_.begin(), segment_count, segments.begin());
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

  /**
   * Switches between OnEvent and OnRunningEvent. Drops the measured interval and the open
   * queries; reports not written yet get the fallback.
   */
  template <typename Host>
  void SetRunning(Host& host, bool running) {
    if (running == running_) {
      return;
    }
    Abandon(host);
    FlushReports(host);
    running_ = running;
  }

  /**
   * Handles one EVENT_WRITE_ZPD with the running counter: ends the interval measured since the
   * previous event, queues the report, and measures the next interval while a query is open.
   */
  template <typename Host>
  void OnRunningEvent(Host& host, bool is_end, u32 address, bool host_queries) {
    if (!host_queries || IsDisabled()) {
      Abandon(host);
      FlushReports(host);
      WriteFallback(host, is_end);
      return;
    }
    if (is_end) {
      ++stats_.ends;
    } else {
      ++stats_.begins;
    }
    RunningReport report;
    report.address = address;
    report.ticket = ++ticket_;
    report.is_end = is_end;
    if (!is_end) {
      bool reopened = false;
      for (u32 open_address : open_) {
        reopened |= open_address == address;
      }
      if (reopened) {
        // Issued again before its END, the query restarts from this report.
        ++stats_.restarts;
      } else {
        if (!open_.empty()) {
          ++stats_.overlaps;
        }
        if (open_.size() >= kMaxOpenQueries) {
          open_.pop_front();
        }
        open_.push_back(address);
      }
    } else if (open_.empty()) {
      // An END without a BEGIN: nothing was measured.
      ++stats_.unpaired_ends;
      ++stats_.fallbacks;
      report.fallback = true;
    } else {
      open_.pop_front();
    }
    report.rebase = open_.empty();
    if (!active_) {
      reports_.push_back(report);
    } else {
      if (HasOpenSegment()) {
        host.EndSegment(open_segment_, true);
        segments_[segment_count_++] = open_segment_;
        open_segment_ = kNoSegment;
      }
      const bool lossy = lossy_;
      std::array<u32, kMaxPassSegments> segments;
      const u32 segment_count = segment_count_;
      std::copy_n(segments_.begin(), segment_count, segments.begin());
      Finish();
      if (lossy) {
        ++stats_.lossy_ends;
        report.delta = host.FakeSamples();
        reports_.push_back(report);
      } else if (!segment_count) {
        ++stats_.empty_ends;
        reports_.push_back(report);
      } else {
        // Queued first: ResolveLater may resolve it at once.
        report.resolved = false;
        reports_.push_back(report);
        const std::span<const u32> closed(segments.data(), segment_count);
        if (host.ResolveLater(closed, report.ticket)) {
          ++stats_.deferred_ends;
        } else {
          u64 host_samples = 0;
          if (!host.Resolve(closed, host_samples)) {
            Disable(host, DisableReason::kReadback);
            FlushReports(host);
            return;
          }
          OnIntervalResolved(host, report.ticket, true, host.NormalizeSamples(host_samples));
        }
      }
    }
    RetireReports(host);
    if (!reports_.empty() && reports_.back().ticket == report.ticket) {
      ++stats_.queued_reports;
    }
    if (open_.empty()) {
      return;
    }
    if (!host.BeginSubmission()) {
      Disable(host, DisableReason::kSubmission);
      FlushReports(host);
      return;
    }
    active_ = true;
    begin_address_ = open_.front();
    OpenSegmentNow(host);
  }

  /**
   * Running counter: the copies of an interval ResolveLater took completed, or never will.
   *
   * @param samples The normalized count, used when completed.
   */
  template <typename Host>
  void OnIntervalResolved(Host& host, u64 ticket, bool completed, u32 samples) {
    for (RunningReport& report : reports_) {
      if (report.ticket == ticket && !report.resolved) {
        report.delta = completed ? samples : host.FakeSamples();
        report.resolved = true;
        RetireReports(host);
        return;
      }
    }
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

  /**
   * The most segments a query may close, kMaxSegments to kMaxPassSegments; past it the END falls
   * back. Set before a BEGIN; kept until changed.
   */
  void SetSegmentLimit(u32 limit) {
    segment_limit_ = std::clamp(limit, kMaxSegments, kMaxPassSegments);
  }

  /**
   * Whether an active query waiting for a render pass used its in-pass budget, so its next
   * segment should begin outside a render pass and span them.
   */
  bool PassSegmentsExhausted() const {
    return active_ && !lossy_ && !HasOpenSegment() && segment_count_ >= kPassSegmentBudget;
  }

  /** The host let an exhausted query's remaining segments span render passes. */
  void CountPassFallback() { ++stats_.pass_fallbacks; }

  /** A draw in the query waited for its pipeline instead of being skipped. */
  void CountPipelineAwait() { ++stats_.pipeline_awaits; }

  /** Drops the active query, ending its open segment without a result, and the open queries. */
  template <typename Host>
  void Abandon(Host& host) {
    if (HasOpenSegment()) {
      host.EndSegment(open_segment_, false);
    }
    Finish();
    open_.clear();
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
    // Past the segment limit the count is unknown, and the END falls back.
    u32 host_index = kNoSegment;
    if (segment_count_ >= segment_limit_ || !host.OpenSegment(host_index)) {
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

  struct RunningReport {
    u32 address = 0;
    // Normalized samples of the interval that ended at this report.
    u32 delta = 0;
    u64 ticket = 0;
    bool is_end = false;
    bool resolved = true;
    // Written with the fallback instead of the sum.
    bool fallback = false;
    // No query was open after this report, so the sum restarts.
    bool rebase = false;
  };

  /** Writes the reports whose intervals and all earlier ones are known, in event order. */
  template <typename Host>
  void RetireReports(Host& host) {
    while (!reports_.empty() && reports_.front().resolved) {
      const RunningReport report = reports_.front();
      reports_.pop_front();
      counter_ += report.delta;
      if (report.fallback) {
        host.WriteReportFallback(report.address, report.is_end);
      } else {
        host.WriteReport(report.address, counter_, report.is_end);
      }
      if (report.rebase) {
        counter_ = 0;
      }
    }
  }

  /** Writes every queued report now; an unresolved interval makes the rest fall back. */
  template <typename Host>
  void FlushReports(Host& host) {
    RetireReports(host);
    for (const RunningReport& report : reports_) {
      ++stats_.fallbacks;
      host.WriteReportFallback(report.address, report.is_end);
    }
    reports_.clear();
    counter_ = 0;
  }

  std::deque<RunningReport> reports_;
  std::deque<u32> open_;
  u64 ticket_ = 0;
  u32 counter_ = 0;
  bool running_ = false;
  std::array<u32, kMaxPassSegments> segments_{};
  u32 segment_count_ = 0;
  u32 segment_limit_ = kMaxSegments;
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
