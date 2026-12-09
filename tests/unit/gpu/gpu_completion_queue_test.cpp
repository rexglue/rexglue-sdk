/**
 * @file        tests/unit/gpu/gpu_completion_queue_test.cpp
 * @brief       GPU completion work queue and deferred ZPD results on a fake GPU timeline.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include "gpu/xenos/gpu_completion_queue.h"
#include "gpu/xenos/zpd_query_lifecycle.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::AwaitAllGpuCompletions;
using rex::gpu::AwaitGpuCompletionsUntil;
using rex::gpu::GpuCompletionQueue;
using rex::gpu::ZpdQueryLifecycle;
using rex::gpu::ZpdQuerySlots;
using rex::gpu::ZpdReportRetires;
using SlotState = ZpdQuerySlots::State;

/** Submissions as both backends number them: the open one, or the next, is current. */
struct FakeTimeline {
  GpuCompletionQueue queue;
  u64 current = 1;
  u64 submitted = 0;
  u64 completed = 0;
  bool open = false;
  int awaits = 0;

  void Open() { open = true; }
  void Submit() {
    if (open) {
      submitted = current++;
      open = false;
    }
  }
  u64 RecordedSubmission() const { return open ? current : current - 1; }
  void Complete(u64 submission) {
    completed = std::max(completed, std::min(submission, submitted));
    queue.Retire(completed);
  }
  void Await(u64 submission) {
    ++awaits;
    Complete(submission);
  }
  /** As CommandProcessor::RunOnGpuCompletion. */
  void Run(GpuCompletionQueue::Work work) {
    const u64 submission = RecordedSubmission();
    if (submission <= completed && queue.empty()) {
      work(true);
      return;
    }
    queue.Enqueue(submission, std::move(work));
  }
};

constexpr u32 kBeginAddress = 0x1000;
constexpr u32 kEndAddress = 0x1020;
constexpr u32 kFenceAddress = 0x3000;
constexpr u64 kMarker = 0xFFFFFEED;
constexpr u64 kFake = 1000;

/** A backend adapter like the Vulkan and D3D12 ones, with deferred END results. */
struct AsyncHost {
  ZpdQueryLifecycle& lifecycle;
  FakeTimeline& gpu;
  ZpdQuerySlots slots;
  ZpdReportRetires retires;
  u32 cursor = 0;
  u32 address = 0;
  std::map<u32, u64> running;
  std::map<u32, u64> copied;
  std::map<u32, u64> reports;
  int resolves = 0;
  int host_resets = 0;
  bool misuse = false;

  AsyncHost(ZpdQueryLifecycle& l, FakeTimeline& g, u32 capacity) : lifecycle(l), gpu(g) {
    slots.Reset(capacity);
  }

  bool BeginSubmission() {
    if (!gpu.open) {
      gpu.Open();
      lifecycle.OnSubmissionBegin(*this);
    }
    return true;
  }
  void EndSubmission() {
    if (gpu.open) {
      lifecycle.OnSubmissionEnd(*this);
      gpu.Submit();
    }
  }
  bool OpenSegment(u32& host_index) {
    misuse |= !gpu.open;
    host_index = cursor++ % slots.GetCapacity();
    const u32 index = host_index;
    if (slots.IsPending(index) &&
        !AwaitGpuCompletionsUntil(
            gpu.queue, gpu.open ? gpu.current : 0, [this](u64 s) { gpu.Await(s); },
            [this, index] { return !slots.IsPending(index); })) {
      return false;
    }
    if (slots.TakeForUse(index)) {
      ++host_resets;
    }
    running[index] = 0;
    return true;
  }
  void EndSegment(u32 host_index, bool keep) {
    misuse |= !gpu.open || !running.contains(host_index);
    if (keep) {
      copied[host_index] = running[host_index];
    }
    running.erase(host_index);
  }
  bool RetireLater(std::span<const u32> host_indices) {
    std::vector<u32> indices(host_indices.begin(), host_indices.end());
    const u32 report = address;
    const u64 sequence = retires.Add(report);
    slots.MarkPending(indices);
    gpu.Run([this, indices = std::move(indices), report, sequence](bool completed) {
      u64 samples = 0;
      for (u32 index : indices) {
        samples += copied[index];
      }
      slots.Release(indices, completed);
      if (retires.Finish(report, sequence)) {
        reports[report] = completed ? samples : kFake;
      }
    });
    return true;
  }
  bool Resolve(std::span<const u32>, u64&) {
    ++resolves;
    return false;
  }
  void WriteZero() {
    retires.Supersede(address);
    reports[address] = 0;
  }
  void WriteFake() {
    retires.Supersede(address);
    reports[address] = kFake;
  }
  void WriteResult(u64 samples) {
    retires.Supersede(address);
    reports[address] = samples;
  }
  void OnDisabled(ZpdQueryLifecycle::DisableReason) { misuse = true; }

