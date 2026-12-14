/**
 * @file        tests/unit/gpu/zero_copy_policy_test.cpp
 * @brief       Import checks, awaits and sync points of a shared memory buffer aliasing guest
 * memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include <rex/guest.h>
#include "gpu/xenos/gpu_completion_queue.h"
#include "gpu/xenos/zero_copy_policy.h"

using namespace rex;
using namespace rex::gpu;
using namespace rex::gpu::zero_copy;
using readback::GuestSync;

namespace {

constexpr u64 kBufferSize = 512ull << 20;

/** Bits of memory types, numbered as a Vulkan device lists them. */
constexpr u32 Type(u32 index) {
  return u32(1) << index;
}

/** Physical memory with only the required members, so the host view is the default. */
class PlainPhysicalMemory final : public IPhysicalMemory {
 public:
  Result<void> CopyFromPhysical(u32, std::span<std::byte>) override { return {}; }
  Result<void> CopyToPhysical(u32, std::span<const std::byte>) override { return {}; }
  Result<std::span<const std::byte>> GetReadOnlyPhysicalSpan(PhysicalRange) override {
    return std::span<const std::byte>();
  }
  Result<std::span<std::byte>> GetWritablePhysicalSpan(PhysicalRange) override {
    return std::span<std::byte>();
  }
  Result<void> StoreRelease32(u32, u32) override { return {}; }
  Result<u32> LoadAcquire32(u32) override { return 0u; }
};

/**
 * A command processor reduced to what orders zero copy output: submissions numbered as both
 * backends do, the completion queue, and the fence store after awaiting it.
 */
struct FakeCommandProcessor {
  GpuCompletionQueue queue;
  u64 current = 1;
  bool open = false;
  u64 completed = 0;
  /** Submission each GPU write lands in guest memory with, in order. */
  std::vector<u64> output_submissions;
  /** The completed submission when each fence was stored. */
  std::vector<u64> fence_completed;

  u64 RecordedWork() const { return open ? current : current - 1; }
  void Record() { open = true; }
  void EndSubmission() {
    if (open) {
      open = false;
      ++current;
    }
  }
  void Await(u64 submission) {
    if (submission >= current) {
      EndSubmission();
    }
    completed = std::max(completed, std::min(submission, current - 1));
    queue.Retire(completed);
  }

  void ExportDraw(OutputAwait await) {
    Record();
    output_submissions.push_back(current);
    switch (await) {
      case OutputAwait::kNone:
        break;
      case OutputAwait::kAtSync:
        queue.Enqueue(RecordedWork(), [](bool) {});
        break;
      case OutputAwait::kNow:
        Await(current);
        break;
    }
  }

  /** EVENT_WRITE_SHD: awaits the queued work, then stores the fence. */
  void Fence(bool await_reads) {
    AwaitAllGpuCompletions(queue, [this](u64 submission) { Await(submission); });
    if (AwaitsRecordedWorkAtSync(GuestSync::kFence, await_reads) && RecordedWork() > completed) {
      Await(RecordedWork());
    }
    fence_completed.push_back(completed);
  }
};

}  // namespace

REX_TEST_CASE("Zero copy imports only a host range covering the buffer at the import alignment",
              "[gpu][zero_copy]") {
  constexpr uintptr_t kBase = 0x7F0000000000;
  CHECK(CanImportHostRange(kBase, kBufferSize, 4096, kBufferSize));
  CHECK(CanImportHostRange(kBase, kBufferSize + 4096, 65536, kBufferSize));
  // No alignment reported means any.
  CHECK(CanImportHostRange(kBase + 1, kBufferSize, 0, kBufferSize));
  CHECK(CanImportHostRange(kBase + 1, kBufferSize, 1, kBufferSize));
  CHECK_FALSE(CanImportHostRange(0, kBufferSize, 4096, kBufferSize));
  CHECK_FALSE(CanImportHostRange(kBase, kBufferSize - 4096, 4096, kBufferSize));
  CHECK_FALSE(CanImportHostRange(kBase + 4096, kBufferSize, 65536, kBufferSize));
  CHECK_FALSE(CanImportHostRange(kBase, kBufferSize, 4096, 0));
  // The imported size is the buffer, which must be a multiple too.
  CHECK_FALSE(CanImportHostRange(kBase, kBufferSize, 3 << 20, kBufferSize));
}

