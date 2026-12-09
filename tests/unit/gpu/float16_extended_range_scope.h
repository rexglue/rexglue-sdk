/**
 * @file        tests/unit/gpu/float16_extended_range_scope.h
 * @brief       Scoped process wide float16_extended_range setting for translation tests.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "gpu/xenos/pipeline/shader/shader.h"

namespace rex::test {

/**
 * Sets the process wide float16 extended range settings and restores the previous values on
 * destruction.
 */
class ScopedFloat16ExtendedRange {
 public:
  explicit ScopedFloat16ExtendedRange(bool enabled, bool render_targets = false)
      : previous_(rex::gpu::IsFloat16ExtendedRange()) {
    // The render target getter also needs the main setting, so read it with the main one on.
    rex::gpu::SetFloat16ExtendedRange(true);
    previous_render_targets_ = rex::gpu::IsFloat16ExtendedRangeRenderTargets();
    rex::gpu::SetFloat16ExtendedRange(enabled);
    rex::gpu::SetFloat16ExtendedRangeRenderTargets(render_targets);
  }
  ~ScopedFloat16ExtendedRange() {
    rex::gpu::SetFloat16ExtendedRange(previous_);
    rex::gpu::SetFloat16ExtendedRangeRenderTargets(previous_render_targets_);
  }
  ScopedFloat16ExtendedRange(const ScopedFloat16ExtendedRange&) = delete;
  ScopedFloat16ExtendedRange& operator=(const ScopedFloat16ExtendedRange&) = delete;

 private:
  bool previous_;
  bool previous_render_targets_;
};

}  // namespace rex::test