  /** As the backends' AwaitGpuCompletions. */
  void AwaitAll() {
    AwaitAllGpuCompletions(gpu.queue, [this](u64 s) {
      if (gpu.open && s >= gpu.current) {
        EndSubmission();
      }
      gpu.Await(s);
    });
  }
  /** A fence or another guest memory write from the command stream. */
  void GuestWrite(u32 report, u64 value) {
    AwaitAll();
    reports[report] = value;
  }

  void Draw(u64 samples) {
    for (auto& [index, count] : running) {
      count += samples;
    }
  }
  /** As the backends' ExecuteZpdLifecycleEvent, classifying from the report. */
  void Event(u32 report) {
    bool is_end = reports[report] == kMarker;
    if (is_end && !lifecycle.IsActive() && retires.IsPending(report)) {
      AwaitAll();
      is_end = reports[report] == kMarker;
    }
    address = report;
    lifecycle.OnEvent(*this, is_end, report, true);
  }
  void Begin(u32 report) { Event(report); }
  void End(u32 report) {
    // The guest stores the END marker before issuing the event.
    reports[report] = kMarker;
    Event(report);
  }
};

}  // namespace

REX_TEST_CASE("GPU completion work runs in queue order once its submission completes",
              "[gpu][completion]") {
  GpuCompletionQueue queue;
  std::vector<int> order;
  queue.Enqueue(1, [&](bool completed) { order.push_back(completed ? 1 : -1); });
  queue.Enqueue(3, [&](bool completed) { order.push_back(completed ? 3 : -3); });
  // Lower than the previous item: still runs after it.
  queue.Enqueue(2, [&](bool completed) { order.push_back(completed ? 2 : -2); });
  CHECK(queue.size() == 3);
  CHECK(queue.GetOldestSubmission() == 1);
  CHECK(queue.GetNewestSubmission() == 3);

  CHECK(queue.Retire(0) == 0);
  CHECK(queue.Retire(2) == 1);
  CHECK(order == (std::vector<int>{1}));
  CHECK(queue.Retire(3) == 2);
  CHECK(order == (std::vector<int>{1, 3, 2}));
  CHECK(queue.empty());
  CHECK(queue.GetOldestSubmission() == 0);
}

REX_TEST_CASE("GPU completion work may queue work and never retires recursively",
              "[gpu][completion]") {
  GpuCompletionQueue queue;
  std::vector<int> order;
  queue.Enqueue(1, [&](bool) {
    order.push_back(1);
    CHECK(queue.Retire(10) == 0);
    queue.Enqueue(1, [&](bool) { order.push_back(2); });
  });
  queue.Enqueue(5, [&](bool) { order.push_back(5); });
  CHECK(queue.Retire(1) == 1);
  CHECK(order == (std::vector<int>{1}));
  // The queued work went to the back, after submission 5.
  CHECK(queue.GetNewestSubmission() == 5);
  CHECK(queue.Retire(5) == 2);
  CHECK(order == (std::vector<int>{1, 5, 2}));
}

