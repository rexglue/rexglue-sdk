/**
 * @file        tests/samples/sample_module.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/module.h>

namespace {

bool g_started = false;

constexpr rex::ModuleName kSampleModule{REX_MODULE_TARGET_NAME};

class SampleModule final : public rex::Module {
 public:
  REX_MODULE_NAME(kSampleModule)

  [[nodiscard]] rex::Result<void> Init() override {
    g_started = true;
    return rex::Ok();
  }
};

}  // namespace

bool IsSampleModuleStarted() {
  return g_started;
}

REX_DECLARE_MODULE(SampleModule)
