/**
 * @file        tests/unit/gpu/alu_precision_scope.h
 * @brief       Sets the process wide shader ALU precision for one test and restores it.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "gpu/xenos/pipeline/shader/alu_precision.h"
#include "gpu/xenos/pipeline/shader/shader.h"

namespace rex::test {

/** Sets the process wide shader ALU precision and restores the previous one on destruction. */
class ScopedAluPrecision {
 public:
  explicit ScopedAluPrecision(const rex::gpu::alu::Precision& precision)
      : previous_(rex::gpu::GetAluPrecision()) {
    rex::gpu::SetAluPrecision(precision);
  }
  ScopedAluPrecision(bool exact_scalar_estimates, bool round_toward_zero,
                     bool all_vertex_results = false)
      : ScopedAluPrecision(rex::gpu::alu::Precision{exact_scalar_estimates, round_toward_zero,
                                                    all_vertex_results}) {}
  ~ScopedAluPrecision() { rex::gpu::SetAluPrecision(previous_); }
  ScopedAluPrecision(const ScopedAluPrecision&) = delete;
  ScopedAluPrecision& operator=(const ScopedAluPrecision&) = delete;

 private:
  rex::gpu::alu::Precision previous_;
};

}  // namespace rex::test
