/**
 * @file        tests/unit/gpu/zpd_pass_segments_test.cpp
 * @brief       ZPD query segments kept inside render passes, on a fake Vulkan command stream.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <map>
#include <span>
#include <utility>
#include <vector>

#include "gpu/xenos/zpd_pass_segments.h"
#include "gpu/xenos/zpd_query_lifecycle.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::ForEachZpdSlotRun;
using rex::gpu::ZpdQueryLifecycle;
using rex::gpu::ZpdResetSlotPool;
using rex::gpu::ZpdSegmentCopies;

constexpr u32 kBeginAddress = 0x1000;
constexpr u32 kEndAddress = 0x1020;

/**
 * A command stream with the Vulkan query rules, driven like the Vulkan command processor's ZPD
 * adapter: a query begun inside a render pass ends in it, one begun outside ends outside, resets
 * and copies happen outside render passes, and a slot is reset before it begins.
 */
struct FakeVulkan {
  struct Slot {
    bool reset = false;
    bool active = false;
    bool ended = false;
    int pass = -1;
    u64 samples = 0;
  };

  ZpdQueryLifecycle lifecycle;
  ZpdResetSlotPool reset_slots;
  ZpdSegmentCopies copies;
  u32 capacity;
  u32 cursor = 0;
  std::vector<Slot> slots;
  std::map<u32, u64> readback;

  bool in_pass_setting = true;
  bool defer = true;
  bool in_pass_query = false;
  bool segment_in_pass = false;
  bool pass_beginning = false;
  bool submission_open = false;
  bool in_pass = false;
  bool guest_pass = false;
  int pass = 0;
  int current_target = -1;
  u32 passes_begun = 0;
  u32 submissions = 0;
  u32 splits = 0;
  u32 copies_before_reuse = 0;
  bool misuse = false;
  std::vector<bool> retiring;

  // Deferred END reports, written when the submission that copied them completes.
  struct Pending {
    std::vector<u32> indices;
    u32 address;
  };
  std::vector<Pending> pending;
  std::map<u32, u64> reports;

  explicit FakeVulkan(u32 slot_count = 1024)
      : capacity(slot_count), slots(slot_count), retiring(slot_count) {
    reset_slots.Reset(capacity);
    copies.Reset(capacity);
  }

  // Commands.
  void CmdReset(u32 first, u32 count) {
    misuse |= in_pass;
    for (u32 i = first; i < first + count; ++i) {
      misuse |= slots[i].active || copies.Contains(i) || retiring[i];
      slots[i] = {};
      slots[i].reset = true;
    }
  }
  void CmdBegin(u32 index) {
    for (const Slot& slot : slots) {
      misuse |= slot.active;
    }
    misuse |= !slots[index].reset;
    slots[index].reset = false;
    slots[index].active = true;
    slots[index].pass = in_pass ? pass : -1;
  }
  void CmdEnd(u32 index) {
    Slot& slot = slots[index];
    misuse |= !slot.active;
    misuse |= slot.pass >= 0 ? (!in_pass || slot.pass != pass) : in_pass;
    slot.active = false;
    slot.ended = true;
  }
  void CmdCopy(u32 first, u32 count) {
    misuse |= in_pass;
    for (u32 i = first; i < first + count; ++i) {
      misuse |= !slots[i].ended;
      readback[i] = slots[i].samples;
    }
  }

  bool Acquire(u32& index, bool& reset_on_host) {
    index = cursor++ % capacity;
    reset_slots.Forget(index);
    if (copies.Contains(index)) {
      ++copies_before_reuse;
      EndPass();
      FlushCopies();
    }
    reset_on_host = false;
    // A deferred result in the open submission still reads the slot.
    return !retiring[index];
  }

  void FlushCopies() {
    copies.Flush([this](u32 first, u32 count) { CmdCopy(first, count); });
  }

  void Prepare() {
    if (in_pass || !lifecycle.GetStats().begins || !in_pass_setting) {
      return;
    }
    std::vector<u32> to_reset;
    for (u32 count = reset_slots.RefillCount(); count; --count) {
      u32 index = 0;
      bool reset_on_host = false;
      if (!Acquire(index, reset_on_host)) {
        break;
      }
      reset_slots.Add(index);
      to_reset.push_back(index);
    }
    ForEachZpdSlotRun(to_reset, [this](u32 first, u32 count) { CmdReset(first, count); });
  }

