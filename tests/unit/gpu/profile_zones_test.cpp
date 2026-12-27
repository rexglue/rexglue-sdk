/**
 * @file        tests/unit/gpu/profile_zones_test.cpp
 * @brief       Profiler zones of a deferred stream and the query ranges of submissions.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include <rex/types.h>

#include "gpu/xenos/host/deferred_stream.h"
#include "gpu/xenos/host/gpu_zone_ring.h"
#include "gpu/xenos/host/profile_zone_recorder.h"

using rex::u32;
using rex::u8;
using rex::gpu::GPUZoneRing;

namespace {

enum class Command : u8 { kDraw, kBegin, kEnd };

using Stream = rex::gpu::DeferredStream<Command>;
using Recorder = rex::gpu::ProfileZoneRecorder<Command, Command::kBegin, Command::kEnd>;

const char kNames[] = {'a', 'b', 'c'};

/** Returns a location that the recorder stores without reading it. */
const tracy::SourceLocationData* Location(size_t index) {
  return reinterpret_cast<const tracy::SourceLocationData*>(&kNames[index]);
}

/** Returns "." for a draw, the name of the location for a begin and ")" for an end. */
std::string Describe(const Stream& stream) {
  std::string text;
  for (size_t i = 0; i < stream.Size();) {
    const auto& header = *reinterpret_cast<const Stream::Header*>(stream.Data() + i);
    i += Stream::kHeaderSizeElements;
    switch (header.command) {
      case Command::kDraw:
        text += '.';
        break;
      case Command::kBegin:
        text += **reinterpret_cast<const char* const*>(stream.Data() + i);
        break;
      case Command::kEnd:
        text += ')';
        break;
    }
    i += header.arguments_size_elements;
  }
  return text;
}

}  // namespace

REX_TEST_CASE("A deferred stream has no zone commands without a profiler", "[gpu]") {
  Stream stream;
  Recorder zones(stream);
  zones.BeginSubmission(false);
  zones.BeginRun(Location(0));
  const u32 zone = zones.Begin(Location(1));
  zones.End(zone);
  zones.EndRun();
  zones.EndSubmission();
  CHECK(stream.Size() == 0);
  CHECK(zones.GetZoneCount() == 0);
}

REX_TEST_CASE("The zones of a deferred stream end with their submission", "[gpu]") {
  Stream stream;
  Recorder zones(stream);
  zones.BeginSubmission(true);
  zones.BeginRun(Location(0));
  stream.Write(Command::kDraw, 0);
  zones.BeginRun(Location(0));
  stream.Write(Command::kDraw, 0);
  const u32 old_zone = zones.Begin(Location(1));
  zones.EndSubmission();
  CHECK(Describe(stream) == "a..b))");
  CHECK(zones.GetZoneCount() == 2);

  stream.Clear();
  zones.BeginSubmission(true);
  zones.BeginRun(Location(0));
  const u32 zone = zones.Begin(Location(2));
  zones.End(old_zone);
  stream.Write(Command::kDraw, 0);
  zones.End(zone);
  zones.EndRun();
  zones.EndRun();
  zones.EndSubmission();
  CHECK(Describe(stream) == "ac.))");
}

REX_TEST_CASE("A run of draws ends with the zone around it and can begin again", "[gpu]") {
  Stream stream;
  Recorder zones(stream);
  zones.BeginSubmission(true);
  const u32 zone = zones.Begin(Location(1));
  zones.BeginRun(Location(0));
  zones.End(zone);
  zones.BeginRun(Location(0));
  zones.EndSubmission();
  CHECK(Describe(stream) == "ba))a)");
}

REX_TEST_CASE("Submissions reuse timestamp queries only after they complete", "[gpu]") {
  GPUZoneRing ring(8);
  const auto use = [&ring](rex::u64 submission, u32 count) {
    REQUIRE(ring.Open(submission, 1, count));
    const u32 first = ring.Take();
    for (u32 i = 1; i < count; ++i) {
      CHECK(ring.Take() == first + i);
    }
    ring.Close();
    return first;
  };
  /** Returns the oldest completed submission, or 0. */
  const auto pop = [&ring](rex::u64 completed) {
    return ring.PopCompleted(completed).value_or(GPUZoneRing::Range()).submission;
  };
  CHECK_FALSE(ring.Open(1, 1, 9));
  CHECK(use(1, 4) == 0);
  CHECK(use(2, 2) == 4);
  // 2 queries are free at the end, and none at the start.
  CHECK_FALSE(ring.Open(3, 1, 4));
  CHECK(pop(0) == 0);
  CHECK(pop(1) == 1);
  CHECK(pop(1) == 0);
  // The range is contiguous, so it skips the end of the heap.
  CHECK(use(4, 4) == 0);
  CHECK_FALSE(ring.Open(5, 1, 1));
  CHECK(pop(4) == 2);
  CHECK(pop(4) == 4);
  CHECK(pop(4) == 0);
  CHECK(use(6, 8) == 0);
}

REX_TEST_CASE("A range of timestamp queries counts the queries still free", "[gpu]") {
  GPUZoneRing ring(8);
  REQUIRE(ring.Open(1, 1, 4));
  CHECK(ring.GetFree() == 4);
  ring.Take();
  ring.Take();
  CHECK(ring.GetFree() == 2);
  ring.Close();
  REQUIRE(ring.Open(2, 1, 6));
  CHECK(ring.GetFree() == 6);
}
