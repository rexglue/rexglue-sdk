/**
 * @file        tests/unit/ppc/unbound_call_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstdlib>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "crash_child_runner.h"

REX_TEST_CASE("A call by name before Load reports the call", "[ppc]") {
  const auto result = rex::test::RunChild("unbound-call");
  CHECK(result.status != 0);
  CHECK(result.Has("called by name before Load"));
  CHECK(result.Has("82000234"));

  const auto read = [&](std::string_view label) -> u64 {
    const auto at = result.output.find(label);
    return at == std::string::npos
               ? 0
               : std::strtoull(result.output.c_str() + at + label.size(), nullptr, 16);
  };
  const u64 caller = read("caller 0x");
  const u64 host = read("host address 0x");
  REQUIRE(caller != 0);
  REQUIRE(host != 0);
  CHECK(host > caller);
  CHECK(host - caller < 256);
}

REX_TEST_CASE("A named address read before Load stops with its name", "[ppc]") {
  const auto result = rex::test::RunChild("unread-address");
  CHECK(result.status != 0);
  CHECK(result.Has("kUnreadCounter"));
  CHECK(result.Has("was read before Load"));
  CHECK_FALSE(result.Has("read 0"));
}