  bool OpenPassSegment(u32& host_index) {
    host_index = ZpdQueryLifecycle::kNoSegment;
    if (!guest_pass) {
      return true;
    }
    u32 index = 0;
    if (!reset_slots.Take(index)) {
      if (pass_beginning) {
        return false;
      }
      reset_slots.Grow();
      EndPass();
      return true;
    }
    CmdBegin(index);
    segment_in_pass = true;
    host_index = index;
    return true;
  }

  // ZpdQueryLifecycle host.
  bool BeginSubmission() {
    if (!submission_open) {
      submission_open = true;
      in_pass = false;
      guest_pass = false;
      current_target = -1;
      lifecycle.OnSubmissionBegin(*this);
    }
    return true;
  }
  bool OpenSegment(u32& host_index) {
    if (!submission_open) {
      return false;
    }
    if (in_pass_query) {
      return OpenPassSegment(host_index);
    }
    bool reset_on_host = false;
    if (!Acquire(host_index, reset_on_host)) {
      return false;
    }
    EndPass();
    CmdReset(host_index, 1);
    CmdBegin(host_index);
    return true;
  }
  void EndSegment(u32 host_index, bool keep) {
    if (segment_in_pass) {
      misuse |= !in_pass;
      segment_in_pass = false;
      CmdEnd(host_index);
      if (keep) {
        copies.Add(host_index);
      }
      return;
    }
    EndPass();
    CmdEnd(host_index);
    if (keep) {
      CmdCopy(host_index, 1);
    }
  }
  bool RetireLater(std::span<const u32> host_indices) {
    if (!defer) {
      return false;
    }
    pending.push_back({{host_indices.begin(), host_indices.end()}, kEndAddress});
    for (u32 index : host_indices) {
      retiring[index] = true;
    }
    return true;
  }
  bool Resolve(std::span<const u32> host_indices, u64& host_samples) {
    EndSubmission();
    host_samples = Sum(host_indices);
    return true;
  }
  void WriteZero() {}
  void WriteFake() { reports[kEndAddress] = ~u64(0); }
  void WriteResult(u64 host_samples) { reports[kEndAddress] = host_samples; }
  void OnDisabled(ZpdQueryLifecycle::DisableReason) {}

  u64 Sum(std::span<const u32> indices) {
    u64 sum = 0;
    for (u32 index : indices) {
      misuse |= !readback.contains(index);
      sum += readback[index];
    }
    return sum;
  }

  // Command processor.
  void EndPass() {
    if (!in_pass) {
      return;
    }
    if (segment_in_pass) {
      lifecycle.OnPassEnd(*this);
      segment_in_pass = false;
    }
    in_pass = false;
    guest_pass = false;
    current_target = -1;
  }
  void EnterPass(int target, bool guest = true) {
    BeginSubmission();
    if (in_pass && current_target == target && guest_pass == guest) {
      return;
    }
    EndPass();
    if (guest) {
      LeaveIfExhausted();
      Prepare();
    }
    in_pass = true;
    guest_pass = guest;
    current_target = target;
    ++pass;
    ++passes_begun;
    if (guest && in_pass_query && lifecycle.IsActive()) {
      pass_beginning = true;
      lifecycle.OnPassBegin(*this);
      pass_beginning = false;
    }
  }
  void LeaveIfExhausted() {
    if (in_pass || !in_pass_query || !lifecycle.PassSegmentsExhausted()) {
      return;
    }
    in_pass_query = false;
    lifecycle.CountPassFallback();
    lifecycle.OnSubmissionBegin(*this);
  }
  void Draw(int target, u64 samples, bool guest = true) {
    EnterPass(target, guest);
    misuse |= !in_pass;
    for (Slot& slot : slots) {
      if (slot.active) {
        slot.samples += samples;
      }
    }
  }
  void EndSubmission() {
    if (!submission_open) {
      return;
    }
    const bool in_pass_split = in_pass_query && lifecycle.IsMeasuring();
    EndPass();
    if (lifecycle.OnSubmissionEnd(*this) || in_pass_split) {
      ++splits;
    }
    FlushCopies();
    submission_open = false;
    ++submissions;
    // Completes at once: deferred reports land.
    for (const Pending& p : pending) {
      reports[p.address] = Sum(p.indices);
      for (u32 index : p.indices) {
        retiring[index] = false;
      }
    }
    pending.clear();
  }
  void Event(bool is_end) {
    BeginSubmission();
    if (!is_end) {
      in_pass_query = in_pass_setting;
      lifecycle.SetSegmentLimit(in_pass_query ? ZpdQueryLifecycle::kMaxPassSegments
                                              : ZpdQueryLifecycle::kMaxSegments);
    }
    lifecycle.OnEvent(*this, is_end, is_end ? kEndAddress : kBeginAddress, true);
  }
};

}  // namespace

