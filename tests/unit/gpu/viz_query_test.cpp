/**
 * @file        tests/unit/gpu/viz_query_test.cpp
 * @brief       Visibility query token decoding, surveys and draw predicates.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include "gpu/xenos/viz_query.h"

namespace {

using rex::u32;
using rex::gpu::DecodeVizDrawToken;
using rex::gpu::GetVizTokenLayout;
using rex::gpu::kNoVizPredicate;
using rex::gpu::MakeVizSurveyOnlyRegisters;
using rex::gpu::SetVizQueryStatusBit;
using rex::gpu::VizQueryTracker;
using rex::gpu::VizTokenLayout;
using DrawRole = VizQueryTracker::DrawRole;

/** Tokens as Direct3D builds them: UseVizQuery at bit 8 for DMA indices, bit 6 for auto. */
constexpr u32 DmaToken(u32 id) {
  return id | (1u << 8);
}
constexpr u32 AutoToken(u32 id) {
  return id | (1u << 6);
}

/** A backend with one host query; a survey's copy stores whether it saw any samples. */
struct FakeHost {
  bool fail_open = false;
  bool fail_copy = false;
  bool open = false;
  u32 open_id = 0;
  u32 samples = 0;
  // Predicate slots, as the GPU would read them.
  std::vector<int> slots = std::vector<int>(rex::gpu::kVizQueryCount, -1);
  int opens = 0;
  int closes = 0;
  bool misuse = false;

  bool OpenSurvey(u32 id) {
    if (open) {
      misuse = true;
    }
    if (fail_open) {
      return false;
    }
    ++opens;
    open = true;
    open_id = id;
    samples = 0;
    return true;
  }

  bool CloseSurvey(u32 id, bool keep) {
    if (!open || id != open_id) {
      misuse = true;
    }
    ++closes;
    open = false;
    if (!keep || fail_copy) {
      return false;
    }
    slots[id] = samples != 0;
    return true;
  }

  /** A recorded draw adding samples to the open host query. */
  void Draw(u32 passed) {
    if (open) {
      samples += passed;
    }
  }
};

/** Runs a draw through the tracker as the command processor does. */
DrawRole Draw(VizQueryTracker& tracker, FakeHost& host, bool enable, u32 id, bool kill, u32 passed,
              bool recorded = true) {
  const DrawRole role = tracker.ClassifyDraw(enable, id, kill);
  if (role == DrawRole::kSkip) {
    return role;
  }
  if (recorded) {
    host.Draw(passed);
  }
  if (role == DrawRole::kSurveyed || role == DrawRole::kSurveyOnly) {
    tracker.OnSurveyDraw(recorded);
  }
  return role;
}

}  // namespace

REX_TEST_CASE("Visibility tokens use bit 8 with DMA indices and bit 6 with auto indices",
              "[gpu][viz]") {
  // XDK d3d9gpu.h: GPUCOMMAND_DRAW_INDEX has 2 reserved bits before UseVizQuery,
  // GPUCOMMAND_DRAW_AUTO none.
  CHECK(DecodeVizDrawToken(DmaToken(5), VizTokenLayout::kIndexDma).conditional);
  CHECK(DecodeVizDrawToken(DmaToken(5), VizTokenLayout::kIndexDma).id == 5);
  CHECK_FALSE(DecodeVizDrawToken(AutoToken(5), VizTokenLayout::kIndexDma).conditional);
  CHECK(DecodeVizDrawToken(AutoToken(63), VizTokenLayout::kAutoIndex).conditional);
  CHECK(DecodeVizDrawToken(AutoToken(63), VizTokenLayout::kAutoIndex).id == 63);
  CHECK_FALSE(DecodeVizDrawToken(DmaToken(5), VizTokenLayout::kAutoIndex).conditional);
  CHECK_FALSE(DecodeVizDrawToken(0, VizTokenLayout::kIndexDma).conditional);
  CHECK_FALSE(DecodeVizDrawToken(0x3F, VizTokenLayout::kAutoIndex).conditional);

  CHECK(GetVizTokenLayout(rex::xenos::SourceSelect::kAutoIndex) == VizTokenLayout::kAutoIndex);
  CHECK(GetVizTokenLayout(rex::xenos::SourceSelect::kDMA) == VizTokenLayout::kIndexDma);
  CHECK(GetVizTokenLayout(rex::xenos::SourceSelect::kImmediate) == VizTokenLayout::kIndexDma);
}

