/**
 * @file        tests/unit/gpu/zpd_running_counter_test.cpp
 * @brief       Running sample counter for guest ZPD reports.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <limits>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include "gpu/xenos/zpd_query_lifecycle.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::ZpdQueryLifecycle;
using DisableReason = ZpdQueryLifecycle::DisableReason;

constexpr u32 kBeginA = 0x1000;
constexpr u32 kEndA = 0x1020;
constexpr u32 kBeginB = 0x2000;
constexpr u32 kEndB = 0x2020;
constexpr u32 kFake = 1000;

struct ReportWrite {
  u32 address = 0;
  u32 value = 0;
  // Written with the fallback: kFake at END, 0 at BEGIN.
  bool fallback = false;
  bool operator==(const ReportWrite&) const = default;
};

/** A backend that counts samples per open host query and checks submission rules. */
struct RunningHost {
  struct Deferred {
    u64 ticket = 0;
    std::vector<u32> indices;
  };

  ZpdQueryLifecycle& lifecycle;
  bool submission_open = false;
  bool fail_begin_submission = false;
  bool fail_open = false;
  bool fail_resolve = false;
  bool defer = false;
  // ResolveLater completes inside the call, as work on an already completed submission does.
  bool complete_now = false;
  u32 next_index = 0;
  u32 resolves = 0;
  u32 event_address = 0;
  std::map<u32, u64> running;
  std::map<u32, u64> copied;
  std::vector<Deferred> deferred;
  std::vector<ReportWrite> writes;
  int disabled_calls = 0;
  DisableReason last_reason = DisableReason::kNone;
  bool misuse = false;
  // What Event asks SetRunning for.
  bool want_running = true;

  explicit RunningHost(ZpdQueryLifecycle& l) : lifecycle(l) {}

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
  bool ResolveLater(std::span<const u32> host_indices, u64 ticket) {
    if (!defer) {
      return false;
    }
    for (u32 index : host_indices) {
      misuse |= !copied.contains(index);
    }
    deferred.push_back({ticket, {host_indices.begin(), host_indices.end()}});
    if (complete_now) {
      Complete(deferred.size() - 1);
    }
    return true;
  }
  bool Resolve(std::span<const u32> host_indices, u64& host_samples) {
    ++resolves;
    if (fail_resolve) {
      return false;
    }
    submission_open = false;
    host_samples = Sum(host_indices);
    return true;
  }
  u32 NormalizeSamples(u64 host_samples) const {
    return static_cast<u32>(std::min<u64>(host_samples, std::numeric_limits<u32>::max()));
  }
  u32 FakeSamples() const { return kFake; }
  void WriteReport(u32 address, u32 samples, bool) { writes.push_back({address, samples, false}); }
  void WriteReportFallback(u32 address, bool is_end) {
    writes.push_back({address, is_end ? kFake : 0, true});
  }
  void WriteZero() { writes.push_back({event_address, 0, true}); }
  void WriteFake() { writes.push_back({event_address, kFake, true}); }
  bool RetireLater(std::span<const u32>) {
    misuse |= lifecycle.IsRunning();
    return false;
  }
  void WriteResult(u64 host_samples) {
    misuse |= lifecycle.IsRunning();
    writes.push_back({event_address, NormalizeSamples(host_samples), false});
  }
  void OnDisabled(DisableReason reason) {
    ++disabled_calls;
    last_reason = reason;
  }

  u64 Sum(std::span<const u32> host_indices) {
    u64 sum = 0;
    for (u32 index : host_indices) {
      misuse |= !copied.contains(index);
      sum += copied[index];
    }
    return sum;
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
  /** Completes the deferred interval at position i of deferred. */
  void Complete(size_t i, bool completed = true) {
    const Deferred d = deferred[i];
    lifecycle.OnIntervalResolved(*this, d.ticket, completed, NormalizeSamples(Sum(d.indices)));
  }
  void Event(bool is_end, u32 address, bool host_queries = true) {
    event_address = address;
    lifecycle.SetRunning(*this, want_running);
    if (lifecycle.IsRunning()) {
      lifecycle.OnRunningEvent(*this, is_end, address, host_queries);
    } else {
      lifecycle.OnEvent(*this, is_end, address, host_queries);
    }
  }
  /** The last value written to the address. */
  u32 Value(u32 address) const {
    for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
      if (it->address == address) {
        return it->value;
      }
    }
    return 0xDEADBEEF;
  }
};

}  // namespace

