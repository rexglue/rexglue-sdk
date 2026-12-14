/**
 * @file        tests/unit/gpu/draw_target_frames_test.cpp
 * @brief       Which draws wait for a pipeline still being created instead of being skipped.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <functional>

#include "gpu/xenos/draw_target_frames.h"

namespace {

using rex::u32;
using rex::gpu::GetPendingPipelineWait;
using rex::gpu::PendingPipelineWait;
using Frames = rex::gpu::DrawTargetFrames<u32, std::hash<u32>>;

}  // namespace

REX_TEST_CASE("A render target drawn for the first time is not recurring",
              "[gpu][draw_target_frames]") {
  Frames frames;
  CHECK(!frames.Track(1, 1));
  CHECK(!frames.Track(1, 1));
  CHECK(!frames.Track(2, 1));
}

REX_TEST_CASE("A render target drawn every frame is recurring from its second frame",
              "[gpu][draw_target_frames]") {
  Frames frames;
  CHECK(!frames.Track(1, 1));
  CHECK(frames.Track(1, 2));
  CHECK(frames.Track(1, 2));
  CHECK(frames.Track(1, 3));
}

REX_TEST_CASE("A render target is recurring with up to 4 frames between its draws",
              "[gpu][draw_target_frames]") {
  Frames frames;
  CHECK(!frames.Track(1, 10));
  CHECK(frames.Track(1, 14));
  CHECK(!frames.Track(1, 19));
  CHECK(!frames.Track(2, 10));
  CHECK(!frames.Track(2, 15));
}

REX_TEST_CASE("Render targets drawn long ago are pruned without changing recurrence",
              "[gpu][draw_target_frames]") {
  Frames frames;
  // One new render target a frame, as for a surface moved to a new EDRAM base each frame.
  for (u32 frame = 1; frame <= 1000; ++frame) {
    frames.Track(frame, frame);
  }
  CHECK(frames.GetSize() < Frames::kMinPruneSize + 1);
  CHECK(!frames.Track(1, 1001));
  CHECK(frames.Track(998, 1001));
  CHECK(frames.Track(997, 1001));
  CHECK(!frames.Track(996, 1001));
}

REX_TEST_CASE("A draw into a small or new render target waits for its pipeline",
              "[gpu][draw_target_frames]") {
  CHECK(GetPendingPipelineWait(true, true, 16) == PendingPipelineWait::kNone);
  CHECK(GetPendingPipelineWait(true, false, 16) == PendingPipelineWait::kNotDrawnRecently);
  CHECK(GetPendingPipelineWait(true, true, 3) == PendingPipelineWait::kNone);
  CHECK(GetPendingPipelineWait(true, true, 2) == PendingPipelineWait::kSmallTarget);
  CHECK(GetPendingPipelineWait(true, false, 1) == PendingPipelineWait::kSmallTarget);
}

REX_TEST_CASE("A draw without a render target may be skipped", "[gpu][draw_target_frames]") {
  CHECK(GetPendingPipelineWait(false, false, 0) == PendingPipelineWait::kNone);
  CHECK(GetPendingPipelineWait(false, true, 2) == PendingPipelineWait::kNone);
}