REX_TEST_CASE("Cancelled GPU completion work runs with completed false, cleared work never runs",
              "[gpu][completion]") {
  GpuCompletionQueue queue;
  int completed_runs = 0;
  int cancelled_runs = 0;
  auto work = [&](bool completed) { ++(completed ? completed_runs : cancelled_runs); };
  queue.Enqueue(1, work);
  queue.Enqueue(2, work);
  CHECK(queue.Cancel() == 2);
  CHECK(cancelled_runs == 2);
  CHECK(completed_runs == 0);
  queue.Enqueue(3, work);
  queue.Clear();
  CHECK(queue.empty());
  CHECK(queue.Retire(100) == 0);
  CHECK(cancelled_runs == 2);
  CHECK(completed_runs == 0);
}

REX_TEST_CASE("Awaiting GPU completions takes the oldest submission and never the open one",
              "[gpu][completion]") {
  FakeTimeline gpu;
  bool flag_a = false;
  bool flag_b = false;
  gpu.Open();
  gpu.Run([&](bool) { flag_a = true; });
  gpu.Submit();
  gpu.Open();
  gpu.Run([&](bool) { flag_b = true; });
  gpu.Submit();
  gpu.Open();
  gpu.Run([](bool) {});
  // Submissions 1 and 2 are submitted, 3 is open.
  const auto await = [&](u64 s) { gpu.Await(s); };
  CHECK(AwaitGpuCompletionsUntil(gpu.queue, gpu.current, await, [&] { return flag_a; }));
  CHECK(gpu.completed == 1);
  CHECK_FALSE(flag_b);
  CHECK(AwaitGpuCompletionsUntil(gpu.queue, gpu.current, await, [&] { return flag_b; }));
  CHECK(gpu.completed == 2);
  CHECK(gpu.awaits == 2);
  // Only the open submission is left.
  CHECK_FALSE(AwaitGpuCompletionsUntil(gpu.queue, gpu.current, await, [] { return false; }));
  CHECK(gpu.awaits == 2);
  // A wait that makes no progress, as on device loss, gives up.
  gpu.Submit();
  CHECK_FALSE(
      AwaitGpuCompletionsUntil(gpu.queue, 0, [&](u64) { ++gpu.awaits; }, [] { return false; }));
  CHECK(gpu.awaits == 3);
}

REX_TEST_CASE("Work for completed submissions runs at once", "[gpu][completion]") {
  FakeTimeline gpu;
  int runs = 0;
  // Nothing submitted yet.
  gpu.Run([&](bool completed) { runs += completed ? 1 : 100; });
  CHECK(runs == 1);
  gpu.Open();
  gpu.Run([&](bool) { ++runs; });
  CHECK(runs == 1);
  gpu.Submit();
  gpu.Complete(1);
  CHECK(runs == 2);
  gpu.Run([&](bool) { ++runs; });
  CHECK(runs == 3);
}

REX_TEST_CASE("ZPD query slots track deferred reads and host resets", "[gpu][occlusion]") {
  ZpdQuerySlots slots;
  slots.Reset(4);
  CHECK(slots.GetCapacity() == 4);
  CHECK_FALSE(slots.TakeForUse(0));
  const u32 indices[] = {0, 1};
  slots.MarkPending(indices);
  slots.MarkPending(indices);
  CHECK(slots.GetPendingCount() == 2);
  CHECK(slots.IsPending(1));
  CHECK_FALSE(slots.IsPending(2));
  CHECK_FALSE(slots.IsPending(99));
  const u32 first[] = {0};
  slots.Release(first, true);
  CHECK(slots.GetState(0) == SlotState::kReset);
  const u32 second[] = {1};
  slots.Release(second, false);
  CHECK(slots.GetState(1) == SlotState::kUsed);
  CHECK(slots.GetPendingCount() == 0);
  CHECK(slots.TakeForUse(0));
  CHECK(slots.GetState(0) == SlotState::kUsed);
  CHECK_FALSE(slots.TakeForUse(0));
  slots.Release(first, true);
  CHECK(slots.GetState(0) == SlotState::kUsed);
  slots.MarkPending(first);
  slots.Reset(4);
  CHECK(slots.GetPendingCount() == 0);
  CHECK(slots.GetState(0) == SlotState::kUsed);
}