REX_TEST_CASE("Visibility status bits split IDs across the two status registers", "[gpu][viz]") {
  u32 status_0 = 0, status_1 = 0;
  SetVizQueryStatusBit(status_0, status_1, 0);
  SetVizQueryStatusBit(status_0, status_1, 31);
  SetVizQueryStatusBit(status_0, status_1, 32);
  SetVizQueryStatusBit(status_0, status_1, 63);
  CHECK(status_0 == 0x80000001u);
  CHECK(status_1 == 0x80000001u);
}

REX_TEST_CASE("A survey-only draw keeps its tests and drops its writes", "[gpu][viz]") {
  rex::xenos::reg::RB_MODECONTROL modecontrol;
  modecontrol.value = 0;
  modecontrol.edram_mode = rex::xenos::EDRAMMode::kColorDepth;
  rex::xenos::reg::RB_DEPTHCONTROL depthcontrol;
  depthcontrol.value = 0;
  depthcontrol.stencil_enable = 1;
  depthcontrol.z_enable = 1;
  depthcontrol.z_write_enable = 1;
  depthcontrol.zfunc = rex::xenos::CompareFunction::kLessEqual;
  depthcontrol.backface_enable = 1;
  depthcontrol.stencilfunc = rex::xenos::CompareFunction::kEqual;
  depthcontrol.stencilfail = rex::xenos::StencilOp::kReplace;
  depthcontrol.stencilzpass = rex::xenos::StencilOp::kIncrementWrap;
  depthcontrol.stencilzfail = rex::xenos::StencilOp::kZero;
  depthcontrol.stencilfunc_bf = rex::xenos::CompareFunction::kNotEqual;
  depthcontrol.stencilfail_bf = rex::xenos::StencilOp::kInvert;
  depthcontrol.stencilzpass_bf = rex::xenos::StencilOp::kDecrementClamp;
  depthcontrol.stencilzfail_bf = rex::xenos::StencilOp::kIncrementClamp;

  const auto registers = MakeVizSurveyOnlyRegisters(modecontrol, depthcontrol);
  rex::xenos::reg::RB_MODECONTROL out_mode;
  out_mode.value = registers.rb_modecontrol;
  rex::xenos::reg::RB_DEPTHCONTROL out_depth;
  out_depth.value = registers.rb_depthcontrol;
  CHECK(out_mode.edram_mode == rex::xenos::EDRAMMode::kDepthOnly);
  CHECK(out_depth.z_write_enable == 0);
  CHECK(out_depth.z_enable == 1);
  CHECK(out_depth.zfunc == rex::xenos::CompareFunction::kLessEqual);
  CHECK(out_depth.stencil_enable == 1);
  CHECK(out_depth.backface_enable == 1);
  CHECK(out_depth.stencilfunc == rex::xenos::CompareFunction::kEqual);
  CHECK(out_depth.stencilfunc_bf == rex::xenos::CompareFunction::kNotEqual);
  CHECK(out_depth.stencilfail == rex::xenos::StencilOp::kKeep);
  CHECK(out_depth.stencilzpass == rex::xenos::StencilOp::kKeep);
  CHECK(out_depth.stencilzfail == rex::xenos::StencilOp::kKeep);
  CHECK(out_depth.stencilfail_bf == rex::xenos::StencilOp::kKeep);
  CHECK(out_depth.stencilzpass_bf == rex::xenos::StencilOp::kKeep);
  CHECK(out_depth.stencilzfail_bf == rex::xenos::StencilOp::kKeep);

  // A copy draw stays a copy.
  modecontrol.edram_mode = rex::xenos::EDRAMMode::kCopy;
  out_mode.value = MakeVizSurveyOnlyRegisters(modecontrol, depthcontrol).rb_modecontrol;
  CHECK(out_mode.edram_mode == rex::xenos::EDRAMMode::kCopy);
}

