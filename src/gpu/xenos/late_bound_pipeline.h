/**
 * @file        gpu/xenos/late_bound_pipeline.h
 * @brief       When a draw binds a pipeline still being created at submission execution.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

namespace rex::gpu {

struct LateBindDraw {
  /** gpu.vulkan.late_bind_awaited_pipelines. */
  bool enabled = false;
  bool has_creation_threads = false;
  /** Shaders left to a creation thread, so the draw set up no bindings. */
  bool translation_deferred = false;
  /** The pipeline layout is known for the draw's bindings. */
  bool layout_known = false;
  /** The draw cannot be skipped, so its pipeline would be created or awaited now. */
  bool needs_pipeline = false;
  /** The submission already binds this pipeline late, so it waits for it anyway. */
  bool bound_late_in_submission = false;
};

/** Whether the draw binds its pending pipeline late instead of creating or awaiting it now. */
constexpr bool IsPipelineLateBound(const LateBindDraw& draw) {
  return draw.enabled && draw.has_creation_threads && !draw.translation_deferred &&
         draw.layout_known && (draw.needs_pipeline || draw.bound_late_in_submission);
}

}  // namespace rex::gpu
