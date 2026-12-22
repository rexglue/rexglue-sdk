/**
 * @file        tests/modules/unwind/unwind_module.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

namespace rex::test {

// The destructor is defined in the module, the one binary that emits the type_info a catch matches.
struct __attribute__((visibility("default"))) UnwindStop {
  explicit UnwindStop(int stop_code) : code(stop_code) {}
  virtual ~UnwindStop();
  int code;
};

}  // namespace rex::test