REX_TEST_CASE("ZPD slot runs coalesce consecutive slots", "[gpu][occlusion]") {
  std::vector<u32> indices = {7, 3, 4, 9, 5, 4, 10, 0};
  std::vector<std::pair<u32, u32>> runs;
  ForEachZpdSlotRun(indices, [&](u32 first, u32 count) { runs.emplace_back(first, count); });
  CHECK(runs == std::vector<std::pair<u32, u32>>{{0, 1}, {3, 3}, {7, 1}, {9, 2}});
  std::vector<u32> none;
  ForEachZpdSlotRun(none, [&](u32, u32) { FAIL("no runs"); });
}

REX_TEST_CASE("The ZPD reset slot pool refills at half and grows to a cap", "[gpu][occlusion]") {
  ZpdResetSlotPool pool;
  pool.Reset(1024);
  CHECK(pool.RefillCount() == ZpdResetSlotPool::kMinBatch);
  for (u32 i = 0; i < ZpdResetSlotPool::kMinBatch; ++i) {
    pool.Add(100 + i);
  }
  pool.Add(100);
  CHECK(pool.size() == ZpdResetSlotPool::kMinBatch);
  CHECK(pool.RefillCount() == 0);
  u32 index = 0;
  REQUIRE(pool.Take(index));
  CHECK(index == 100);
  pool.Forget(101);
  CHECK_FALSE(pool.Contains(101));
  REQUIRE(pool.Take(index));
  CHECK(index == 102);
  CHECK(pool.size() == ZpdResetSlotPool::kMinBatch - 3);
  CHECK(pool.RefillCount() == 0);
  REQUIRE(pool.Take(index));
  CHECK(pool.RefillCount() == 4);
  for (int i = 0; i < 10; ++i) {
    pool.Grow();
  }
  CHECK(pool.GetBatch() == ZpdResetSlotPool::kMaxBatch);
  pool.Reset(1024);
  CHECK(pool.size() == 0);
  CHECK(pool.GetBatch() == ZpdResetSlotPool::kMinBatch);
  CHECK_FALSE(pool.Take(index));
}

REX_TEST_CASE("ZPD segment copies flush as runs once", "[gpu][occlusion]") {
  ZpdSegmentCopies copies;
  copies.Reset(64);
  copies.Add(5);
  copies.Add(6);
  copies.Add(6);
  copies.Add(9);
  CHECK(copies.size() == 3);
  CHECK(copies.Contains(6));
  std::vector<std::pair<u32, u32>> runs;
  copies.Flush([&](u32 first, u32 count) { runs.emplace_back(first, count); });
  CHECK(runs == std::vector<std::pair<u32, u32>>{{5, 2}, {9, 1}});
  CHECK(copies.empty());
  CHECK_FALSE(copies.Contains(6));
}