REX_TEST_CASE("A measured survey arms its ID for later conditional draws", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;

  SECTION("occluded") {
    tracker.OnBegin(host, 7, true);
    CHECK(Draw(tracker, host, true, 7, true, 0) == DrawRole::kSurveyOnly);
    tracker.OnEnd(host, 7);
    CHECK(tracker.IsArmed(7));
    CHECK(host.slots[7] == 0);
  }
  SECTION("visible") {
    tracker.OnBegin(host, 7, true);
    CHECK(Draw(tracker, host, true, 7, false, 12) == DrawRole::kSurveyed);
    tracker.OnEnd(host, 7);
    CHECK(tracker.IsArmed(7));
    CHECK(host.slots[7] == 1);
  }

  CHECK(tracker.PredicateFor(DmaToken(7), VizTokenLayout::kIndexDma) == 7);
  CHECK(tracker.PredicateFor(AutoToken(7), VizTokenLayout::kAutoIndex) == 7);
  // Unconditional draws, and draws on IDs never surveyed, are never predicated.
  CHECK(tracker.PredicateFor(7, VizTokenLayout::kIndexDma) == kNoVizPredicate);
  CHECK(tracker.PredicateFor(DmaToken(8), VizTokenLayout::kIndexDma) == kNoVizPredicate);
  CHECK(tracker.GetStats().predicated_draws == 2);
  CHECK(tracker.GetStats().unpredicated_draws == 1);
  CHECK(tracker.GetStats().armed == 1);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A survey not measured exactly leaves its ID visible", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;

  SECTION("no host query may open") {
    tracker.OnBegin(host, 3, false);
    CHECK(host.opens == 0);
    // A killed draw is not measured, so it is skipped as before.
    CHECK(Draw(tracker, host, true, 3, true, 0) == DrawRole::kSkip);
    tracker.OnEnd(host, 3);
  }
  SECTION("the host query fails to open") {
    host.fail_open = true;
    tracker.OnBegin(host, 3, true);
    CHECK_FALSE(tracker.IsMeasuring());
    tracker.OnEnd(host, 3);
  }
  SECTION("interrupted by a submission end or a ZPD host query") {
    tracker.OnBegin(host, 3, true);
    Draw(tracker, host, true, 3, true, 0);
    tracker.Interrupt(host);
    CHECK_FALSE(host.open);
    CHECK(Draw(tracker, host, true, 3, true, 0) == DrawRole::kSkip);
    tracker.OnEnd(host, 3);
    CHECK(host.closes == 1);
  }
  SECTION("a surveyed draw the host did not record") {
    tracker.OnBegin(host, 3, true);
    Draw(tracker, host, true, 3, true, 0, false);
    tracker.OnEnd(host, 3);
    CHECK(host.closes == 1);
  }
  SECTION("the copy fails") {
    host.fail_copy = true;
    tracker.OnBegin(host, 3, true);
    tracker.OnEnd(host, 3);
  }
  SECTION("the end names another ID") {
    tracker.OnBegin(host, 3, true);
    tracker.OnEnd(host, 4);
    CHECK_FALSE(tracker.IsArmed(4));
  }

  CHECK_FALSE(tracker.IsArmed(3));
  CHECK(host.slots[3] == -1);
  CHECK(tracker.PredicateFor(DmaToken(3), VizTokenLayout::kIndexDma) == kNoVizPredicate);
  CHECK(tracker.GetStats().lost == 1);
  CHECK_FALSE(tracker.IsSurveyActive());
  CHECK_FALSE(host.open);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A new survey of an ID disarms it until it ends", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;
  tracker.OnBegin(host, 9, true);
  tracker.OnEnd(host, 9);
  REQUIRE(tracker.IsArmed(9));

  tracker.OnBegin(host, 9, true);
  CHECK_FALSE(tracker.IsArmed(9));
  // A conditional draw inside the survey of its own ID is not predicated.
  CHECK(tracker.PredicateFor(DmaToken(9), VizTokenLayout::kIndexDma) == kNoVizPredicate);
  Draw(tracker, host, true, 9, false, 1);
  tracker.OnEnd(host, 9);
  CHECK(tracker.IsArmed(9));
  CHECK(host.slots[9] == 1);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("Draws that update another ID disarm it", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;
  tracker.OnBegin(host, 1, true);
  tracker.OnEnd(host, 1);
  tracker.OnBegin(host, 2, true);
  tracker.OnEnd(host, 2);
  REQUIRE(tracker.IsArmed(1));
  REQUIRE(tracker.IsArmed(2));

  // Outside a survey, a killed draw is skipped and a drawn one is plain, but both touch the ID.
  CHECK(Draw(tracker, host, true, 1, true, 0) == DrawRole::kSkip);
  CHECK_FALSE(tracker.IsArmed(1));
  tracker.OnBegin(host, 5, true);
  CHECK(Draw(tracker, host, true, 2, false, 4) == DrawRole::kNone);
  CHECK_FALSE(tracker.IsArmed(2));
  // Draws without viz_query_ena count in the open host query, which only makes it visible.
  CHECK(Draw(tracker, host, false, 5, true, 6) == DrawRole::kNone);
  tracker.OnEnd(host, 5);
  CHECK(tracker.IsArmed(5));
  CHECK(host.slots[5] == 1);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A begin without an end drops the earlier survey", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;
  tracker.OnBegin(host, 10, true);
  tracker.OnBegin(host, 11, true);
  CHECK(host.opens == 2);
  CHECK(host.closes == 1);
  CHECK(host.slots[10] == -1);
  CHECK(tracker.GetActiveId() == 11);
  // An end for the dropped ID does not end the new survey's measurement as a match.
  tracker.OnEnd(host, 11);
  CHECK(tracker.IsArmed(11));
  CHECK_FALSE(tracker.IsArmed(10));
  CHECK(tracker.GetStats().surveys == 2);
  CHECK(tracker.GetStats().lost == 1);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A draw the host drops leaves its ID visible", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;
  tracker.OnBegin(host, 2, true);
  tracker.OnEnd(host, 2);
  REQUIRE(tracker.IsArmed(2));

  // A dropped survey draw adds nothing to the host query, so the survey is not exact.
  tracker.OnBegin(host, 5, true);
  tracker.OnDroppedDraw(true, 5);
  CHECK(tracker.IsMeasuring());
  // A dropped draw that updates another ID disarms it; one without viz_query_ena changes nothing.
  tracker.OnDroppedDraw(true, 2);
  tracker.OnDroppedDraw(false, 7);
  tracker.OnEnd(host, 5);
  CHECK_FALSE(tracker.IsArmed(5));
  CHECK_FALSE(tracker.IsArmed(2));
  CHECK(host.slots[5] == -1);
  CHECK(tracker.PredicateFor(DmaToken(5), VizTokenLayout::kIndexDma) == kNoVizPredicate);

  tracker.OnBegin(host, 7, true);
  tracker.OnDroppedDraw(false, 7);
  tracker.OnEnd(host, 7);
  CHECK(tracker.IsArmed(7));
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("Resetting the tracker disarms every ID", "[gpu][viz]") {
  VizQueryTracker tracker;
  FakeHost host;
  for (u32 id = 0; id < rex::gpu::kVizQueryCount; ++id) {
    tracker.OnBegin(host, id, true);
    tracker.OnEnd(host, id);
  }
  for (u32 id = 0; id < rex::gpu::kVizQueryCount; ++id) {
    REQUIRE(tracker.IsArmed(id));
  }
  tracker.OnBegin(host, 4, true);
  tracker.Interrupt(host);
  tracker.Reset();
  CHECK_FALSE(tracker.IsSurveyActive());
  CHECK_FALSE(tracker.IsMeasuring());
  for (u32 id = 0; id < rex::gpu::kVizQueryCount; ++id) {
    CHECK_FALSE(tracker.IsArmed(id));
  }
  // An end after the reset has no survey to end.
  tracker.OnEnd(host, 4);
  CHECK_FALSE(tracker.IsArmed(4));
  CHECK_FALSE(host.misuse);
}
