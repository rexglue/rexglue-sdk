#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>

#include <cstdio>
#include <iostream>

#include <rex/logging/logger.h>
#include <rex/platform/process.h>

#include "log_report.h"
#include "rex_test.h"

namespace {

constexpr const char* kConsoleVariable = "REX_LOG_CONSOLE";

class TestLoggerListener : public Catch::EventListenerBase {
 public:
  using Catch::EventListenerBase::EventListenerBase;

  void testRunStarting(const Catch::TestRunInfo&) override {
    rex::detail::SetMessageBoxForTest([](rex::MessageType, std::string_view) {});
    rex::Logger& logger = REX_LOGGER();
    if (!rex::platform::GetEnvironmentValue(kConsoleVariable)) {
      rex::platform::SetEnvironmentValue(kConsoleVariable, "0");
      if (auto set = logger.console.SetText(rex::SettingLayer::kEnvironment, "false"); !set) {
        std::fprintf(stderr, "log.console stays on, %s\n", set.error().message.c_str());
      }
    }
    report_.Attach();
  }

  void testCaseStarting(const Catch::TestCaseInfo&) override { report_.Clear(); }

  void testCaseEnded(const Catch::TestCaseStats& stats) override {
    report_.EndCase(!stats.totals.assertions.allOk(), std::cout, stats.testInfo->name);
  }

  void fatalErrorEncountered(Catch::StringRef) override {
    report_.TryPrint(std::cout, "the test case that stopped the run");
  }

 private:
  rex::test::LogReport report_;
};

const auto kListenerRegistrar =
    rex::test::RegisterListener<TestLoggerListener>("TestLoggerListener"_catch_sr);

}  // namespace
