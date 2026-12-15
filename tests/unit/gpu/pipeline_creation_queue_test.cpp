/**
 * @file        tests/unit/gpu/pipeline_creation_queue_test.cpp
 * @brief       Tests of claiming a queued pipeline creation request for the draw that needs it.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>

#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include "gpu/xenos/pipeline_creation_queue.h"
#include "gpu/xenos/xenos_settings.h"

using rex::u32;
using rex::u8;
using rex::gpu::ClaimOrAwaitPipelineCreation;
using rex::gpu::PipelineCreationQueue;
using rex::gpu::PipelineExpedite;

namespace {

struct Request {
  u8 priority = 0;
  u32 id = 0;
};

struct RequestPriorityComparator {
  bool operator()(const Request& a, const Request& b) const { return a.priority < b.priority; }
};

using Queue = PipelineCreationQueue<Request, RequestPriorityComparator>;

std::vector<u8> DrainPriorities(Queue& queue) {
  std::vector<u8> priorities;
  while (!queue.empty()) {
    priorities.push_back(queue.top().priority);
    queue.pop();
  }
  return priorities;
}

}  // namespace

TEST_CASE("A claimed pipeline creation request leaves the queue in priority order",
          "[gpu][async]") {
  Queue queue;
  for (u32 i = 0; i < 8; ++i) {
    queue.push({static_cast<u8>(i % 4), i});
  }
  Request claimed;
  REQUIRE(queue.Claim([](const Request& r) { return r.id == 5; }, &claimed));
  CHECK(claimed.id == 5);
  CHECK(claimed.priority == 1);
  CHECK(queue.size() == 7);
  CHECK_FALSE(queue.Claim([](const Request& r) { return r.id == 5; }, &claimed));
  CHECK(claimed.id == 5);
  CHECK(DrainPriorities(queue) == std::vector<u8>{3, 3, 2, 2, 1, 0, 0});
}

TEST_CASE("A queued pipeline creation request raised to the awaited priority is created next",
          "[gpu][async]") {
  Queue queue;
  for (u32 i = 0; i < 8; ++i) {
    queue.push({static_cast<u8>(i % 4), i});
  }
  auto raise = [](Request& r) { r.priority = 4; };
  REQUIRE(queue.UpdateQueued([](const Request& r) { return r.id == 4; }, raise));
  CHECK(queue.size() == 8);
  CHECK(queue.top().id == 4);
  CHECK(queue.top().priority == 4);
  CHECK_FALSE(queue.UpdateQueued([](const Request& r) { return r.id == 9; }, raise));
  CHECK(DrainPriorities(queue) == std::vector<u8>{4, 3, 3, 2, 2, 1, 1, 0});
}

TEST_CASE("Claiming random pipeline creation requests keeps the queue order", "[gpu][async]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 rng(7);
  for (int round = 0; round < 50; ++round) {
    Queue queue;
    std::vector<Request> reference;
    u32 count = 1 + rng() % 40;
    for (u32 i = 0; i < count; ++i) {
      Request request{static_cast<u8>(rng() % 4), i};
      queue.push(request);
      reference.push_back(request);
    }
    u32 claims = rng() % (count + 1);
    for (u32 i = 0; i < claims; ++i) {
      u32 id = rng() % count;
      Request claimed;
      bool expected = false;
      for (auto it = reference.begin(); it != reference.end(); ++it) {
        if (it->id == id) {
          reference.erase(it);
          expected = true;
          break;
        }
      }
      REQUIRE(queue.Claim([id](const Request& r) { return r.id == id; }, &claimed) == expected);
      if (expected) {
        CHECK(claimed.id == id);
      }
    }
    std::vector<u8> expected_priorities;
    expected_priorities.reserve(reference.size());
    for (const Request& request : reference) {
      expected_priorities.push_back(request.priority);
    }
    std::sort(expected_priorities.rbegin(), expected_priorities.rend());
    REQUIRE(DrainPriorities(queue) == expected_priorities);
  }
}

TEST_CASE("A draw claims a queued pipeline instead of waiting for the queue", "[gpu][async]") {
  Queue queue;
  queue.push({3, 1});
  queue.push({0, 2});
  queue.push({2, 3});
  std::mutex mutex;
  std::condition_variable created_cond;
  size_t busy = 1;  // A creation thread is building something else.
  std::atomic<bool> pending{true};
  std::unique_lock<std::mutex> lock(mutex);
  Request claimed;
  CHECK(ClaimOrAwaitPipelineCreation(
            queue, lock, created_cond, busy, [](const Request& r) { return r.id == 2; },
            [&]() { return pending.load(); }, &claimed) == PipelineExpedite::kClaimed);
  CHECK(claimed.id == 2);
  CHECK(lock.owns_lock());
  CHECK(DrainPriorities(queue) == std::vector<u8>{3, 2});
}

TEST_CASE("A draw waits only for the creation thread building its pipeline", "[gpu][async]") {
  Queue queue;
  queue.push({1, 7});
  std::mutex mutex;
  std::condition_variable created_cond;
  size_t busy = 1;
  std::atomic<bool> pending{true};
  // The worker can only lock once the draw releases the mutex inside the wait.
  std::unique_lock<std::mutex> lock(mutex);
  std::thread worker([&]() {
    {
      std::lock_guard<std::mutex> guard(mutex);
      pending.store(false);
      --busy;
    }
    created_cond.notify_all();
  });
  Request claimed;
  PipelineExpedite result = ClaimOrAwaitPipelineCreation(
      queue, lock, created_cond, busy, [](const Request& r) { return r.id == 9; },
      [&]() { return pending.load(); }, &claimed);
  lock.unlock();
  worker.join();
  CHECK(result == PipelineExpedite::kAwaited);
  CHECK_FALSE(pending.load());
  // The other queued request is left for the creation threads.
  CHECK(queue.size() == 1);
}

TEST_CASE("A draw does not wait for a pipeline no thread is creating", "[gpu][async]") {
  Queue queue;
  std::mutex mutex;
  std::condition_variable created_cond;
  size_t busy = 0;
  std::unique_lock<std::mutex> lock(mutex);
  Request claimed;
  auto match = [](const Request&) { return true; };
  CHECK(ClaimOrAwaitPipelineCreation(
            queue, lock, created_cond, busy, match, []() { return true; }, &claimed) ==
        PipelineExpedite::kNotPending);
  queue.push({0, 1});
  CHECK(ClaimOrAwaitPipelineCreation(
            queue, lock, created_cond, busy, match, []() { return false; }, &claimed) ==
        PipelineExpedite::kNotPending);
  CHECK(queue.size() == 1);
}

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

TEST_CASE("Async expedite is off by default", "[gpu][async][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.async_expedite.Get());
  CHECK_FALSE(settings.async_memexport_sync.Get());
}

struct VulkanOwner : rex::gpu::vulkan::VulkanSettings {
  VulkanOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~VulkanOwner() { REX_SETTINGS().Unregister(*this); }
};

TEST_CASE("Vertex-only async pipelines are off by default", "[gpu][async][settings]") {
  VulkanOwner settings;
  CHECK_FALSE(settings.async_vertex_only_pipelines.Get());
}

TEST_CASE("Draws into kept render targets wait for their pipeline by default",
          "[gpu][async][settings]") {
  XenosOwner settings;
  CHECK(settings.async_await_kept_targets.Get());
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.async_await_kept_targets", "false"));
  CHECK_FALSE(settings.async_await_kept_targets.Get());
  CHECK(REX_SETTINGS().Reset("gpu.xenos.async_await_kept_targets"));
  CHECK(settings.async_await_kept_targets.Get());
}
