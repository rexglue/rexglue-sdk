/**
 * @file        gpu/xenos/viz_query.h
 * @brief       Visibility query (VIZ_QUERY) surveys and the draws predicated on them.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <limits>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

/** IDs of PA_SC_VIZ_QUERY_STATUS_0/1. */
inline constexpr u32 kVizQueryCount = 64;
inline constexpr u32 kNoVizPredicate = std::numeric_limits<u32>::max();

/** Layout of the visibility token, the first dword of PM4_DRAW_INDX. */
enum class VizTokenLayout : u8 {
  /** GPUCOMMAND_DRAW_INDEX (DMA indices): UseVizQuery is bit 8. */
  kIndexDma,
  /** GPUCOMMAND_DRAW_AUTO (auto indices): UseVizQuery is bit 6. */
  kAutoIndex,
};

struct VizDrawToken {
  u32 id = 0;
  /** Whether the draw is skipped when the ID is not visible. */
  bool conditional = false;
};

constexpr VizDrawToken DecodeVizDrawToken(u32 token, VizTokenLayout layout) {
  VizDrawToken decoded;
  decoded.id = token & (kVizQueryCount - 1);
  decoded.conditional = ((token >> (layout == VizTokenLayout::kAutoIndex ? 6 : 8)) & 1) != 0;
  return decoded;
}

constexpr VizTokenLayout GetVizTokenLayout(xenos::SourceSelect source_select) {
  return source_select == xenos::SourceSelect::kAutoIndex ? VizTokenLayout::kAutoIndex
                                                          : VizTokenLayout::kIndexDma;
}

/** Marks an ID visible in PA_SC_VIZ_QUERY_STATUS_0 (IDs 0 to 31) or _1 (32 to 63). */
inline void SetVizQueryStatusBit(u32& status_0, u32& status_1, u32 id) {
  id &= kVizQueryCount - 1;
  if (id < 32) {
    status_0 |= u32(1) << id;
  } else {
    status_1 |= u32(1) << (id - 32);
  }
}

/**
 * Register values for a draw only a survey sees (PA_SC_VIZ_QUERY.kill_pix_post_hi_z): depth-only,
 * so no pixel shader and no color, and no depth or stencil writes. Only the coverage passing the
 * depth and stencil tests counts. Other EDRAM modes are left alone.
 */
struct VizSurveyOnlyRegisters {
  u32 rb_modecontrol;
  u32 rb_depthcontrol;
};

inline VizSurveyOnlyRegisters MakeVizSurveyOnlyRegisters(xenos::reg::RB_MODECONTROL modecontrol,
                                                         xenos::reg::RB_DEPTHCONTROL depthcontrol) {
  if (modecontrol.edram_mode == xenos::EDRAMMode::kColorDepth) {
    modecontrol.edram_mode = xenos::EDRAMMode::kDepthOnly;
  }
  depthcontrol.z_write_enable = 0;
  depthcontrol.stencilfail = xenos::StencilOp::kKeep;
  depthcontrol.stencilzpass = xenos::StencilOp::kKeep;
  depthcontrol.stencilzfail = xenos::StencilOp::kKeep;
  depthcontrol.stencilfail_bf = xenos::StencilOp::kKeep;
  depthcontrol.stencilzpass_bf = xenos::StencilOp::kKeep;
  depthcontrol.stencilzfail_bf = xenos::StencilOp::kKeep;
  return {modecontrol.value, depthcontrol.value};
}

/**
 * Tracks visibility surveys and which IDs a host predicate may stand in for.
 *
 * Between a VIZ_QUERY begin and end, draws with PA_SC_VIZ_QUERY enabled for the ID survey it, and
 * the ID is visible when any of their samples passes. A later draw whose token sets UseVizQuery
 * for the ID is skipped when the ID is not visible. A survey here is one host occlusion query; at
 * the end its result is copied to the ID's predicate slot, which the host predicates draws with.
 * An ID is armed only after a survey whose host query saw every surveyed draw. Anything not
 * measured exactly stays visible: a survey that could not open, was interrupted (submission end,
 * an occlusion query of the ZPD reports) or skipped a draw, a mismatched end, or a draw that
 * updates an ID other than the one being surveyed.
 *
 * The host, a backend adapter, provides:
 * - bool OpenSurvey(u32 id): begins the survey's host query.
 * - bool CloseSurvey(u32 id, bool keep): ends it, and when keep is set copies its result to the
 *   ID's predicate slot; returns whether it copied.
 */
