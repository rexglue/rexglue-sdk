#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>

#include <rex/logging/logger.h>

#include "rex_test.h"

namespace {

class TestLoggerListener : public Catch::EventListenerBase {
 public:
  using Catch::EventListenerBase::EventListenerBase;

  void testRunStarting(const Catch::TestRunInfo&) override { (void)REX_LOGGER(); }
};

const auto kListenerRegistrar =
    rex::test::RegisterListener<TestLoggerListener>("TestLoggerListener"_catch_sr);

}  // namespace
