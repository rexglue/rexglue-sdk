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

constexpr rex::ModuleName kSampleModule{"rex-sample-module"};

class SampleModule final : public rex::Module {
 public:
  REX_MODULE_NAME(kSampleModule)
};

}  // namespace

REX_DECLARE_MODULE(SampleModule)