REX_TEST_CASE("Zero copy picks a coherent host visible memory type, device local first",
              "[gpu][zero_copy]") {
  // Type 0 device local only, 1 host visible coherent, 2 host visible cached not coherent, 3 all.
  constexpr u32 kDeviceLocal = Type(0) | Type(3);
  constexpr u32 kHostVisible = Type(1) | Type(2) | Type(3);
  constexpr u32 kHostCoherent = Type(1) | Type(3);
  constexpr u32 kAll = Type(0) | Type(1) | Type(2) | Type(3);
  CHECK(SelectImportMemoryType(kAll, kAll, kHostVisible, kHostCoherent, kDeviceLocal) == 3);
  // Discrete GPUs import into system memory types only.
  CHECK(SelectImportMemoryType(kAll, Type(1) | Type(2), kHostVisible, kHostCoherent,
                               kDeviceLocal) == 1);
  CHECK(SelectImportMemoryType(Type(1), kAll, kHostVisible, kHostCoherent, kDeviceLocal) == 1);
  // Not coherent would need flushes on both sides.
  CHECK(SelectImportMemoryType(kAll, Type(2), kHostVisible, kHostCoherent, kDeviceLocal) ==
        kNoMemoryType);
  CHECK(SelectImportMemoryType(Type(0), kAll, kHostVisible, kHostCoherent, kDeviceLocal) ==
        kNoMemoryType);
  CHECK(SelectImportMemoryType(kAll, 0, kHostVisible, kHostCoherent, kDeviceLocal) ==
        kNoMemoryType);
}

REX_TEST_CASE("Zero copy imports host memory only where the buffer usage allows it",
              "[gpu][zero_copy]") {
  // importable, handle type compatible, dedicated required, dedicated available
  CHECK(GetHostImportBinding(true, true, false, false) == HostImportBinding::kShared);
  CHECK(GetHostImportBinding(true, true, false, true) == HostImportBinding::kShared);
  CHECK(GetHostImportBinding(true, true, true, true) == HostImportBinding::kDedicated);
  CHECK(GetHostImportBinding(true, true, true, false) == HostImportBinding::kUnavailable);
  CHECK(GetHostImportBinding(false, true, false, true) == HostImportBinding::kUnavailable);
  CHECK(GetHostImportBinding(true, false, false, true) == HostImportBinding::kUnavailable);
  CHECK(GetHostImportBinding(false, false, true, true) == HostImportBinding::kUnavailable);
}

REX_TEST_CASE("Zero copy turns resolve readback modes into awaits", "[gpu][zero_copy]") {
  CHECK(GetResolveAwait(ReadbackResolveMode::kDisabled) == OutputAwait::kNone);
  CHECK(GetResolveAwait(ReadbackResolveMode::kFast) == OutputAwait::kNone);
  CHECK(GetResolveAwait(ReadbackResolveMode::kSome) == OutputAwait::kAtSync);
  CHECK(GetResolveAwait(ReadbackResolveMode::kFull) == OutputAwait::kNow);
  CHECK(GetResolveAwait(ReadbackResolveMode::kOnAccess) == OutputAwait::kNone);
}

REX_TEST_CASE("Zero copy turns memexport readback settings into awaits", "[gpu][zero_copy]") {
  // readback, await_at_sync, fast, vertex, pixel, sync_vertex
  CHECK(GetMemexportAwait(false, false, false, true, true, true) == OutputAwait::kNone);
  CHECK(GetMemexportAwait(false, true, false, false, true, true) == OutputAwait::kNone);
  CHECK(GetMemexportAwait(true, false, false, false, false, true) == OutputAwait::kNone);
  CHECK(GetMemexportAwait(true, false, false, true, false, true) == OutputAwait::kNow);
  CHECK(GetMemexportAwait(true, false, true, true, true, true) == OutputAwait::kNone);
  // At sync points the pixel and vertex split of the staged readback holds.
  CHECK(GetMemexportAwait(true, true, true, false, true, false) == OutputAwait::kAtSync);
  CHECK(GetMemexportAwait(true, true, false, true, false, true) == OutputAwait::kAtSync);
  CHECK(GetMemexportAwait(true, true, false, true, false, false) == OutputAwait::kNone);
  CHECK(GetMemexportAwait(true, true, false, true, true, false) == OutputAwait::kAtSync);

  CHECK(CombineAwaits(OutputAwait::kNone, OutputAwait::kAtSync) == OutputAwait::kAtSync);
  CHECK(CombineAwaits(OutputAwait::kNow, OutputAwait::kAtSync) == OutputAwait::kNow);
  CHECK(CombineAwaits(OutputAwait::kNone, OutputAwait::kNone) == OutputAwait::kNone);
}

