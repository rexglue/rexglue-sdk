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

/** Sets the process wide float16 extended range and restores the previous value on destruction. */
class ScopedFloat16ExtendedRange {
 public:
  explicit ScopedFloat16ExtendedRange(bool enabled)
      : previous_(rex::gpu::IsFloat16ExtendedRange()) {
    rex::gpu::SetFloat16ExtendedRange(enabled);
  }
  ~ScopedFloat16ExtendedRange() { rex::gpu::SetFloat16ExtendedRange(previous_); }
  ScopedFloat16ExtendedRange(const ScopedFloat16ExtendedRange&) = delete;
  ScopedFloat16ExtendedRange& operator=(const ScopedFloat16ExtendedRange&) = delete;

 private:
  bool previous_;
};

}  // namespace rex::test
