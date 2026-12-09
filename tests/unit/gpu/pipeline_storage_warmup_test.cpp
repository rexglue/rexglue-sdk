/**
 * @file        tests/unit/gpu/pipeline_storage_warmup_test.cpp
 * @brief       Background creation of the stored pipelines and draws that wait for them.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu/xenos/pipeline_storage_warmup.h"

namespace {

using rex::gpu::pipeline_storage::AwaitQueuedCreation;
using rex::gpu::pipeline_storage::CreateQueuedOnce;
using rex::gpu::pipeline_storage::MayDrawSkipPendingPipeline;
using rex::gpu::pipeline_storage::StorageWarmUp;

/** A stored pipeline with the flags the caches keep. */
struct FakePipeline {
  std::atomic<bool> pending{true};
  std::atomic<bool> taken{false};
  std::atomic<int> creations{0};
  int state = 0;
};

/** The creation queue of a cache, holding pointers to the pipelines. */
struct FakeQueue {
  std::mutex mutex;
  std::deque<FakePipeline*> queue;

  FakePipeline* Pop() {
    std::lock_guard<std::mutex> lock(mutex);
    if (queue.empty()) {
      return nullptr;
    }
    FakePipeline* pipeline = queue.front();
    queue.pop_front();
    return pipeline;
  }
  size_t Size() {
    std::lock_guard<std::mutex> lock(mutex);
    return queue.size();
  }
};

void Create(FakePipeline& pipeline) {
  pipeline.creations.fetch_add(1, std::memory_order_relaxed);
  pipeline.state = 42;
}

std::vector<std::unique_ptr<FakePipeline>> MakePipelines(size_t count, FakeQueue& queue) {
  std::vector<std::unique_ptr<FakePipeline>> pipelines;
  for (size_t i = 0; i < count; ++i) {
    pipelines.push_back(std::make_unique<FakePipeline>());
    queue.queue.push_back(pipelines.back().get());
  }
  return pipelines;
}

/** Starts a warm-up whose threads create the queued pipelines as the caches do. */
void StartWarmUp(StorageWarmUp& warm_up, size_t thread_count, FakeQueue& queue) {
  warm_up.Start(thread_count, "Warm-up test", [&queue] {
    return [&queue] {
      FakePipeline* pipeline = queue.Pop();
      if (!pipeline) {
        return false;
      }
      CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
      return true;
    };
  });
}

/** Pops one pipeline as a cache thread does, and finishes its count. False when empty. */
bool CreateNextCounted(StorageWarmUp& warm_up, FakeQueue& queue) {
  FakePipeline* pipeline = queue.Pop();
  if (!pipeline) {
    return false;
  }
  CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
  warm_up.FinishPending();
  return true;
}

/** Queues counted stored pipelines, as the caches do before starting the warm-up. */
std::vector<std::unique_ptr<FakePipeline>> MakeCountedPipelines(size_t count, FakeQueue& queue,
                                                                StorageWarmUp& warm_up) {
  for (size_t i = 0; i < count; ++i) {
    warm_up.AddPending();
  }
  return MakePipelines(count, queue);
}

/** Waits until the warm-up threads have left, failing after a few seconds. */
bool WaitUntilFinished(const StorageWarmUp& warm_up) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (warm_up.IsRunning()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

}  // namespace

REX_TEST_CASE("Draws skip pending pipelines only with async compilation and no storage warm-up",
              "[gpu][storage]") {
  STATIC_REQUIRE(MayDrawSkipPendingPipeline(true, false));
  STATIC_REQUIRE_FALSE(MayDrawSkipPendingPipeline(true, true));
  STATIC_REQUIRE_FALSE(MayDrawSkipPendingPipeline(false, false));
  STATIC_REQUIRE_FALSE(MayDrawSkipPendingPipeline(false, true));
}

REX_TEST_CASE("The storage warm-up creates every queued pipeline once and then stops running",
              "[gpu][storage]") {
  FakeQueue queue;
  auto pipelines = MakePipelines(500, queue);
  StorageWarmUp warm_up;
  StartWarmUp(warm_up, 3, queue);
  CHECK(warm_up.GetThreadCount() == 3);
  REQUIRE(WaitUntilFinished(warm_up));
  CHECK(warm_up.JoinIfFinished());
  CHECK(warm_up.GetThreadCount() == 0);
  CHECK(queue.Size() == 0);
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->creations.load() == 1);
    CHECK_FALSE(pipeline->pending.load());
    CHECK(pipeline->state == 42);
  }
}