REX_TEST_CASE("Zero copy output lands in guest memory before the next sync point",
              "[gpu][zero_copy]") {
  // Readback none and fast still write imported guest memory, so they await at sync points.
  for (const ReadbackResolveMode mode :
       {ReadbackResolveMode::kDisabled, ReadbackResolveMode::kFast, ReadbackResolveMode::kSome}) {
    CAPTURE(static_cast<int>(mode));
    CHECK(GetZeroCopyOutputAwait(GetResolveAwait(mode), false) == OutputAwait::kAtSync);
  }
  CHECK(GetZeroCopyOutputAwait(GetResolveAwait(ReadbackResolveMode::kFull), false) ==
        OutputAwait::kNow);
  // Memexport with readback off, fast, or vertex exports left for the frame end.
  CHECK(GetZeroCopyOutputAwait(GetMemexportAwait(false, false, false, true, true, true), false) ==
        OutputAwait::kAtSync);
  CHECK(GetZeroCopyOutputAwait(GetMemexportAwait(true, false, true, true, true, true), false) ==
        OutputAwait::kAtSync);
  CHECK(GetZeroCopyOutputAwait(GetMemexportAwait(true, true, false, true, false, false), false) ==
        OutputAwait::kAtSync);
  // The opt-in keeps the readback await alone.
  CHECK(GetZeroCopyOutputAwait(GetResolveAwait(ReadbackResolveMode::kDisabled), true) ==
        OutputAwait::kNone);
  CHECK(GetZeroCopyOutputAwait(GetResolveAwait(ReadbackResolveMode::kFast), true) ==
        OutputAwait::kNone);
  CHECK(GetZeroCopyOutputAwait(GetResolveAwait(ReadbackResolveMode::kSome), true) ==
        OutputAwait::kAtSync);
  CHECK(GetZeroCopyOutputAwait(GetResolveAwait(ReadbackResolveMode::kFull), true) ==
        OutputAwait::kNow);
}

REX_TEST_CASE("Zero copy sync points and memory waits", "[gpu][zero_copy]") {
  for (const GuestSync sync : {GuestSync::kFence, GuestSync::kInterrupt, GuestSync::kCoherency}) {
    CAPTURE(static_cast<int>(sync));
    CHECK(AwaitsCompletionsAtSync(sync));
    CHECK(AwaitsRecordedWorkAtSync(sync, true));
    CHECK_FALSE(AwaitsRecordedWorkAtSync(sync, false));
  }
  // The frame end is no guest-visible event.
  CHECK_FALSE(AwaitsCompletionsAtSync(GuestSync::kFrameEnd));
  CHECK_FALSE(AwaitsRecordedWorkAtSync(GuestSync::kFrameEnd, true));

  CHECK(SubmitsForMemoryWait(true, 0, true));
  CHECK_FALSE(SubmitsForMemoryWait(true, 1, true));
  CHECK_FALSE(SubmitsForMemoryWait(true, 0, false));
  CHECK_FALSE(SubmitsForMemoryWait(false, 0, true));
}