REX_TEST_CASE("A running ZPD counter gives a lone query 0 at BEGIN and its count at END",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Draw(100);  // No query open: not measured.
  host.Event(false, kBeginA);
  CHECK(host.writes == std::vector<ReportWrite>{{kBeginA, 0}});
  CHECK(lifecycle.IsMeasuring());
  CHECK(lifecycle.GetOpenQueries() == 1);
  host.Draw(42);
  host.Event(true, kEndA);
  CHECK(host.Value(kEndA) == 42);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK(lifecycle.GetRunningSamples() == 0);
  host.Draw(9);  // Between queries: not measured.
  host.Event(false, kBeginA);
  host.Draw(5);
  host.Event(true, kEndA);
  CHECK(host.Value(kBeginA) == 0);
  CHECK(host.Value(kEndA) == 5);
  CHECK(host.running.empty());
  CHECK(lifecycle.GetStats().overlaps == 0);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD counter gives overlapping queries their own counts",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.Draw(5);
  host.Event(true, kEndA);
  host.Draw(7);
  host.Event(true, kEndB);
  const std::vector<ReportWrite> expected = {{kBeginA, 0}, {kBeginB, 10}, {kEndA, 15}, {kEndB, 22}};
  CHECK(host.writes == expected);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 15);
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == 12);
  CHECK(lifecycle.GetStats().overlaps == 1);
  CHECK(lifecycle.GetStats().unpaired_ends == 0);
  CHECK(lifecycle.GetStats().fallbacks == 0);
  CHECK(lifecycle.GetRunningSamples() == 0);
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD counter writes deferred reports in event order", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.Draw(5);
  host.Event(true, kEndA);
  host.Draw(7);
  host.Event(true, kEndB);
  // BEGIN A measured nothing before it, so only it is written now.
  CHECK(host.writes == std::vector<ReportWrite>{{kBeginA, 0}});
  REQUIRE(host.deferred.size() == 3);
  CHECK(lifecycle.GetQueuedReports() == 3);
  CHECK(lifecycle.MayHoldStaleEndMarker(kEndA));
  CHECK_FALSE(lifecycle.MayHoldStaleEndMarker(kBeginB));
  // A later interval completing first waits for the earlier ones.
  host.Complete(2);
  host.Complete(1);
  CHECK(host.writes.size() == 1);
  host.Complete(0);
  const std::vector<ReportWrite> expected = {{kBeginA, 0}, {kBeginB, 10}, {kEndA, 15}, {kEndB, 22}};
  CHECK(host.writes == expected);
  CHECK(lifecycle.GetQueuedReports() == 0);
  CHECK(lifecycle.GetStats().deferred_ends == 3);
  CHECK(lifecycle.GetStats().queued_reports == 3);
  CHECK(host.resolves == 0);
  // Completing again changes nothing.
  host.Complete(0);
  CHECK(host.writes.size() == 4);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD interval that never completes adds the fake count",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.Draw(5);
  host.Event(true, kEndA);
  host.Event(true, kEndB);
  REQUIRE(host.deferred.size() == 3);
  host.Complete(0, false);
  host.Complete(1);
  host.Complete(2);
  CHECK(host.Value(kBeginB) == kFake);
  CHECK(host.Value(kEndA) == kFake + 5);
  CHECK(host.Value(kEndB) == kFake + 5);
  CHECK_FALSE(lifecycle.IsDisabled());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD query issued again before its END restarts", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(3);
  host.Event(false, kBeginA);
  host.Draw(4);
  host.Event(true, kEndA);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 4);
  CHECK(lifecycle.GetStats().restarts == 1);
  CHECK(lifecycle.GetStats().overlaps == 0);
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD interval sums its segments across submissions", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(10);
  host.EndSubmission();
  host.Draw(100);  // Between submissions: not counted.
  host.BeginSubmission();
  host.Draw(5);
  host.Event(false, kBeginB);
  host.Draw(1);
  host.EndSubmission();
  host.BeginSubmission();
  host.Draw(2);
  host.Event(true, kEndB);
  host.Event(true, kEndA);
  CHECK(host.Value(kBeginB) == 15);
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == 3);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 18);
  CHECK(lifecycle.GetStats().splits == 2);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD END without a BEGIN falls back", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(true, kEndA);
  CHECK(host.writes == std::vector<ReportWrite>{{kEndA, kFake, true}});
  CHECK(lifecycle.GetStats().unpaired_ends == 1);
  CHECK(host.next_index == 0);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK_FALSE(lifecycle.IsDisabled());
}

