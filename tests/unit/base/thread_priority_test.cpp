/**
 * @file        tests/unit/base/thread_priority_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <chrono>
#include <thread>

#if REX_PLATFORM_MAC
#include <pthread.h>
#include <pthread/qos.h>
#endif

#include <rex/platform/thread.h>
#include <rex/types.h>

REX_TEST_CASE("SetCurrentThreadPriority accepts every ThreadPriority value", "[base][thread]") {
  constexpr std::array<rex::i32, 5> kPriorities = {
      rex::platform::ThreadPriority::kLowest,  rex::platform::ThreadPriority::kBelowNormal,
      rex::platform::ThreadPriority::kNormal,  rex::platform::ThreadPriority::kAboveNormal,
      rex::platform::ThreadPriority::kHighest,
  };
  bool finished = false;
  std::thread worker([&] {
    for (const rex::i32 priority : kPriorities) {
      rex::platform::SetCurrentThreadPriority(priority);
    }
    rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kNormal);
    finished = true;
  });
  worker.join();
  CHECK(finished);
}

#if REX_PLATFORM_MAC
REX_TEST_CASE("a thread created with a QoS class runs in it and keeps it through SetPriority",
              "[base][thread]") {
  rex::platform::Thread::CreationParameters params;
  params.create_suspended = true;
  params.qos = rex::platform::ThreadQoS::kUserInteractive;
  qos_class_t started = QOS_CLASS_UNSPECIFIED;
  qos_class_t after_priority = QOS_CLASS_UNSPECIFIED;
  std::unique_ptr<rex::platform::Thread> thread;
  thread = rex::platform::Thread::Create(params, [&] {
    int relative_priority = 0;
    pthread_get_qos_class_np(pthread_self(), &started, &relative_priority);
    thread->SetPriority(rex::platform::ThreadPriority::kHighest);
    pthread_get_qos_class_np(pthread_self(), &after_priority, &relative_priority);
  });
  REQUIRE(thread);
  thread->Resume();
  REQUIRE(rex::platform::Wait(thread.get(), false, std::chrono::seconds(10)) ==
          rex::platform::WaitResult::kSuccess);
  CHECK(started == QOS_CLASS_USER_INTERACTIVE);
  CHECK(after_priority == QOS_CLASS_USER_INTERACTIVE);
}
#endif
