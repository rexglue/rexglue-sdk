/**
 * @file        tests/unit/kernel/exit_title_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>
#include "kernel/title_state.h"
#include "kernel/title_fixture.h"

REX_TEST_CASE("ReportTitleExit calls the callback once with the first reason",
              "[kernel][title_exit]") {
  rex::kernel::TitleRuntime runtime;
  std::vector<rex::kernel::TitleExitReason> seen;
  auto exit_guard =
      runtime.OnTitleExit([&](rex::kernel::TitleExitReason reason) { seen.push_back(reason); });
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kHardExit);
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kNormalExit);
  REQUIRE(seen ==
          std::vector<rex::kernel::TitleExitReason>{rex::kernel::TitleExitReason::kHardExit});
}

REX_TEST_CASE("dropping the guard unsubscribes the title exit callback", "[kernel][title_exit]") {
  rex::kernel::TitleRuntime runtime;
  int calls = 0;
  {
    auto exit_guard = runtime.OnTitleExit([&](rex::kernel::TitleExitReason) { ++calls; });
  }
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kHardExit);
  CHECK(calls == 0);
}

REX_TEST_CASE("an old guard does not clear a newer title exit callback", "[kernel][title_exit]") {
  rex::kernel::TitleRuntime runtime;
  int first_calls = 0;
  int second_calls = 0;
  auto first = runtime.OnTitleExit([&](rex::kernel::TitleExitReason) { ++first_calls; });
  auto second = runtime.OnTitleExit([&](rex::kernel::TitleExitReason) { ++second_calls; });
  first.Reset();
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kHardExit);
  CHECK(first_calls == 0);
  CHECK(second_calls == 1);
}

REX_TEST_CASE("IsTitleLaunched follows the launch and exit reports", "[kernel][title_exit]") {
  rex::kernel::TitleRuntime runtime;
  CHECK_FALSE(StateOf(runtime).IsTitleLaunched());
  StateOf(runtime).ReportTitleLaunched();
  CHECK(StateOf(runtime).IsTitleLaunched());
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kNormalExit);
  CHECK_FALSE(StateOf(runtime).IsTitleLaunched());
}

REX_TEST_CASE("IsTitleLaunched is false inside the exit callback", "[kernel][title_exit]") {
  rex::kernel::TitleRuntime runtime;
  bool seen_launched = true;
  auto exit_guard = runtime.OnTitleExit(
      [&](rex::kernel::TitleExitReason) { seen_launched = StateOf(runtime).IsTitleLaunched(); });
  StateOf(runtime).ReportTitleLaunched();
  StateOf(runtime).ReportTitleExit(rex::kernel::TitleExitReason::kHardExit);
  CHECK_FALSE(seen_launched);
}

REX_TEST_CASE("Unload clears IsTitleLaunched", "[kernel][title_exit]") {
  rex::test::LoadedTitle loaded;
  rex::kernel::TitleRuntime& runtime = loaded.runtime;
  StateOf(runtime).ReportTitleLaunched();
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK_FALSE(StateOf(runtime).IsTitleLaunched());
}

REX_TEST_CASE("Unload calls the stopped callback once with the title loaded and memory mapped",
              "[kernel]") {
  rex::test::LoadedTitle loaded;
  rex::kernel::TitleRuntime& runtime = loaded.runtime;
  auto address =
      runtime.GetGuestMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address.has_value());
  REQUIRE(runtime.GetGuestMemory().Store<be_u32>(*address, be_u32(0x12345678)).has_value());
  int calls = 0;
  bool was_loaded = false;
  rex::u32 value = 0;
  auto stopped_guard = runtime.OnTitleStopped([&] {
    ++calls;
    was_loaded = runtime.IsLoaded();
    auto read = runtime.GetGuestMemory().Load<be_u32>(*address);
    value = read ? static_cast<rex::u32>(*read) : 0;
  });
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(calls == 1);
  CHECK(was_loaded);
  CHECK(value == 0x12345678);
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(calls == 1);
}

REX_TEST_CASE("dropping the guard unsubscribes the stopped callback", "[kernel]") {
  rex::test::LoadedTitle loaded;
  int calls = 0;
  {
    auto stopped_guard = loaded.runtime.OnTitleStopped([&] { ++calls; });
  }
  loaded.runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(calls == 0);
}

REX_TEST_CASE("an old guard does not clear a newer stopped callback", "[kernel]") {
  rex::test::LoadedTitle loaded;
  int first_calls = 0;
  int second_calls = 0;
  auto first = loaded.runtime.OnTitleStopped([&] { ++first_calls; });
  auto second = loaded.runtime.OnTitleStopped([&] { ++second_calls; });
  first.Reset();
  loaded.runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(first_calls == 0);
  CHECK(second_calls == 1);
}

REX_TEST_CASE("GetTitleExitReasonName names every reason and unknown outside the enum",
              "[kernel][title_exit]") {
  using rex::kernel::GetTitleExitReasonName;
  using rex::kernel::TitleExitReason;
  CHECK(GetTitleExitReasonName(TitleExitReason::kNormalExit) == "normal_exit");
  CHECK(GetTitleExitReasonName(TitleExitReason::kHardExit) == "hard_exit");
  CHECK(GetTitleExitReasonName(TitleExitReason::kTitleDataError) == "title_data_error");
  CHECK(GetTitleExitReasonName(TitleExitReason::kBugCheck) == "bug_check");
  CHECK(GetTitleExitReasonName(static_cast<TitleExitReason>(200)) == "unknown");
}

REX_TEST_CASE("GetTitleUnloadReasonName names every reason and unknown outside the enum",
              "[kernel][title_exit]") {
  using rex::kernel::GetTitleUnloadReasonName;
  using rex::kernel::TitleUnloadReason;
  CHECK(GetTitleUnloadReasonName(TitleUnloadReason::kTitleExit) == "title_exit");
  CHECK(GetTitleUnloadReasonName(TitleUnloadReason::kRestart) == "restart");
  CHECK(GetTitleUnloadReasonName(TitleUnloadReason::kReload) == "reload");
  CHECK(GetTitleUnloadReasonName(TitleUnloadReason::kAppStop) == "app_stop");
  CHECK(GetTitleUnloadReasonName(TitleUnloadReason::kLaunchFailed) == "launch_failed");
  CHECK(GetTitleUnloadReasonName(static_cast<TitleUnloadReason>(200)) == "unknown");
}
