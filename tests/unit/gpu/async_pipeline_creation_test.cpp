/**
 * @file        tests/unit/gpu/async_pipeline_creation_test.cpp
 * @brief       Pipelines a draw needs while they are queued for asynchronous creation.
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
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu/xenos/async_pipeline_creation.h"

namespace {

using rex::u32;
using rex::gpu::AsyncPipelineCreation;
using State = AsyncPipelineCreation::State;

/** Creation threads over a queue, as both pipeline caches run them. */
struct FakeCreationQueue {
  struct Pipeline {
    AsyncPipelineCreation creation;
    std::atomic<int> created{0};
    std::atomic<bool> ready{false};
  };

  std::mutex lock;
  std::condition_variable request;
  std::condition_variable done;
  std::deque<Pipeline*> queue;
  bool shutdown = false;
  std::vector<std::thread> threads;

  void Push(Pipeline& pipeline) {
    pipeline.creation.MarkQueued();
    {
      std::lock_guard<std::mutex> guard(lock);
      queue.push_back(&pipeline);
    }
    request.notify_one();
  }
  void Start(u32 count) {
    for (u32 i = 0; i < count; ++i) {
      threads.emplace_back([this]() { Run(); });
    }
  }
  void Stop() {
    {
      std::lock_guard<std::mutex> guard(lock);
      shutdown = true;
    }
    request.notify_all();
    for (std::thread& thread : threads) {
      thread.join();
    }
    threads.clear();
  }
  void Run() {
    while (true) {
      Pipeline* pipeline;
      {
        std::unique_lock<std::mutex> guard(lock);
        request.wait(guard, [this]() { return shutdown || !queue.empty(); });
        if (queue.empty()) {
          return;
        }
        pipeline = queue.front();
        queue.pop_front();
        if (!pipeline->creation.TakeForWorker()) {
          continue;
        }
      }
      Create(*pipeline);
      {
        std::lock_guard<std::mutex> guard(lock);
        pipeline->creation.MarkDone();
      }
      done.notify_all();
    }
  }
  static void Create(Pipeline& pipeline) {
    pipeline.created.fetch_add(1);
    pipeline.ready.store(true, std::memory_order_release);
  }
  /** What a draw that cannot be skipped does. */
  bool AwaitForDraw(Pipeline& pipeline) {
    return rex::gpu::AwaitAsyncPipelineForDraw(pipeline.creation, lock, done,
                                               [&pipeline]() { Create(pipeline); });
  }
};

}  // namespace

REX_TEST_CASE("A queued pipeline goes to whichever side takes it first", "[gpu][async]") {
  AsyncPipelineCreation creation;
  CHECK(creation.GetState() == State::kDone);
  CHECK_FALSE(creation.IsPending());
  // Nothing to take before it is queued.
  CHECK_FALSE(creation.TakeForWorker());
  CHECK_FALSE(creation.ClaimForDrawThread());

  creation.MarkQueued();
  CHECK(creation.IsPending());
  CHECK(creation.ClaimForDrawThread());
  CHECK(creation.GetState() == State::kDrawThread);
  CHECK_FALSE(creation.TakeForWorker());
  CHECK(creation.IsPending());
  creation.MarkDone();
  CHECK_FALSE(creation.IsPending());

  creation.MarkQueued();
  CHECK(creation.TakeForWorker());
  CHECK(creation.GetState() == State::kWorker);
  CHECK_FALSE(creation.ClaimForDrawThread());
  CHECK_FALSE(creation.TakeForWorker());
  creation.MarkDone();
  CHECK(creation.GetState() == State::kDone);

  // The Vulkan cache copies pipeline entries.
  creation.MarkQueued();
  AsyncPipelineCreation copy(creation);
  CHECK(copy.GetState() == State::kQueued);
  AsyncPipelineCreation assigned;
  assigned = copy;
  CHECK(assigned.GetState() == State::kQueued);
}

REX_TEST_CASE("A draw creates a pipeline no creation thread has taken", "[gpu][async]") {
  FakeCreationQueue creation_queue;
  FakeCreationQueue::Pipeline pipeline;
  creation_queue.Push(pipeline);

  CHECK(creation_queue.AwaitForDraw(pipeline));
  CHECK(pipeline.created.load() == 1);
  CHECK_FALSE(pipeline.creation.IsPending());

  // A creation thread that pops it later drops it.
  creation_queue.Start(1);
  creation_queue.Stop();
  CHECK(pipeline.created.load() == 1);

  // Nothing to wait for once it is done.
  CHECK_FALSE(creation_queue.AwaitForDraw(pipeline));
  CHECK(pipeline.created.load() == 1);
}

REX_TEST_CASE("A draw waits for the creation thread that has its pipeline", "[gpu][async]") {
  FakeCreationQueue creation_queue;
  FakeCreationQueue::Pipeline pipeline;
  pipeline.creation.MarkQueued();
  REQUIRE(pipeline.creation.TakeForWorker());
  std::thread worker([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    FakeCreationQueue::Create(pipeline);
    rex::gpu::FinishAsyncPipelineCreation(pipeline.creation, creation_queue.lock,
                                          creation_queue.done);
  });

  CHECK(creation_queue.AwaitForDraw(pipeline));
  // The draw sees the worker's result and never creates it twice.
  CHECK(pipeline.ready.load(std::memory_order_acquire));
  CHECK(pipeline.created.load() == 1);
  worker.join();
}

REX_TEST_CASE("Each pipeline is created once when draws race creation threads", "[gpu][async]") {
  constexpr u32 kPipelineCount = 2000;
  FakeCreationQueue creation_queue;
  std::vector<std::unique_ptr<FakeCreationQueue::Pipeline>> pipelines;
  pipelines.reserve(kPipelineCount);
  for (u32 i = 0; i < kPipelineCount; ++i) {
    pipelines.push_back(std::make_unique<FakeCreationQueue::Pipeline>());
  }
  creation_queue.Start(3);
  for (auto& pipeline : pipelines) {
    creation_queue.Push(*pipeline);
  }
  // Draws need every third pipeline, from the back of the queue where workers have not reached.
  for (u32 i = kPipelineCount; i-- > 0;) {
    if (i % 3 == 0) {
      creation_queue.AwaitForDraw(*pipelines[i]);
      CHECK(pipelines[i]->ready.load(std::memory_order_acquire));
      CHECK_FALSE(pipelines[i]->creation.IsPending());
    }
  }
  creation_queue.Stop();
  u32 created_once = 0;
  for (auto& pipeline : pipelines) {
    created_once += pipeline->created.load() == 1 ? 1 : 0;
    CHECK_FALSE(pipeline->creation.IsPending());
  }
  CHECK(created_once == kPipelineCount);
}
