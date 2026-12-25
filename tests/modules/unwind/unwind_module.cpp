/**
 * @file        tests/modules/unwind/unwind_module.cpp
 * @brief       Test library whose functions throw to their caller
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform.h>
#include <rex/platform/thread.h>

#include "unwind_module.h"

rex::test::UnwindStop::~UnwindStop() = default;

namespace {

__attribute__((noinline)) void Inner(int code) {
  if (code != 0) {
    throw rex::test::UnwindStop{code};
  }
}

}  // namespace

extern "C" REX_DETAIL_EXPORT void ReXUnwindThrow(int code) {
  Inner(code);
}

extern "C" REX_DETAIL_EXPORT void ReXUnwindThreadStop(rex::i32 exit_code) {
  throw rex::ThreadStop{exit_code};
}
