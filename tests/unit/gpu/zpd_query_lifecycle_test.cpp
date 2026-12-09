/**
 * @file        tests/unit/gpu/zpd_query_lifecycle_test.cpp
 * @brief       Host occlusion query lifecycle for guest ZPD reports.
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
#include <vector>

#include "gpu/xenos/zpd_query_lifecycle.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::ZpdQueryLifecycle;
using DisableReason = ZpdQueryLifecycle::DisableReason;

constexpr u32 kBeginAddress = 0x1000;
constexpr u32 kEndAddress = 0x1020;

enum class Write : rex::u8 { kNone, kZero, kFake, kResult };

/** A backend that counts samples per open host query and checks submission rules. */
struct FakeHost {
  ZpdQueryLifecycle& lifecycle;
  bool submission_open = false;
  bool fail_begin_submission = false;
  bool fail_open = false;
  bool fail_resolve = false;
  bool defer = false;
  u32 next_index = 0;
  std::map<u32, u64> running;
  std::map<u32, u64> copied;
  std::vector<u32> resolved;
  std::vector<std::vector<u32>> deferred;
  Write last_write = Write::kNone;
  u64 last_result = 0;
  int disabled_calls = 0;
  DisableReason last_reason = DisableReason::kNone;
  bool misuse = false;

  explicit FakeHost(ZpdQueryLifecycle& l) : lifecycle(l) {}

  bool BeginSubmission() {
    if (fail_begin_submission) {
      return false;
    }
    if (!submission_open) {
      submission_open = true;
      lifecycle.OnSubmissionBegin(*this);
    }
    return true;
  }
  bool OpenSegment(u32& host_index) {
    misuse |= !submission_open;
    if (fail_open) {
      return false;
    }
    host_index = next_index++;
    running[host_index] = 0;
    return true;
  }
  void EndSegment(u32 host_index, bool keep) {
    misuse |= !submission_open || !running.contains(host_index);
    if (keep) {
      copied[host_index] = running[host_index];
    }
    running.erase(host_index);
  }
  bool RetireLater(std::span<const u32> host_indices) {
    if (!defer) {
      return false;
    }
    for (u32 index : host_indices) {
      misuse |= !copied.contains(index);
    }
    deferred.emplace_back(host_indices.begin(), host_indices.end());
    return true;
  }
  bool Resolve(std::span<const u32> host_indices, u64& host_samples) {
    resolved.assign(host_indices.begin(), host_indices.end());
    if (fail_resolve) {
      return false;
    }
    submission_open = false;
    host_samples = 0;
    for (u32 index : host_indices) {
      misuse |= !copied.contains(index);
      host_samples += copied[index];
    }
    return true;
  }
  void WriteZero() { last_write = Write::kZero; }
  void WriteFake() { last_write = Write::kFake; }
  void WriteResult(u64 host_samples) {
    last_write = Write::kResult;
    last_result = host_samples;
  }
  void OnDisabled(DisableReason reason) {
    ++disabled_calls;
    last_reason = reason;
  }

  void Draw(u64 samples) {
    for (auto& [index, count] : running) {
      count += samples;
    }
  }
  void EndSubmission() {
    if (submission_open) {
      lifecycle.OnSubmissionEnd(*this);
      submission_open = false;
    }
  }
  void Event(bool is_end, u32 address, bool host_queries = true) {
    lifecycle.OnEvent(*this, is_end, address, host_queries);
  }
};

}  // namespace

REX_TEST_CASE("A ZPD END at another address than BEGIN gets the host count", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  CHECK(host.last_write == Write::kZero);
  CHECK(lifecycle.IsActive());
  CHECK(lifecycle.GetBeginAddress() == kBeginAddress);
  host.Draw(42);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kResult);
  CHECK(host.last_result == 42);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK_FALSE(lifecycle.IsDisabled());
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A ZPD query spanning submissions sums its segments", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  host.Draw(10);
  host.EndSubmission();
  CHECK(lifecycle.IsActive());
  CHECK_FALSE(lifecycle.HasOpenSegment());
  // Samples between submissions belong to no query.
  host.Draw(1000);
  REQUIRE(host.BeginSubmission());
  CHECK(lifecycle.HasOpenSegment());
  host.Draw(5);
  host.EndSubmission();
  REQUIRE(host.BeginSubmission());
  host.Draw(7);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kResult);
  CHECK(host.last_result == 22);
  CHECK(host.resolved.size() == 3);
  CHECK(lifecycle.GetStats().splits == 2);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A submission end without an active ZPD query splits nothing", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  REQUIRE(host.BeginSubmission());
  CHECK_FALSE(lifecycle.OnSubmissionEnd(host));
  CHECK_FALSE(lifecycle.HasOpenSegment());
  CHECK(host.next_index == 0);
}