REX_TEST_CASE("A lossy running ZPD interval adds the fake count", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.fail_open = true;
  host.Event(false, kBeginA);
  CHECK(lifecycle.IsLossy());
  CHECK_FALSE(lifecycle.IsMeasuring());
  host.Draw(10);
  host.fail_open = false;
  host.Event(true, kEndA);
  CHECK(host.Value(kEndA) == kFake);
  CHECK(lifecycle.GetStats().lossy_ends == 1);
  CHECK_FALSE(lifecycle.IsDisabled());
}

REX_TEST_CASE("A running ZPD readback failure disables host queries and keeps the running sum",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(10);
  host.fail_resolve = true;
  host.Event(false, kBeginB);
  CHECK(lifecycle.IsDisabled());
  CHECK(host.last_reason == DisableReason::kReadback);
  CHECK(host.disabled_calls == 1);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK(lifecycle.GetOpenQueries() == 2);
  CHECK(host.running.empty());
  // The lost interval adds the fake count.
  CHECK(host.Value(kBeginB) == kFake);
  // Later events fall back without the host, in running terms while queries are open.
  const u32 index = host.next_index;
  host.Event(true, kEndA);
  host.Event(true, kEndB);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 2 * kFake);
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == 2 * kFake);
  CHECK(lifecycle.GetOpenQueries() == 0);
  host.Event(false, kBeginA);
  host.Event(true, kEndA);
  CHECK(host.Value(kBeginA) == 0);
  CHECK(host.Value(kEndA) == kFake);
  CHECK(host.next_index == index);
  CHECK(host.disabled_calls == 1);
  CHECK(lifecycle.GetQueuedReports() == 0);
  CHECK_FALSE(host.misuse);
  lifecycle.Reset();
  CHECK_FALSE(lifecycle.IsDisabled());
}

REX_TEST_CASE("A running ZPD query that ends after host queries stop keeps a sane count",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(5000);
  host.Event(false, kBeginB);
  CHECK(host.Value(kBeginB) == 5000);
  host.Draw(7);
  host.Event(true, kEndB, false);
  // The dropped interval adds the fake count instead of writing it as an absolute value.
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == kFake);
  host.Event(true, kEndA, false);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 5000 + 2 * kFake);
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK(lifecycle.GetRunningSamples() == 0);
  CHECK_FALSE(lifecycle.IsDisabled());
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD submission failure keeps the running sum", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(10);
  host.fail_begin_submission = true;
  host.Event(false, kBeginB);
  CHECK(lifecycle.IsDisabled());
  CHECK(host.last_reason == DisableReason::kSubmission);
  CHECK(host.Value(kBeginB) == 10);
  host.Event(true, kEndB);
  host.Event(true, kEndA);
  // The interval that never began and END B's own fallback add the fake count once.
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == kFake);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 10 + 2 * kFake);
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD query reused inside an open query keeps the outer count",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(1);
  host.Event(false, kBeginB);
  host.Draw(2);
  host.Event(true, kEndB);
  const u32 first_b = host.Value(kEndB) - host.Value(kBeginB);
  host.Draw(4);
  host.Event(false, kBeginB);
  host.Draw(8);
  host.Event(true, kEndB);
  host.Draw(16);
  host.Event(true, kEndA);
  CHECK(first_b == 2);
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == 8);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 31);
  CHECK(lifecycle.GetStats().restarts == 0);
  CHECK(lifecycle.GetStats().unpaired_ends == 0);
  CHECK(lifecycle.GetStats().fallbacks == 0);
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK(lifecycle.GetRunningSamples() == 0);
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("Host queries off keeps queued running ZPD reports in order", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.Draw(5);
  host.Event(true, kEndA);
  REQUIRE(host.deferred.size() == 2);
  host.writes.clear();
  host.Event(true, kEndB, false);
  // END B waits behind the unresolved intervals.
  CHECK(host.writes.empty());
  CHECK(lifecycle.GetQueuedReports() == 3);
  CHECK(lifecycle.GetOpenQueries() == 0);
  host.Complete(0);
  host.Complete(1);
  const std::vector<ReportWrite> expected = {{kBeginB, 10}, {kEndA, 15}, {kEndB, 15 + kFake}};
  CHECK(host.writes == expected);
  CHECK(lifecycle.GetQueuedReports() == 0);
  CHECK_FALSE(lifecycle.IsDisabled());
  CHECK(host.running.empty());
}