REX_TEST_CASE("Back-to-back ZPD queries stay inside one render pass once the pool has grown",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  // Frame 1 warms the pool: the first BEGIN has no reset slot and ends the pass once.
  u32 per_frame_passes[3] = {};
  for (int frame = 0; frame < 3; ++frame) {
    const u32 passes_before = vk.passes_begun;
    vk.Draw(0, 1000);
    for (u32 q = 0; q < 12; ++q) {
      vk.Event(false);
      vk.Draw(0, 10 + q);
      vk.Event(true);
      vk.Draw(0, 1000);
    }
    vk.EndSubmission();
    per_frame_passes[frame] = vk.passes_begun - passes_before;
  }
  CHECK(per_frame_passes[0] > 1);
  CHECK(per_frame_passes[2] == 1);
  CHECK(vk.reports[kEndAddress] == 10 + 11);
  CHECK(vk.lifecycle.GetStats().deferred_ends == 36);
  CHECK(vk.lifecycle.GetStats().fallbacks == 0);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("Without in-pass segments each ZPD report ends the render pass", "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.in_pass_setting = false;
  vk.Draw(0, 1000);
  for (u32 q = 0; q < 4; ++q) {
    vk.Event(false);
    vk.Draw(0, 7);
    vk.Event(true);
    vk.Draw(0, 1000);
  }
  vk.EndSubmission();
  // Begin and end each break the pass: 1 + 2 per query.
  CHECK(vk.passes_begun == 9);
  CHECK(vk.reports[kEndAddress] == 7);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("An in-pass ZPD query sums guest passes and submissions and skips transfers",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  // Warm the pool.
  vk.Draw(0, 1);
  vk.Event(false);
  vk.Event(true);
  vk.EndSubmission();

  vk.Draw(0, 1);
  vk.Event(false);
  vk.Draw(0, 5);
  vk.Draw(1, 6);
  vk.Draw(2, 1000, false);
  vk.Draw(1, 7);
  vk.EndSubmission();
  vk.Draw(3, 8);
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 5 + 6 + 7 + 8);
  CHECK(vk.splits == 1);
  CHECK(vk.lifecycle.GetStats().pass_segments >= 3);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("An in-pass ZPD query begun outside a pass opens with the next guest pass",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.Draw(0, 1);
  vk.Event(false);
  vk.Event(true);
  vk.EndSubmission();

  vk.Event(false);
  CHECK(vk.lifecycle.IsActive());
  CHECK_FALSE(vk.lifecycle.HasOpenSegment());
  vk.Draw(0, 9);
  CHECK(vk.lifecycle.HasOpenSegment());
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 9);

  // No guest pass between BEGIN and END: nothing was drawn, so 0 samples, not the fake count.
  vk.Event(false);
  vk.Draw(1, 1000, false);
  vk.Event(true);
  CHECK(vk.reports[kEndAddress] == 0);
  // The warm-up query also saw no guest pass after its BEGIN ended the pass.
  CHECK(vk.lifecycle.GetStats().empty_ends == 2);
  CHECK(vk.lifecycle.GetStats().fallbacks == 0);
  vk.EndSubmission();
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("An empty pool ends the render pass once and grows the batch", "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.Draw(0, 1);
  vk.Event(false);
  CHECK_FALSE(vk.in_pass);
  CHECK(vk.reset_slots.GetBatch() == 2 * ZpdResetSlotPool::kMinBatch);
  vk.Draw(0, 4);
  CHECK(vk.lifecycle.HasOpenSegment());
  CHECK(vk.reset_slots.size() == 2 * ZpdResetSlotPool::kMinBatch - 1);
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 4);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("A restarted or abandoned in-pass ZPD query ends inside its pass",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.Draw(0, 1);
  vk.Event(false);
  vk.Event(true);
  vk.EndSubmission();

  vk.Draw(0, 1);
  vk.Event(false);
  vk.Draw(0, 3);
  vk.Event(false);
  CHECK(vk.lifecycle.GetStats().restarts == 1);
  vk.Draw(0, 4);
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 4);

  vk.Draw(0, 1);
  vk.Event(false);
  vk.Draw(0, 2);
  vk.lifecycle.Abandon(vk);
  CHECK_FALSE(vk.lifecycle.IsActive());
  CHECK_FALSE(vk.segment_in_pass);
  vk.Draw(0, 2);
  vk.EndSubmission();
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("A ZPD slot ring that runs out falls back without breaking the command stream",
              "[gpu][occlusion]") {
  // A small ring wraps inside one submission while deferred results pin its slots.
  FakeVulkan vk(24);
  for (int q = 0; q < 40; ++q) {
    vk.Event(false);
    vk.Draw(q % 2, 2 + q);
    vk.Draw((q + 1) % 2, 1);
    vk.Event(true);
  }
  vk.EndSubmission();
  const ZpdQueryLifecycle::Stats& stats = vk.lifecycle.GetStats();
  INFO("copies before reuse " << vk.copies_before_reuse << ", lossy " << stats.lossy_ends);
  CHECK(stats.lossy_ends > 0);
  CHECK(stats.deferred_ends > 0);
  CHECK(stats.ends == 40);
  CHECK(vk.copies_before_reuse > 0);
  CHECK_FALSE(vk.lifecycle.IsDisabled());
  CHECK_FALSE(vk.misuse);

  // The next submission has its slots back.
  vk.Draw(0, 1);
  vk.Event(false);
  vk.Draw(0, 5);
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 5);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("A query whose segments were deferred but never opened is not lossy",
              "[gpu][occlusion]") {
  // Lifecycle-level: a host may leave OpenSegment's index unset.
  struct DeferHost {
    u64 result = ~u64(0);
    bool fake = false;
    bool BeginSubmission() { return true; }
    bool OpenSegment(u32& host_index) {
      host_index = ZpdQueryLifecycle::kNoSegment;
      return true;
    }
    void EndSegment(u32, bool) { FAIL("no segment"); }
    bool RetireLater(std::span<const u32>) { return false; }
    bool Resolve(std::span<const u32>, u64&) { return false; }
    void WriteZero() {}
    void WriteFake() { fake = true; }
    void WriteResult(u64 samples) { result = samples; }
    void OnDisabled(ZpdQueryLifecycle::DisableReason) {}
  } host;
  ZpdQueryLifecycle lifecycle;
  lifecycle.OnEvent(host, false, kBeginAddress, true);
  CHECK(lifecycle.IsMeasuring());
  CHECK_FALSE(lifecycle.HasOpenSegment());
  CHECK_FALSE(lifecycle.OnPassEnd(host));
  lifecycle.OnEvent(host, true, kEndAddress, true);
  CHECK(host.result == 0);
  CHECK_FALSE(host.fake);
  CHECK_FALSE(lifecycle.IsDisabled());
}

REX_TEST_CASE("An in-pass ZPD query past its pass budget spans the remaining passes",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.Draw(0, 1);
  vk.Event(false);
  vk.Event(true);
  vk.EndSubmission();

  vk.Event(false);
  u64 expected = 0;
  // Every draw switches the target, so each guest pass closes a segment.
  for (u32 i = 0; i < 300; ++i) {
    vk.Draw(static_cast<int>(i % 2), i + 1);
    expected += i + 1;
  }
  CHECK(vk.lifecycle.GetStats().pass_fallbacks == 1);
  CHECK_FALSE(vk.lifecycle.IsLossy());
  CHECK(vk.lifecycle.GetClosedSegments().size() == ZpdQueryLifecycle::kPassSegmentBudget);
  // The rest spans submissions as with in-pass segments off.
  for (u32 i = 0; i < 10; ++i) {
    vk.EndSubmission();
    vk.Draw(0, 3);
    expected += 3;
  }
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == expected);
  CHECK(vk.lifecycle.GetStats().lossy_ends == 0);
  CHECK_FALSE(vk.misuse);

  // The next query starts in passes again.
  vk.Event(false);
  CHECK(vk.in_pass_query);
  vk.Draw(1, 4);
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.reports[kEndAddress] == 4);
  CHECK(vk.lifecycle.GetStats().pass_fallbacks == 1);
  CHECK_FALSE(vk.misuse);
}

REX_TEST_CASE("Without in-pass segments a ZPD query still falls back past 64 splits",
              "[gpu][occlusion]") {
  FakeVulkan vk;
  vk.in_pass_setting = false;
  vk.Event(false);
  for (u32 i = 0; i < ZpdQueryLifecycle::kMaxSegments + 1; ++i) {
    vk.Draw(0, 1);
    vk.EndSubmission();
  }
  vk.Event(true);
  vk.EndSubmission();
  CHECK(vk.lifecycle.GetStats().lossy_ends == 1);
  CHECK(vk.reports[kEndAddress] == ~u64(0));
  CHECK_FALSE(vk.misuse);
}
