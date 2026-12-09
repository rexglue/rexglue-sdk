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
 * host failure disables them for the session.
 *
 * The host, a backend adapter, provides:
 * - bool BeginSubmission(): opens a submission if none is open.
 * - bool OpenSegment(u32& host_index): begins a host query in the open submission.
 * - void EndSegment(u32 host_index, bool keep): ends it, and when keep is set copies its result.
 * - bool Resolve(std::span<const u32> host_indices, u64& host_samples): waits for the copies and
 *   sums them.
 * - void WriteZero(), WriteFake(), WriteResult(u64 host_samples): write the event's report.
 * - void OnDisabled(DisableReason reason).
 */
class ZpdQueryLifecycle {
 public:
  static constexpr u32 kMaxSegments = 64;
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
    u64 fallbacks = 0;
  };

  bool IsActive() const { return active_; }
  bool IsDisabled() const { return disable_reason_ != DisableReason::kNone; }
  bool IsLossy() const { return lossy_; }
  bool HasOpenSegment() const { return open_segment_ != kNoSegment; }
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
    const bool lossy = lossy_ || segment_count_ == 0;
    std::array<u32, kMaxSegments> segments = segments_;
    const u32 segment_count = segment_count_;
    Finish();
    if (lossy) {
      ++stats_.lossy_ends;
      WriteFallback(host, true);
      return;
    }
    u64 host_samples = 0;
    if (!host.Resolve(std::span<const u32>(segments.data(), segment_count), host_samples)) {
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

}  // namespace rex::gpu