REX_TEST_CASE("A running storage warm-up is not joined by the submission end check",
              "[gpu][storage]") {
  FakeQueue queue;
  auto pipelines = MakePipelines(4, queue);
  std::atomic<bool> gate{false};
  std::atomic<size_t> popped{0};
  StorageWarmUp warm_up;
  warm_up.Start(1, "Warm-up test", [&] {
    return [&] {
      FakePipeline* pipeline = queue.Pop();
      if (!pipeline) {
        return false;
      }
      popped.fetch_add(1);
      while (!gate.load()) {
        std::this_thread::yield();
      }
      CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
      return true;
    };
  });
  while (popped.load() == 0) {
    std::this_thread::yield();
  }
  CHECK(warm_up.IsRunning());
  CHECK_FALSE(warm_up.JoinIfFinished());
  CHECK(warm_up.GetThreadCount() == 1);
  gate.store(true);
  REQUIRE(WaitUntilFinished(warm_up));
  CHECK(warm_up.JoinIfFinished());
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->creations.load() == 1);
  }
}

REX_TEST_CASE("A stopped storage warm-up leaves the rest of the queue", "[gpu][storage]") {
  FakeQueue queue;
  auto pipelines = MakePipelines(100, queue);
  std::atomic<bool> gate{false};
  std::atomic<size_t> popped{0};
  StorageWarmUp warm_up;
  warm_up.Start(2, "Warm-up test", [&] {
    return [&] {
      FakePipeline* pipeline = queue.Pop();
      if (!pipeline) {
        return false;
      }
      popped.fetch_add(1);
      while (!gate.load()) {
        std::this_thread::yield();
      }
      CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
      return true;
    };
  });
  REQUIRE(warm_up.GetThreadCount() == 2);
  // Both threads hold one pipeline each when the stop comes.
  while (popped.load() < 2) {
    std::this_thread::yield();
  }
  warm_up.RequestStop();
  gate.store(true);
  warm_up.Join();
  CHECK_FALSE(warm_up.IsRunning());
  CHECK(popped.load() == 2);
  CHECK(queue.Size() == 98);
  size_t created = 0;
  for (const auto& pipeline : pipelines) {
    created += static_cast<size_t>(pipeline->creations.load());
  }
  CHECK(created == 2);
}

REX_TEST_CASE("Awaiting a pipeline that is not pending creates nothing", "[gpu][storage]") {
  FakePipeline pipeline;
  pipeline.pending.store(false);
  bool called = false;
  CHECK_FALSE(AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { called = true; }));
  CHECK_FALSE(called);
  CHECK_FALSE(pipeline.taken.load());
}

REX_TEST_CASE("A draw creates a queued pipeline and the warm-up thread that pops it skips it",
              "[gpu][storage]") {
  FakePipeline pipeline;
  CHECK(AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { Create(pipeline); }));
  CHECK_FALSE(pipeline.pending.load());
  CHECK(pipeline.state == 42);
  bool called = false;
  CHECK_FALSE(CreateQueuedOnce(pipeline.pending, pipeline.taken, [&] { called = true; }));
  CHECK_FALSE(called);
  CHECK(pipeline.creations.load() == 1);

  // Queued again after a failure: the creation thread creates it.
  pipeline.taken.store(false);
  pipeline.pending.store(true);
  CHECK(CreateQueuedOnce(pipeline.pending, pipeline.taken, [&] { Create(pipeline); }));
  CHECK(pipeline.creations.load() == 2);
  CHECK_FALSE(pipeline.pending.load());
}

REX_TEST_CASE("Draws take stored pipelines from the warm-up or wait for them", "[gpu][storage]") {
  FakeQueue queue;
  auto pipelines = MakePipelines(2000, queue);
  StorageWarmUp warm_up;
  StartWarmUp(warm_up, 3, queue);
  // The draw thread needs every third pipeline from the back, racing the warm-up threads.
  size_t created_by_draws = 0;
  for (size_t i = pipelines.size(); i >= 3; i -= 3) {
    FakePipeline& pipeline = *pipelines[i - 1];
    if (AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { Create(pipeline); })) {
      ++created_by_draws;
    }
    // Whoever created it, the draw sees the result.
    CHECK_FALSE(pipeline.pending.load());
    CHECK(pipeline.state == 42);
  }
  warm_up.Join();
  CHECK_FALSE(warm_up.IsRunning());
  CHECK(queue.Size() == 0);
  size_t created = 0;
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->creations.load() == 1);
    CHECK_FALSE(pipeline->pending.load());
    created += static_cast<size_t>(pipeline->creations.load());
  }
  CHECK(created == pipelines.size());
  CHECK(created_by_draws <= pipelines.size() / 3);
}

