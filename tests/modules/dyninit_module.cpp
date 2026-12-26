/**
 * @file        tests/modules/dyninit_module.cpp
 * @brief       Module with a dynamic initializer that the init audit refuses
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/module.h>

namespace {

constexpr rex::ModuleName kDynInitModule{"rexmodule-test-dyninit"};
constexpr rex::ModuleName kOtherModule{"rexmodule-test-dyninit-other"};

const int kMode = []() noexcept {
  volatile int seed = 2;
  return seed % 2 + 1;
}();

class DynInitModule final : public rex::Module {
 public:
  const rex::ModuleName& GetName() const override {
    return kMode == 1 ? kDynInitModule : kOtherModule;
  }
};

}  // namespace

REX_DECLARE_MODULE(DynInitModule)
