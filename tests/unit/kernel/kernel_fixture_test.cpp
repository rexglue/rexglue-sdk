/**
 * @file        tests/unit/kernel/kernel_fixture_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <stdexcept>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("A guest thread body that throws reaches the test thread", "[kernel][fixture]") {
  KernelFixture fixture;
  CHECK_THROWS_AS(
      fixture.RunOnGuestThread([](Caller&) { throw std::runtime_error("body failed"); }),
      std::runtime_error);
}

REX_TEST_CASE("A guest thread body that returns does not throw", "[kernel][fixture]") {
  KernelFixture fixture;
  CHECK_NOTHROW(fixture.RunOnGuestThread([](Caller&) {}));
}