class VizQueryTracker {
 public:
  enum class DrawRole : u8 {
    /** Not part of the active survey, drawn as usual. */
    kNone,
    /** Part of the active survey, drawn as usual. */
    kSurveyed,
    /** Part of the active survey, drawn with MakeVizSurveyOnlyRegisters. */
    kSurveyOnly,
    /** Killed and not measured, skipped. */
    kSkip,
  };

  struct Stats {
    u64 surveys = 0;
    u64 armed = 0;
    u64 lost = 0;
    u64 predicated_draws = 0;
    u64 unpredicated_draws = 0;
  };

  void Reset() {
    active_ = false;
    measuring_ = false;
    exact_ = false;
    active_id_ = 0;
    armed_.fill(false);
  }

  bool IsSurveyActive() const { return active_; }
  /** Whether the active survey's host query is open. */
  bool IsMeasuring() const { return measuring_; }
  u32 GetActiveId() const { return active_id_; }
  bool IsArmed(u32 id) const { return armed_[id & (kVizQueryCount - 1)]; }
  const Stats& GetStats() const { return stats_; }

  /** VIZ_QUERY begin. host_available is false when no host query may open now. */
  template <typename Host>
  void OnBegin(Host& host, u32 id, bool host_available) {
    id &= kVizQueryCount - 1;
    if (active_) {
      // Begin without end: the earlier survey is dropped.
      CloseHostQuery(host, false);
      ++stats_.lost;
    }
    active_ = true;
    active_id_ = id;
    armed_[id] = false;
    ++stats_.surveys;
    measuring_ = host_available && host.OpenSurvey(id);
    exact_ = measuring_;
  }

  /** VIZ_QUERY end. */
  template <typename Host>
  void OnEnd(Host& host, u32 id) {
    id &= kVizQueryCount - 1;
    if (!active_) {
      armed_[id] = false;
      return;
    }
    const bool keep = id == active_id_ && measuring_ && exact_;
    const bool copied = CloseHostQuery(host, keep);
    armed_[active_id_] = false;
    armed_[id] = keep && copied;
    if (armed_[id]) {
      ++stats_.armed;
    } else {
      ++stats_.lost;
    }
    active_ = false;
    exact_ = false;
  }

  /** Ends the active survey's host query; the survey then stays visible. */
  template <typename Host>
  void Interrupt(Host& host) {
    CloseHostQuery(host, false);
    exact_ = false;
  }

  /** Classifies a draw by PA_SC_VIZ_QUERY. */
  DrawRole ClassifyDraw(bool viz_enable, u32 viz_id, bool kill_pix_post_hi_z) {
    if (!viz_enable) {
      return DrawRole::kNone;
    }
    viz_id &= kVizQueryCount - 1;
    if (!active_ || viz_id != active_id_) {
      // Updates an ID no survey here measures.
      armed_[viz_id] = false;
      return kill_pix_post_hi_z ? DrawRole::kSkip : DrawRole::kNone;
    }
    if (!kill_pix_post_hi_z) {
      return DrawRole::kSurveyed;
    }
    return measuring_ ? DrawRole::kSurveyOnly : DrawRole::kSkip;
  }

  /** After a kSurveyed or kSurveyOnly draw: whether the host recorded it in the host query. */
  void OnSurveyDraw(bool recorded) {
    if (!recorded) {
      exact_ = false;
    }
  }

  /**
   * A draw the host dropped before classifying it (malformed or unsupported). It still updates the
   * ID of PA_SC_VIZ_QUERY, so that ID can no longer be measured exactly.
   */
  void OnDroppedDraw(bool viz_enable, u32 viz_id) {
    if (!viz_enable) {
      return;
    }
    viz_id &= kVizQueryCount - 1;
    if (active_ && viz_id == active_id_) {
      exact_ = false;
    } else {
      armed_[viz_id] = false;
    }
  }

  /** The predicate slot for a draw, or kNoVizPredicate to draw it unconditionally. */
  u32 PredicateFor(u32 token, VizTokenLayout layout) {
    const VizDrawToken decoded = DecodeVizDrawToken(token, layout);
    if (!decoded.conditional) {
      return kNoVizPredicate;
    }
    if (!armed_[decoded.id]) {
      ++stats_.unpredicated_draws;
      return kNoVizPredicate;
    }
    ++stats_.predicated_draws;
    return decoded.id;
  }

 private:
  template <typename Host>
  bool CloseHostQuery(Host& host, bool keep) {
    if (!measuring_) {
      return false;
    }
    measuring_ = false;
    return host.CloseSurvey(active_id_, keep);
  }

  std::array<bool, kVizQueryCount> armed_{};
  Stats stats_;
  u32 active_id_ = 0;
  bool active_ = false;
  bool measuring_ = false;
  bool exact_ = false;
};

}  // namespace rex::gpu