REX_TEST_CASE("An unpaired ZPD END falls back without disabling host queries", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(lifecycle.GetStats().unpaired_ends == 1);
  CHECK_FALSE(lifecycle.IsDisabled());
  host.Event(false, kBeginAddress);
  host.Draw(3);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kResult);
  CHECK(host.last_result == 3);
}

REX_TEST_CASE("A ZPD BEGIN during a query restarts it", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  host.Draw(100);
  host.Event(false, kBeginAddress + 0x40);
  CHECK(lifecycle.GetStats().restarts == 1);
  CHECK(lifecycle.GetBeginAddress() == kBeginAddress + 0x40);
  CHECK(host.running.size() == 1);
  // The dropped segment's result is not copied.
  CHECK(host.copied.empty());
  host.Draw(8);
  host.Event(true, kEndAddress);
  CHECK(host.last_result == 8);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("Turning host ZPD queries off drops the active query until they return",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  host.Draw(9);
  host.Event(true, kEndAddress, false);
  CHECK(host.last_write == Write::kFake);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK(host.running.empty());
  host.Event(false, kBeginAddress, false);
  CHECK(host.last_write == Write::kZero);
  CHECK_FALSE(lifecycle.IsActive());
  // Not sticky.
  CHECK_FALSE(lifecycle.IsDisabled());
  host.Event(false, kBeginAddress);
  host.Draw(4);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kResult);
  CHECK(host.last_result == 4);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A ZPD readback failure disables host queries for the session", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.fail_resolve = true;
  host.Event(false, kBeginAddress);
  host.Draw(5);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(lifecycle.IsDisabled());
  CHECK(lifecycle.GetDisableReason() == DisableReason::kReadback);
  CHECK(host.disabled_calls == 1);
  host.fail_resolve = false;
  const u32 indices_used = host.next_index;
  host.Event(false, kBeginAddress);
  CHECK(host.last_write == Write::kZero);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(host.next_index == indices_used);
  CHECK(host.disabled_calls == 1);
  lifecycle.Reset();
  CHECK_FALSE(lifecycle.IsDisabled());
}

REX_TEST_CASE("A ZPD BEGIN that cannot open a submission disables host queries",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.fail_begin_submission = true;
  host.Event(false, kBeginAddress);
  CHECK(host.last_write == Write::kZero);
  CHECK(lifecycle.GetDisableReason() == DisableReason::kSubmission);
  CHECK_FALSE(lifecycle.IsActive());
}

REX_TEST_CASE("A ZPD query whose segment cannot open falls back at its END", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  host.Draw(6);
  host.EndSubmission();
  host.fail_open = true;
  REQUIRE(host.BeginSubmission());
  CHECK(lifecycle.IsLossy());
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(lifecycle.GetStats().lossy_ends == 1);
  CHECK_FALSE(lifecycle.IsDisabled());
  host.fail_open = false;
  host.Event(false, kBeginAddress);
  host.Draw(2);
  host.Event(true, kEndAddress);
  CHECK(host.last_result == 2);
}

