/**
 * @file        tests/unit/gpu/late_bound_pipeline_test.cpp
 * @brief       Tests of when a draw binds a pipeline still being created late.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/types.h>

#include "gpu/xenos/late_bound_pipeline.h"
#include "gpu/xenos/pipeline_priority.h"

using rex::u32;
using rex::u8;
using rex::gpu::IsPipelineLateBound;
using rex::gpu::LateBindDraw;
namespace pipeline_priority = rex::gpu::pipeline_priority;

namespace {

LateBindDraw AwaitedDraw() {
  LateBindDraw draw;
  draw.enabled = true;
  draw.has_creation_threads = true;
  draw.layout_known = true;
  draw.needs_pipeline = true;
  return draw;
}

}  // namespace

TEST_CASE("A draw that needs its pending pipeline binds it late", "[gpu][async]") {
  CHECK(IsPipelineLateBound(AwaitedDraw()));
}

TEST_CASE("A pending pipeline is not bound late without the setting or creation threads",
          "[gpu][async]") {
  LateBindDraw draw = AwaitedDraw();
  draw.enabled = false;
  CHECK_FALSE(IsPipelineLateBound(draw));
  draw = AwaitedDraw();
  draw.has_creation_threads = false;
  CHECK_FALSE(IsPipelineLateBound(draw));
}

TEST_CASE("A draw without its bindings never binds a pipeline late", "[gpu][async]") {
  LateBindDraw draw = AwaitedDraw();
  draw.translation_deferred = true;
  CHECK_FALSE(IsPipelineLateBound(draw));
  draw = AwaitedDraw();
  draw.layout_known = false;
  CHECK_FALSE(IsPipelineLateBound(draw));
  draw.bound_late_in_submission = true;
  CHECK_FALSE(IsPipelineLateBound(draw));
}

TEST_CASE("A skippable draw binds late only a pipeline the submission waits for anyway",
          "[gpu][async]") {
  LateBindDraw draw = AwaitedDraw();
  draw.needs_pipeline = false;
  CHECK_FALSE(IsPipelineLateBound(draw));
  draw.bound_late_in_submission = true;
  CHECK(IsPipelineLateBound(draw));
}

TEST_CASE("Awaited pipelines are created before every draw priority", "[gpu][async]") {
  for (u32 bound_rts = 0; bound_rts < 16; ++bound_rts) {
    for (u32 writes = 0; writes < 16; ++writes) {
      for (bool depth : {false, true}) {
        u8 priority = pipeline_priority::CalculatePipelinePriority(bound_rts, writes, depth);
        CHECK(priority < pipeline_priority::kPriorityAwaited);
      }
    }
  }
}
