/**
 * @file        tests/unit/gpu/early_submission_test.cpp
 * @brief       When a submission being recorded ends early.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/early_submission.h"

namespace es = rex::gpu::early_submission;

REX_TEST_CASE("An early submission is checked every 16 draws from the minimum",
              "[gpu][early_submission]") {
  CHECK(!es::IsCheckDue(112, 128));
  CHECK(es::IsCheckDue(128, 128));
  CHECK(!es::IsCheckDue(129, 128));
  CHECK(es::IsCheckDue(144, 128));
}

REX_TEST_CASE("A minimum of 0 draws never ends a submission early", "[gpu][early_submission]") {
  CHECK(!es::IsCheckDue(0, 0));
  CHECK(!es::IsCheckDue(128, 0));
}

REX_TEST_CASE("A submission ends early only with at most one earlier one queued",
              "[gpu][early_submission]") {
  // Submission 10 is being recorded.
  CHECK(es::IsGpuAboutToIdle(9, 10));
  CHECK(es::IsGpuAboutToIdle(8, 10));
  CHECK(!es::IsGpuAboutToIdle(7, 10));
}
