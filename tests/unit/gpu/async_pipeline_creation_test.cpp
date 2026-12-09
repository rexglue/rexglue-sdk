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
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "gpu/xenos/async_pipeline_creation.h"
#include "gpu/xenos/zpd_query_lifecycle.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::AsyncPipelineCreation;
using rex::gpu::ZpdQueryLifecycle;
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

namespace {

/** One segment per query and no submissions, enough to see what draws add. */
struct CountingHost {
  ZpdQueryLifecycle& lifecycle;
  bool open = false;
  u64 running = 0;
  u64 copied = 0;
  u64 result = 0;
  bool wrote_result = false;

  bool BeginSubmission() {
    lifecycle.OnSubmissionBegin(*this);
    return true;
  }
  bool OpenSegment(u32& host_index) {
    host_index = 0;
    open = true;
    running = 0;
    return true;
  }
  void EndSegment(u32, bool keep) {
    if (keep) {
      copied = running;
    }
    open = false;
  }
  bool RetireLater(std::span<const u32>) { return false; }
  bool Resolve(std::span<const u32>, u64& host_samples) const {
    host_samples = copied;
    return true;
  }
  void WriteZero() {}
  void WriteFake() {}
  void WriteResult(u64 host_samples) {
    result = host_samples;
    wrote_result = true;
  }
  void OnDisabled(ZpdQueryLifecycle::DisableReason) {}

  /** A draw whose pipeline is still queued, handled as IssueDraw does. */
  void DrawWithPendingPipeline(u64 samples, bool lifecycle_enabled, bool await_enabled) {
    if (rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, lifecycle_enabled, await_enabled)) {
      return;
    }
    lifecycle.CountPipelineAwait();
    if (open) {
      running += samples;
    }
  }
  void EndSubmission() { lifecycle.OnSubmissionEnd(*this); }
};

}  // namespace

REX_TEST_CASE("Only draws an occlusion query measures wait for their pipelines",
              "[gpu][async][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  CountingHost host{lifecycle};
  // No query: skipping costs nothing.
  CHECK_FALSE(lifecycle.IsMeasuring());
  CHECK(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, true, true));

  lifecycle.OnEvent(host, false, 0x1000, true);
  REQUIRE(lifecycle.IsMeasuring());
  CHECK_FALSE(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, true, true));
  // Off unless both settings are on.
  CHECK(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, false, true));
  CHECK(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, true, false));

  lifecycle.OnEvent(host, true, 0x1020, true);
  CHECK_FALSE(lifecycle.IsMeasuring());
  CHECK(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, true, true));
}

REX_TEST_CASE("A lossy occlusion query lets draws be skipped", "[gpu][async][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  CountingHost host{lifecycle};
  lifecycle.OnEvent(host, false, 0x1000, true);
  // Past the segment limit the END falls back, so waiting would only cost time.
  for (u32 i = 0; i <= ZpdQueryLifecycle::kMaxSegments; ++i) {
    host.EndSubmission();
    host.BeginSubmission();
  }
  REQUIRE(lifecycle.IsLossy());
  CHECK(lifecycle.IsActive());
  CHECK_FALSE(lifecycle.IsMeasuring());
  CHECK(rex::gpu::MaySkipDrawForPendingPipeline(lifecycle, true, true));
}

REX_TEST_CASE("A draw with a pending pipeline counts toward its occlusion query",
              "[gpu][async][occlusion]") {
  auto run = [](bool await_enabled) {
    ZpdQueryLifecycle lifecycle;
    CountingHost host{lifecycle};
    lifecycle.OnEvent(host, false, 0x1000, true);
    host.DrawWithPendingPipeline(40, true, await_enabled);
    host.DrawWithPendingPipeline(2, true, await_enabled);
    lifecycle.OnEvent(host, true, 0x1020, true);
    CHECK(host.wrote_result);
    return std::pair{host.result, lifecycle.GetStats().pipeline_awaits};
  };
  // Skipped, the guest sees the geometry as hidden.
  CHECK((run(false) == std::pair<u64, u64>{0, 0}));
  CHECK((run(true) == std::pair<u64, u64>{42, 2}));
}