REX_TEST_CASE("A later ZPD report write supersedes a pending deferred write", "[gpu][occlusion]") {
  ZpdReportRetires retires;
  const u64 first = retires.Add(kEndAddress);
  const u64 second = retires.Add(kEndAddress);
  const u64 other = retires.Add(kBeginAddress);
  CHECK(retires.GetPendingReports() == 2);
  CHECK_FALSE(retires.Finish(kEndAddress, first));
  CHECK(retires.Finish(kEndAddress, second));
  CHECK_FALSE(retires.Finish(kEndAddress, second));
  retires.Supersede(kBeginAddress);
  CHECK_FALSE(retires.Finish(kBeginAddress, other));
  CHECK(retires.GetPendingReports() == 0);
}

REX_TEST_CASE("A deferred ZPD result is written once its submission completes",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 8);
  host.Begin(kBeginAddress);
  CHECK(host.reports[kBeginAddress] == 0);
  host.Draw(7);
  host.EndSubmission();
  host.BeginSubmission();
  host.Draw(4);
  host.End(kEndAddress);
  CHECK(host.reports[kEndAddress] == kMarker);
  CHECK(host.resolves == 0);
  CHECK(host.slots.GetPendingCount() == 2);
  // Submission 2 holds the last copy: completing 1 is not enough.
  host.EndSubmission();
  gpu.Complete(1);
  CHECK(host.reports[kEndAddress] == kMarker);
  gpu.Complete(2);
  CHECK(host.reports[kEndAddress] == 11);
  CHECK(host.slots.GetPendingCount() == 0);
  CHECK(gpu.queue.empty());
  // The completed slots were reset on the host.
  CHECK(host.slots.GetState(0) == SlotState::kReset);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A pending ZPD slot is reused only after its submission completes",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 4);
  for (u32 i = 0; i < 4; ++i) {
    host.Begin(kBeginAddress + 0x40 * i);
    host.Draw(i + 1);
    host.End(kEndAddress + 0x40 * i);
    host.EndSubmission();
  }
  CHECK(host.slots.GetPendingCount() == 4);
  CHECK(gpu.completed == 0);
  // Slot 0 again: its submission is awaited first, and only that one.
  host.Begin(0x2000);
  CHECK(gpu.awaits == 1);
  CHECK(gpu.completed == 1);
  CHECK(host.reports[kEndAddress] == 1);
  CHECK(host.reports[kEndAddress + 0x40] == kMarker);
  CHECK(host.host_resets == 1);
  host.Draw(9);
  host.End(0x2020);
  host.EndSubmission();
  gpu.Complete(gpu.submitted);
  CHECK(host.reports[kEndAddress + 0xC0] == 4);
  CHECK(host.reports[0x2020] == 9);
  CHECK(host.slots.GetPendingCount() == 0);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A pending ZPD slot in the open submission makes the query fall back",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 4);
  for (u32 i = 0; i < 4; ++i) {
    host.Begin(kBeginAddress + 0x40 * i);
    host.Draw(1);
    host.End(kEndAddress + 0x40 * i);
  }
  host.Begin(0x2000);
  CHECK(gpu.awaits == 0);
  CHECK(lifecycle.IsLossy());
  host.End(0x2020);
  CHECK(host.reports[0x2020] == kFake);
  CHECK_FALSE(lifecycle.IsDisabled());
  host.EndSubmission();
  gpu.Complete(1);
  CHECK(host.reports[kEndAddress + 0xC0] == 1);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A BEGIN at a report whose result is pending is not taken for an END",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 8);
  host.Begin(kBeginAddress);
  host.Draw(3);
  host.End(kEndAddress);
  // The next query's BEGIN reuses the END block before the result completes; the block still
  // holds the stale marker.
  host.Begin(kEndAddress);
  CHECK(gpu.awaits == 1);
  CHECK(lifecycle.IsActive());
  CHECK(lifecycle.GetStats().unpaired_ends == 0);
  CHECK(lifecycle.GetStats().begins == 2);
  CHECK(host.reports[kEndAddress] == 0);
  CHECK_FALSE(host.retires.IsPending(kEndAddress));
  host.Draw(6);
  host.End(kEndAddress + 0x40);
  host.EndSubmission();
  gpu.Complete(gpu.submitted);
  CHECK(host.reports[kEndAddress + 0x40] == 6);
  CHECK(host.reports[kEndAddress] == 0);
  CHECK(host.slots.GetPendingCount() == 0);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("An END at a report whose earlier result is pending ends the active query",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 8);
  host.Begin(kBeginAddress);
  host.Draw(3);
  host.End(kEndAddress);
  // The same query again, its END marker stored before the first result completes.
  host.Begin(kBeginAddress);
  host.Draw(4);
  host.End(kEndAddress);
  CHECK(gpu.awaits == 0);
  CHECK(lifecycle.GetStats().ends == 2);
  CHECK(lifecycle.GetStats().deferred_ends == 2);
  CHECK(host.reports[kEndAddress] == kMarker);
  host.EndSubmission();
  gpu.Complete(gpu.submitted);
  // The first result is superseded by the second.
  CHECK(host.reports[kEndAddress] == 4);
  CHECK(host.slots.GetPendingCount() == 0);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A cancelled deferred ZPD result gets the fake count",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 8);
  host.Begin(kBeginAddress);
  host.Draw(3);
  host.End(kEndAddress);
  host.EndSubmission();
  CHECK(gpu.queue.Cancel() == 1);
  CHECK(host.reports[kEndAddress] == kFake);
  CHECK(host.slots.GetPendingCount() == 0);
  CHECK(host.slots.GetState(0) == SlotState::kUsed);
}