REX_TEST_CASE(
    "The storage warm-up runs until another thread finishes the stored pipelines it holds",
    "[gpu][storage]") {
  FakeQueue queue;
  StorageWarmUp warm_up;
  auto pipelines = MakeCountedPipelines(10, queue, warm_up);
  CHECK(warm_up.IsRunning());
  // A persistent creation thread pops two stored pipelines and holds them.
  std::atomic<bool> gate{false};
  std::atomic<size_t> held{0};
  std::thread creation_thread([&] {
    std::vector<FakePipeline*> popped;
    popped.reserve(2);
    for (int i = 0; i < 2; ++i) {
      popped.push_back(queue.Pop());
    }
    held.store(popped.size());
    while (!gate.load()) {
      std::this_thread::yield();
    }
    for (FakePipeline* pipeline : popped) {
      CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
      warm_up.FinishPending();
    }
  });
  while (held.load() == 0) {
    std::this_thread::yield();
  }
  warm_up.Start(1, "Warm-up test",
                [&] { return [&] { return CreateNextCounted(warm_up, queue); }; });
  // The warm-up thread drains the queue and leaves, the two held pipelines are still pending.
  warm_up.Join();
  CHECK(queue.Size() == 0);
  CHECK(warm_up.GetPendingCount() == 2);
  CHECK(warm_up.IsRunning());
  CHECK_FALSE(MayDrawSkipPendingPipeline(true, warm_up.IsRunning()));
  CHECK_FALSE(warm_up.JoinIfFinished());
  gate.store(true);
  creation_thread.join();
  CHECK(warm_up.GetPendingCount() == 0);
  CHECK_FALSE(warm_up.IsRunning());
  CHECK(MayDrawSkipPendingPipeline(true, warm_up.IsRunning()));
  CHECK(warm_up.JoinIfFinished());
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->creations.load() == 1);
    CHECK_FALSE(pipeline->pending.load());
  }
}

REX_TEST_CASE("The storage warm-up runs while persistent threads take every stored pipeline first",
              "[gpu][storage]") {
  FakeQueue queue;
  StorageWarmUp warm_up;
  auto pipelines = MakeCountedPipelines(3, queue, warm_up);
  std::vector<FakePipeline*> held;
  while (FakePipeline* pipeline = queue.Pop()) {
    held.push_back(pipeline);
  }
  // The warm-up thread finds the queue empty and leaves at once.
  warm_up.Start(1, "Warm-up test",
                [&] { return [&] { return CreateNextCounted(warm_up, queue); }; });
  warm_up.Join();
  CHECK(warm_up.IsRunning());
  for (FakePipeline* pipeline : held) {
    CHECK(warm_up.IsRunning());
    CreateQueuedOnce(pipeline->pending, pipeline->taken, [&] { Create(*pipeline); });
    warm_up.FinishPending();
  }
  CHECK_FALSE(warm_up.IsRunning());
  CHECK(warm_up.JoinIfFinished());
}

REX_TEST_CASE("A stored pipeline a draw took is finished by the thread that pops it",
              "[gpu][storage]") {
  FakeQueue queue;
  StorageWarmUp warm_up;
  auto pipelines = MakeCountedPipelines(1, queue, warm_up);
  FakePipeline& pipeline = *pipelines.front();
  CHECK(AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { Create(pipeline); }));
  CHECK(warm_up.IsRunning());
  CHECK(CreateNextCounted(warm_up, queue));
  CHECK_FALSE(warm_up.IsRunning());
  CHECK(pipeline.creations.load() == 1);
}

REX_TEST_CASE("Draws racing the storage warm-up leave no stored pipeline counted",
              "[gpu][storage]") {
  FakeQueue queue;
  StorageWarmUp warm_up;
  auto pipelines = MakeCountedPipelines(1000, queue, warm_up);
  // Two persistent creation threads share the queue with the warm-up threads.
  std::vector<std::thread> creation_threads;
  creation_threads.reserve(2);
  for (int i = 0; i < 2; ++i) {
    creation_threads.emplace_back([&] {
      while (CreateNextCounted(warm_up, queue)) {}
    });
  }
  warm_up.Start(2, "Warm-up test",
                [&] { return [&] { return CreateNextCounted(warm_up, queue); }; });
  for (size_t i = pipelines.size(); i >= 4; i -= 4) {
    FakePipeline& pipeline = *pipelines[i - 1];
    AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { Create(pipeline); });
    CHECK(pipeline.state == 42);
  }
  for (std::thread& thread : creation_threads) {
    thread.join();
  }
  REQUIRE(WaitUntilFinished(warm_up));
  CHECK(warm_up.GetPendingCount() == 0);
  CHECK(warm_up.JoinIfFinished());
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->creations.load() == 1);
  }
}
