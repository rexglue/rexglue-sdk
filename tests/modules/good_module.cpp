/**
 * @file        tests/modules/good_module.cpp
 * @brief       Module with no dynamic initializer that serves ITestService
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "test_service.h"

namespace {

constexpr rex::ModuleName kGoodModule{"rexmodule-test-good"};

using rex::test::ITestService;

class GoodModule final : public rex::Module, public ITestService {
 public:
  REX_MODULE_NAME(kGoodModule)
  REX_SERVES(ITestService)

  int GetValue() const override { return 42; }
};

}  // namespace

REX_DECLARE_MODULE(GoodModule)