REX_TEST_CASE("A ZPD query with too many segments falls back at its END", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.Event(false, kBeginAddress);
  for (u32 i = 0; i < ZpdQueryLifecycle::kMaxSegments + 4; ++i) {
    host.Draw(1);
    host.EndSubmission();
    REQUIRE(host.BeginSubmission());
  }
  CHECK(lifecycle.IsLossy());
  CHECK(lifecycle.GetClosedSegments().size() == ZpdQueryLifecycle::kMaxSegments);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("The ZPD END marker is found in ZPass or ZFail", "[gpu][occlusion]") {
  rex::xenos::DepthSampleCounts counts{};
  CHECK_FALSE(rex::gpu::IsZpdEndReport(counts));
  counts.ZPass_A = rex::gpu::kZpdReportEndMarker;
  CHECK(rex::gpu::IsZpdEndReport(counts));
  counts = {};
  counts.ZPass_B = rex::gpu::kZpdReportEndMarker;
  CHECK(rex::gpu::IsZpdEndReport(counts));
  counts = {};
  counts.ZFail_A = rex::gpu::kZpdReportEndMarker;
  CHECK(rex::gpu::IsZpdEndReport(counts));
  counts = {};
  counts.ZFail_B = rex::gpu::kZpdReportEndMarker;
  CHECK(rex::gpu::IsZpdEndReport(counts));
  counts = {};
  // The marker as a host value is not the guest's big-endian store.
  counts.ZPass_A = 0xFFFFFEEDu;
  CHECK_FALSE(rex::gpu::IsZpdEndReport(counts));
}

REX_TEST_CASE("A deferred ZPD END leaves its report for the retire", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginAddress);
  host.Draw(10);
  host.EndSubmission();
  host.BeginSubmission();
  host.Draw(5);
  host.last_write = Write::kNone;
  host.Event(true, kEndAddress);
  // Neither resolved nor written now: the END marker stays in the report.
  CHECK(host.last_write == Write::kNone);
  CHECK(host.resolved.empty());
  REQUIRE(host.deferred.size() == 1);
  CHECK(host.deferred[0] == (std::vector<u32>{0, 1}));
  CHECK(host.copied[0] == 10);
  CHECK(host.copied[1] == 5);
  CHECK(lifecycle.GetStats().deferred_ends == 1);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A lossy ZPD END falls back instead of deferring", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  FakeHost host(lifecycle);
  host.defer = true;
  host.fail_open = true;
  host.Event(false, kBeginAddress);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK(host.deferred.empty());
  CHECK(lifecycle.GetStats().deferred_ends == 0);
}

REX_TEST_CASE("A ZPD query keeps more segments only when the host raises its limit",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  CHECK(lifecycle.GetSegmentLimit() == ZpdQueryLifecycle::kMaxSegments);
  lifecycle.SetSegmentLimit(1);
  CHECK(lifecycle.GetSegmentLimit() == ZpdQueryLifecycle::kMaxSegments);
  lifecycle.SetSegmentLimit(~u32(0));
  CHECK(lifecycle.GetSegmentLimit() == ZpdQueryLifecycle::kMaxPassSegments);

  FakeHost host(lifecycle);
  // Raised: every segment up to the limit is counted.
  host.Event(false, kBeginAddress);
  for (u32 i = 0; i + 1 < ZpdQueryLifecycle::kMaxPassSegments; ++i) {
    host.Draw(1);
    host.EndSubmission();
    REQUIRE(host.BeginSubmission());
  }
  CHECK_FALSE(lifecycle.IsLossy());
  host.Draw(1);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kResult);
  CHECK(host.last_result == ZpdQueryLifecycle::kMaxPassSegments);
  CHECK(host.resolved.size() == ZpdQueryLifecycle::kMaxPassSegments);

  // One more segment than the raised limit falls back.
  REQUIRE(host.BeginSubmission());
  host.Event(false, kBeginAddress);
  for (u32 i = 0; i < ZpdQueryLifecycle::kMaxPassSegments; ++i) {
    host.Draw(1);
    host.EndSubmission();
    REQUIRE(host.BeginSubmission());
  }
  CHECK(lifecycle.IsLossy());
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);

  // Lowered again, a query splitting past kMaxSegments falls back as before.
  lifecycle.SetSegmentLimit(ZpdQueryLifecycle::kMaxSegments);
  REQUIRE(host.BeginSubmission());
  host.Event(false, kBeginAddress);
  for (u32 i = 0; i < ZpdQueryLifecycle::kMaxSegments + 1; ++i) {
    host.Draw(1);
    host.EndSubmission();
    REQUIRE(host.BeginSubmission());
  }
  CHECK(lifecycle.IsLossy());
  CHECK(lifecycle.GetClosedSegments().size() == ZpdQueryLifecycle::kMaxSegments);
  host.Event(true, kEndAddress);
  CHECK(host.last_write == Write::kFake);
  CHECK_FALSE(host.misuse);
}
