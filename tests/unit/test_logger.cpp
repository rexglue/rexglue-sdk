#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>

#include <cstdio>
#include <iostream>

#include <rex/logging/logger.h>
#include <rex/platform/process.h>

#include "log_report.h"
#include "rex_test.h"

#if defined(_WIN32)
#include <crtdbg.h>

namespace {

/** Prints debug CRT asserts and errors on stderr, where a dialog would stop the run. */
void SendCRTReportsToStderr() {
  (void)_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  (void)_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
  (void)_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
  (void)_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
}

}  // namespace
#else
namespace {

void SendCRTReportsToStderr() {}

}  // namespace
#endif

namespace {

constexpr const char* kConsoleVariable = "REX_LOG_CONSOLE";

class TestLoggerListener : public Catch::EventListenerBase {
 public:
  using Catch::EventListenerBase::EventListenerBase;

  void testRunStarting(const Catch::TestRunInfo&) override {
    SendCRTReportsToStderr();
    rex::detail::SetMessageBoxForTest([](rex::MessageBoxType, std::string_view) {});
    if (!rex::platform::GetEnvironmentValue(kConsoleVariable)) {
      rex::platform::SetEnvironmentValue(kConsoleVariable, "0");
      variable_set_ = true;
    }
    TurnConsoleOff();
    report_.Attach();
  }

  void testCaseStarting(const Catch::TestCaseInfo&) override {
    InstallCrashReports();
    TurnConsoleOff();
    report_.Clear();
  }

  void testCaseEnded(const Catch::TestCaseStats& stats) override {
    report_.EndCase(!stats.totals.assertions.allOk(), std::cout, stats.testInfo->name);
  }

  void fatalErrorEncountered(Catch::StringRef) override {
    report_.TryPrint(std::cout, "the test case that stopped the run");
  }

 private:
  /** Reports the faulting thread. Catch2 passes a fatal signal on to the handler it replaced. */
  static void InstallCrashReports() {
    if (auto installed = rex::platform::InstallCrashReporter({}); !installed) {
      std::fprintf(stderr, "no crash reports, %s\n", installed.error().message.c_str());
    }
  }

  void TurnConsoleOff() const {
    if (!variable_set_) {
      return;
    }
    if (auto set = REX_LOGGER().console.SetText(rex::SettingLayer::kEnvironment, "false"); !set) {
      std::fprintf(stderr, "log.console stays on, %s\n", set.error().message.c_str());
    }
  }

  bool variable_set_ = false;
  rex::test::LogReport report_;
};

const auto kListenerRegistrar =
    rex::test::RegisterListener<TestLoggerListener>("TestLoggerListener"_catch_sr);

}  // namespace
