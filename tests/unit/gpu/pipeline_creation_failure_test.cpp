/**
 * @file        tests/unit/gpu/pipeline_creation_failure_test.cpp
 * @brief       Failed state of cached pipelines: draws stop retrying a failed creation.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu/xenos/pipeline_creation_failure.h"
#include "gpu/xenos/pipeline_storage_warmup.h"

namespace {

using rex::gpu::FailedPipelineAction;
using rex::gpu::PipelineCreationFailure;
using rex::gpu::pipeline_storage::AwaitQueuedCreation;
using rex::gpu::pipeline_storage::CreateQueuedOnce;

/** A cached pipeline with the flags the caches keep. */
struct FakePipeline {
  std::atomic<bool> pending{false};
  std::atomic<bool> taken{false};
  std::atomic<int> state{0};
  std::atomic<int> attempts{0};
  PipelineCreationFailure failure;
};

/** Creates the pipeline, marking the failure as the caches do. */
template <typename Succeeds>
void Create(FakePipeline& pipeline, Succeeds&& succeeds) {
  int attempt = pipeline.attempts.fetch_add(1, std::memory_order_relaxed) + 1;
  if (succeeds(attempt)) {
    pipeline.state.store(1, std::memory_order_release);
  } else {
    pipeline.failure.MarkFailed();
  }
}

/** The command processor side of a draw with async compilation off. Returns whether it drew. */
template <typename Succeeds>
bool Draw(FakePipeline& pipeline, Succeeds&& succeeds) {
  bool pending = pipeline.pending.load(std::memory_order_acquire);
  bool created = pipeline.state.load(std::memory_order_acquire) != 0;
  if (pending) {
    return false;
  }
  if (created) {
    return true;
  }
  if (pipeline.failure.Resolve(pending, created) == FailedPipelineAction::kFail) {
    return false;
  }
  Create(pipeline, succeeds);
  return pipeline.state.load(std::memory_order_acquire) != 0;
}

}  // namespace

REX_TEST_CASE("A pipeline that did not fail needs no failure action", "[gpu][pipeline][failure]") {
  PipelineCreationFailure failure;
  CHECK_FALSE(failure.IsFailed());
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kNone);
  CHECK(failure.Resolve(true, false) == FailedPipelineAction::kNone);
  CHECK(failure.Resolve(false, true) == FailedPipelineAction::kNone);
  failure.MarkFromStorage();
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kNone);
  // Only a failure uses up the storage pipeline's rebuild.
  CHECK(failure.IsFromStorage());
}

REX_TEST_CASE("A failed pipeline a draw asked for stays failed", "[gpu][pipeline][failure]") {
  PipelineCreationFailure failure;
  failure.MarkFailed();
  CHECK(failure.IsFailed());
  for (int i = 0; i < 3; ++i) {
    CHECK(failure.Resolve(false, false) == FailedPipelineAction::kFail);
  }
  // Pending or created is never acted on, whatever the flag says.
  CHECK(failure.Resolve(true, false) == FailedPipelineAction::kNone);
  CHECK(failure.Resolve(false, true) == FailedPipelineAction::kNone);
  CHECK(failure.IsFailed());
}

REX_TEST_CASE("A failed stored pipeline is rebuilt once and then fails for good",
              "[gpu][pipeline][failure]") {
  PipelineCreationFailure failure;
  failure.MarkFromStorage();
  failure.MarkFailed();
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kRebuild);
  CHECK_FALSE(failure.IsFailed());
  CHECK_FALSE(failure.IsFromStorage());
  // While the rebuild runs.
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kNone);
  failure.MarkFailed();
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kFail);
  CHECK(failure.Resolve(false, false) == FailedPipelineAction::kFail);
}

REX_TEST_CASE("A pipeline failure copies with the pipeline", "[gpu][pipeline][failure]") {
  PipelineCreationFailure stored_failed;
  stored_failed.MarkFromStorage();
  stored_failed.MarkFailed();
  PipelineCreationFailure copy(stored_failed);
  CHECK(copy.IsFailed());
  CHECK(copy.IsFromStorage());
  PipelineCreationFailure assigned;
  assigned = stored_failed;
  CHECK(assigned.Resolve(false, false) == FailedPipelineAction::kRebuild);
  // The source keeps its own state.
  CHECK(stored_failed.Resolve(false, false) == FailedPipelineAction::kRebuild);
}

REX_TEST_CASE("Draws of a failing pipeline create it once, or twice when it is stored",
              "[gpu][pipeline][failure]") {
  auto never = [](int) { return false; };
  SECTION("a pipeline a draw asked for") {
    FakePipeline pipeline;
    for (int i = 0; i < 100; ++i) {
      CHECK_FALSE(Draw(pipeline, never));
    }
    CHECK(pipeline.attempts.load() == 1);
  }
  SECTION("a stored pipeline that failed at load") {
    FakePipeline pipeline;
    pipeline.failure.MarkFromStorage();
    Create(pipeline, never);
    for (int i = 0; i < 100; ++i) {
      CHECK_FALSE(Draw(pipeline, never));
    }
    CHECK(pipeline.attempts.load() == 2);
  }
  SECTION("a stored pipeline whose rebuild succeeds") {
    FakePipeline pipeline;
    pipeline.failure.MarkFromStorage();
    auto second = [](int attempt) { return attempt == 2; };
    Create(pipeline, second);
    for (int i = 0; i < 100; ++i) {
      CHECK(Draw(pipeline, second));
    }
    CHECK(pipeline.attempts.load() == 2);
    CHECK_FALSE(pipeline.failure.IsFailed());
  }
}

REX_TEST_CASE("A draw that sees a failed pipeline no longer pending sees its failure",
              "[gpu][pipeline][failure]") {
  constexpr size_t kPipelineCount = 2000;
  std::vector<std::unique_ptr<FakePipeline>> pipelines;
  for (size_t i = 0; i < kPipelineCount; ++i) {
    pipelines.push_back(std::make_unique<FakePipeline>());
    if (i & 1) {
      pipelines.back()->failure.MarkFromStorage();
    }
    pipelines.back()->pending.store(true, std::memory_order_relaxed);
  }
  auto never = [](int) { return false; };
  std::atomic<size_t> next{0};
  std::vector<std::thread> threads;
  threads.reserve(3);
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < kPipelineCount;) {
        FakePipeline& pipeline = *pipelines[i];
        CreateQueuedOnce(pipeline.pending, pipeline.taken, [&] { Create(pipeline, never); });
      }
    });
  }
  // The draw thread takes the pipelines from the back, so it races the creation threads.
  size_t wrong = 0;
  for (size_t i = kPipelineCount; i-- > 0;) {
    FakePipeline& pipeline = *pipelines[i];
    AwaitQueuedCreation(pipeline.pending, pipeline.taken, [&] { Create(pipeline, never); });
    bool pending = pipeline.pending.load(std::memory_order_acquire);
    bool created = pipeline.state.load(std::memory_order_acquire) != 0;
    FailedPipelineAction expected =
        (i & 1) ? FailedPipelineAction::kRebuild : FailedPipelineAction::kFail;
    if (pipeline.failure.Resolve(pending, created) != expected) {
      ++wrong;
    }
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(wrong == 0);
  for (const auto& pipeline : pipelines) {
    CHECK(pipeline->attempts.load() == 1);
  }
}