REX_TEST_CASE("Turning the running ZPD counter off waits for the open queries",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.want_running = false;
  host.Draw(5);
  host.Event(true, kEndA);
  CHECK(lifecycle.IsRunning());
  CHECK(lifecycle.IsStopPending());
  CHECK_FALSE(lifecycle.IsRunningRequested());
  // The backend lands pending results before each event while a stop is pending.
  host.Complete(0);
  host.Draw(7);
  host.Event(true, kEndB);
  CHECK_FALSE(lifecycle.IsRunning());
  CHECK_FALSE(lifecycle.IsStopPending());
  CHECK_FALSE(lifecycle.IsTracking());
  // The pending stop resolved its intervals now, so only BEGIN B's was deferred.
  REQUIRE(host.deferred.size() == 1);
  host.Complete(0);
  CHECK(host.Value(kEndA) - host.Value(kBeginA) == 15);
  CHECK(host.Value(kEndB) - host.Value(kBeginB) == 12);
  // Later events use the per-address model.
  host.Event(false, kBeginA);
  host.Draw(3);
  host.Event(true, kEndA);
  CHECK(host.Value(kEndA) == 3);
  CHECK(lifecycle.GetStats().overlaps == 1);
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A BEGIN finishes a pending running ZPD counter stop", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(10);
  host.want_running = false;
  host.Event(false, kBeginB);
  CHECK_FALSE(lifecycle.IsRunning());
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK(lifecycle.IsActive());
  CHECK(host.Value(kBeginB) == 0);
  host.Draw(4);
  host.Event(true, kEndB);
  CHECK(host.Value(kEndB) == 4);
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("Dropping the running ZPD counter writes its reports and forgets its queries",
              "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  CHECK(lifecycle.IsTracking());
  lifecycle.Drop(host);
  CHECK(lifecycle.IsRunning());
  CHECK_FALSE(lifecycle.IsTracking());
  CHECK(lifecycle.GetQueuedReports() == 0);
  CHECK(lifecycle.GetRunningSamples() == 0);
  // The unresolved interval adds the fake count.
  CHECK(host.Value(kBeginB) == kFake);
  CHECK(host.running.empty());
  // A result that completes later no longer writes.
  const size_t writes = host.writes.size();
  host.Complete(0);
  CHECK(host.writes.size() == writes);
}

REX_TEST_CASE("A running ZPD counter pairs any number of open queries", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  constexpr u32 kQueries = 72;
  for (u32 i = 0; i < kQueries; ++i) {
    host.Event(false, 0x10000 + i * 0x40);
    host.Draw(1);
  }
  CHECK(lifecycle.GetOpenQueries() == kQueries);
  for (u32 i = 0; i < kQueries; ++i) {
    host.Event(true, 0x80000 + i * 0x40);
  }
  CHECK(lifecycle.GetOpenQueries() == 0);
  CHECK(lifecycle.GetStats().unpaired_ends == 0);
  // The last query begun ended after one draw.
  CHECK(host.Value(0x80000 + (kQueries - 1) * 0x40) - host.Value(0x10000 + (kQueries - 1) * 0x40) ==
        1);
  CHECK_FALSE(lifecycle.IsActive());
  CHECK(host.running.empty());
  CHECK_FALSE(host.misuse);
}

REX_TEST_CASE("A running ZPD counter wraps like the 32-bit guest counter", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.Event(false, kBeginA);
  host.Draw(0xFFFFFFF0u);
  host.Event(false, kBeginB);
  host.Draw(0x20);
  host.Event(true, kEndA);
  host.Event(true, kEndB);
  CHECK(host.Value(kEndA) == 0x10u);
  CHECK(u32(host.Value(kEndA) - host.Value(kBeginA)) == 0x10u);
  CHECK(u32(host.Value(kEndB) - host.Value(kBeginB)) == 0x20u);
}

REX_TEST_CASE("A running ZPD interval may resolve inside ResolveLater", "[gpu][occlusion]") {
  ZpdQueryLifecycle lifecycle;
  RunningHost host(lifecycle);
  host.defer = true;
  host.complete_now = true;
  host.Event(false, kBeginA);
  host.Draw(10);
  host.Event(false, kBeginB);
  host.Draw(5);
  host.Event(true, kEndA);
  host.Draw(7);
  host.Event(true, kEndB);
  const std::vector<ReportWrite> expected = {{kBeginA, 0}, {kBeginB, 10}, {kEndA, 15}, {kEndB, 22}};
  CHECK(host.writes == expected);
  CHECK(lifecycle.GetQueuedReports() == 0);
  CHECK(lifecycle.GetStats().queued_reports == 0);
  CHECK_FALSE(host.misuse);
}