REX_TEST_CASE("Awaiting all GPU completions awaits the newest and cancels what is left",
              "[gpu][completion]") {
  GpuCompletionQueue queue;
  int completed_runs = 0;
  int cancelled_runs = 0;
  auto work = [&](bool completed) { ++(completed ? completed_runs : cancelled_runs); };
  queue.Enqueue(1, work);
  queue.Enqueue(2, work);
  u64 awaited = 0;
  int awaits = 0;
  // The wait only reaches submission 1, as when it fails.
  AwaitAllGpuCompletions(queue, [&](u64 submission) {
    ++awaits;
    awaited = submission;
    queue.Retire(1);
  });
  CHECK(awaits == 1);
  CHECK(awaited == 2);
  CHECK(completed_runs == 1);
  CHECK(cancelled_runs == 1);
  CHECK(queue.empty());
  AwaitAllGpuCompletions(queue, [&](u64) { ++awaits; });
  CHECK(awaits == 1);
}

REX_TEST_CASE("A guest write after a deferred ZPD END lands after its result",
              "[gpu][occlusion][completion]") {
  ZpdQueryLifecycle lifecycle;
  FakeTimeline gpu;
  AsyncHost host(lifecycle, gpu, 8);
  host.Begin(kBeginAddress);
  host.Draw(5);
  host.End(kEndAddress);
  CHECK(host.reports[kEndAddress] == kMarker);
  REQUIRE(gpu.open);
  // The fence ends the open submission holding the copy and waits for it.
  host.GuestWrite(kFenceAddress, 1);
  CHECK(host.reports[kEndAddress] == 5);
  CHECK(host.reports[kFenceAddress] == 1);
  CHECK_FALSE(gpu.open);
  CHECK(gpu.queue.empty());
  CHECK(host.slots.GetPendingCount() == 0);
  // Nothing pending: no wait.
  const int awaits = gpu.awaits;
  host.GuestWrite(kFenceAddress, 2);
  CHECK(gpu.awaits == awaits);
  CHECK_FALSE(host.misuse);
}
