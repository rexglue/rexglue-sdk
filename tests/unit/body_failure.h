/**
 * @file        tests/unit/body_failure.h
 * @brief       How a test body ended, carried to the thread that runs the test case
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <exception>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <catch2/internal/catch_test_failure_exception.hpp>

#include <rex/types.h>

namespace rex::test {

/**
 * The exception a test body threw, kept as its kind and text in place of a copy. Clang on Windows
 * can lose a standard exception's copy function.
 */
class BodyFailure {
 public:
  /** Keeps the exception being handled. Call only inside a catch block. */
  void Capture() {
    try {
      throw;
    } catch (const Catch::TestFailureException&) {
      kind_ = Kind::kAssertion;
    } catch (const Catch::TestSkipException&) {
      kind_ = Kind::kSkip;
    } catch (const std::exception& error) {
      kind_ = Kind::kText;
      text_ = error.what();
    } catch (...) {
      kind_ = Kind::kText;
      text_ = "unknown exception";
    }
  }

  /** True when Capture kept an exception. */
  explicit operator bool() const { return kind_ != Kind::kNone; }

  /**
   * Ends the test case the way the exception would have on this thread. A failed assertion or a
   * skip passes through, and any other exception fails the test case with its text.
   */
  void Report() const {
    switch (kind_) {
      case Kind::kNone:
        return;
      case Kind::kAssertion:
        Catch::throw_test_failure_exception();
      case Kind::kSkip:
        Catch::throw_test_skip_exception();
      case Kind::kText:
        FAIL("the test body threw: " << text_);
    }
  }

  /** Returns the text of the exception, empty for an assertion or a skip. */
  const std::string& GetText() const { return text_; }

 private:
  enum class Kind : u8 { kNone, kAssertion, kSkip, kText };

  Kind kind_ = Kind::kNone;
  std::string text_;
};

}  // namespace rex::test
