/**
 * @file        tests/unit/gpu/submission_history_test.cpp
 * @brief       The submission summaries logged when the host GPU device is lost.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/submission_history.h"

using rex::u64;
using rex::gpu::SubmissionHistory;

REX_TEST_CASE("The submission history keeps the last 16 submissions, oldest first", "[gpu]") {
  SubmissionHistory history;
  CHECK(history.Recent().empty());
  for (u64 i = 1; i <= 20; ++i) {
    history.Begin(i, i / 2);
    history.Current().draws = static_cast<rex::u32>(i * 10);
    history.End();
  }
  bool in_progress = true;
  const auto recent = history.Recent(&in_progress);
  CHECK_FALSE(in_progress);
  REQUIRE(recent.size() == SubmissionHistory::kSize);
  CHECK(recent.front().submission == 5);
  CHECK(recent.back().submission == 20);
  CHECK(recent.back().draws == 200);
}

REX_TEST_CASE("The submission history lists the submission being recorded last", "[gpu]") {
  SubmissionHistory history;
  history.Begin(1, 1);
  history.Current().resolves = 2;
  history.End();
  history.Begin(2, 1);
  history.Current().draws = 3;
  history.Current().last_vertex_shader = 0xABCD;
  // Ending twice stores the submission once.
  history.End();
  history.End();
  history.Begin(3, 2);
  history.Current().draws = 1;

  bool in_progress = false;
  const auto recent = history.Recent(&in_progress);
  CHECK(in_progress);
  REQUIRE(recent.size() == 3);
  CHECK(recent[0].resolves == 2);
  CHECK(recent[1].last_vertex_shader == 0xABCD);
  CHECK(recent[2].submission == 3);

  const auto lines = history.FormatLines();
  REQUIRE(lines.size() == 3);
  CHECK(lines[1] ==
        "submission 2 frame 1: draws 3 resolves 0 VS 000000000000ABCD PS 0000000000000000 render "
        "pass 0000000000000000");
  CHECK(lines[2].starts_with("submission 3 frame 2 (in progress): draws 1"));
}
