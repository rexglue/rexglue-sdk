/**
 * @file        tests/unit/rexglue/presentation_sink_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <sstream>
#include <string>

#include "rexglue/ui/ui.h"

namespace {

std::string Show(bool sdk_warnings_only) {
  std::ostringstream out;
  rexglue::ui::PresentationSink sink(out, false, false, sdk_warnings_only);
  const auto now = std::chrono::system_clock::now();
  sink.Write({rex::log::Level::kInfo, "system", "sdk info line", now, 1, 1});
  sink.Write({rex::log::Level::kWarn, "system", "sdk warn line", now, 1, 2});
  sink.Write({rex::log::Level::kError, "system", "sdk error line", now, 1, 3});
  sink.Write({rex::log::Level::kInfo, "rexglue", "tool info line", now, 1, 4});
  sink.Write({rex::log::Level::kInfo, "codegen", "codegen info line", now, 1, 5});
  return out.str();
}

}  // namespace

REX_TEST_CASE("rexglue shows SDK lines only at warn and above when asked", "[rexglue][ui]") {
  const std::string filtered = Show(true);
  CHECK(filtered.find("sdk info line") == std::string::npos);
  CHECK(filtered.find("sdk warn line") != std::string::npos);
  CHECK(filtered.find("sdk error line") != std::string::npos);
  CHECK(filtered.find("tool info line") != std::string::npos);
  CHECK(filtered.find("codegen info line") != std::string::npos);
}

REX_TEST_CASE("rexglue shows every SDK line when not asked to filter", "[rexglue][ui]") {
  CHECK(Show(false).find("sdk info line") != std::string::npos);
}