REX_TEST_CASE("Zero copy output awaited at sync points lands before the next fence",
              "[gpu][zero_copy]") {
  FakeCommandProcessor cp;
  cp.ExportDraw(OutputAwait::kAtSync);
  cp.ExportDraw(OutputAwait::kNone);
  cp.EndSubmission();
  cp.ExportDraw(OutputAwait::kAtSync);
  // The fence ends the open submission and waits for it, since the newest awaited output is there.
  cp.Fence(false);
  REQUIRE(cp.fence_completed.size() == 1);
  CHECK(cp.fence_completed[0] >= cp.output_submissions.back());
  CHECK(cp.queue.empty());

  // Output never awaited leaves the next fence alone.
  cp.ExportDraw(OutputAwait::kNone);
  cp.Fence(false);
  CHECK(cp.fence_completed[1] == cp.fence_completed[0]);
  CHECK(cp.fence_completed[1] < cp.output_submissions.back());

  // Awaiting GPU reads covers it.
  cp.Fence(true);
  CHECK(cp.fence_completed[2] >= cp.output_submissions.back());

  // Full readback waits at the command.
  cp.ExportDraw(OutputAwait::kNow);
  CHECK(cp.completed >= cp.output_submissions.back());
  CHECK_FALSE(cp.open);
}

REX_TEST_CASE("Guest memory without a host view cannot be imported", "[gpu][zero_copy]") {
  PlainPhysicalMemory memory;
  auto mapping = memory.MapPhysicalHostView();
  REQUIRE_FALSE(mapping.has_value());
  CHECK(mapping.error().category == ErrorCategory::kNotImplemented);
}

REX_TEST_CASE("Zero copy GPU writes drop conversions of the old bytes when recorded and completed",
              "[gpu][zero_copy]") {
  // One converted index range, as the primitive processor caches it.
  struct Conversion {
    u32 address;
    u32 length;
    bool cached;
  };
  Conversion conversion = {0x1000, 0x100, true};
  auto on_write = [&](u32 address, u32 length) {
    if (address < conversion.address + conversion.length && address + length > conversion.address) {
      conversion.cached = false;
    }
  };
  PendingGuestWrites pending;
  auto note = [&](u64 submission, u32 address, u32 length) {
    on_write(address, length);
    pending.Add(submission, address, length);
  };

  // A conversion of frame 1 is dropped once an export into its indices is recorded.
  note(5, 0x1080, 0x40);
  CHECK_FALSE(conversion.cached);
  // A conversion made before the export runs reads the old bytes.
  conversion.cached = true;
  CHECK(pending.Retire(4, on_write) == 0);
  CHECK(conversion.cached);
  CHECK(pending.Retire(5, on_write) == 1);
  CHECK_FALSE(conversion.cached);
  CHECK(pending.empty());

  // Writes elsewhere leave it.
  conversion.cached = true;
  note(6, 0x2000, 0x100);
  CHECK(pending.Retire(6, on_write) == 1);
  CHECK(conversion.cached);
}

REX_TEST_CASE("Zero copy pending GPU writes merge per submission and retire in order",
              "[gpu][zero_copy]") {
  PendingGuestWrites pending;
  std::vector<std::pair<u32, u32>> written;
  auto record = [&](u32 address, u32 length) { written.emplace_back(address, length); };

  pending.Add(3, 0x100, 0x100);
  // Touching and overlapping ranges of one submission merge.
  pending.Add(3, 0x200, 0x80);
  pending.Add(3, 0xC0, 0x80);
  pending.Add(3, 0x1000, 0x10);
  pending.Add(3, 0x1000, 0);
  CHECK(pending.size() == 2);
  // Older submissions after newer ones retire with them, keeping the order.
  pending.Add(2, 0x1010, 0x10);
  CHECK(pending.size() == 2);
  pending.Add(4, 0x1020, 0x10);
  CHECK(pending.size() == 3);

  CHECK(pending.Retire(2, record) == 0);
  CHECK(pending.Retire(3, record) == 2);
  REQUIRE(written.size() == 2);
  CHECK(written[0] == std::make_pair(u32(0xC0), u32(0x1C0)));
  CHECK(written[1] == std::make_pair(u32(0x1000), u32(0x20)));

  // The whole buffer takes in the ranges it covers without overflowing the length.
  pending.Add(4, 0, u32(kBufferSize));
  pending.Add(4, 0x100, 0x100);
  CHECK(pending.size() == 1);
  CHECK(pending.Retire(10, record) == 1);
  REQUIRE(written.size() == 3);
  CHECK(written[2] == std::make_pair(u32(0), u32(kBufferSize)));

  pending.Add(11, 0, 4);
  pending.Clear();
  CHECK(pending.empty());
}
