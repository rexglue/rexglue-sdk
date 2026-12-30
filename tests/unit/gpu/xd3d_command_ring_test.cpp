/**
 * @file        tests/unit/gpu/xd3d_command_ring_test.cpp
 * @brief       The record ring of the XD3D command thread and its submit values.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <new>
#include <random>
#include <thread>
#include <vector>

#include "gpu/xd3d/command_ring.h"

using rex::u32;
using rex::u64;
using rex::gpu::xd3d::CommandHeader;
using rex::gpu::xd3d::CommandRing;
using rex::gpu::xd3d::CommandType;
using rex::gpu::xd3d::SubmitProgress;

namespace {

constexpr u32 kHeaderBytes = sizeof(CommandHeader);
// A header and the number of the record.
constexpr u32 kMinRecordBytes = kHeaderBytes + sizeof(u64);

struct ReadRecord {
  u64 number = 0;
  u32 size = 0;
  bool intact = false;

  bool operator==(const ReadRecord&) const = default;
};

std::byte GetFill(u64 number, u32 offset) {
  return static_cast<std::byte>(number * 31 + offset);
}

// A record of size bytes, at least kMinRecordBytes, with its number and a pattern of the number.
std::byte* Write(CommandRing& ring, u32 size, u64 number) {
  std::byte* const memory = ring.Reserve(size);
  ::new (memory) CommandHeader{.type = CommandType::kDraw, .count = 0, .size = size};
  std::memcpy(memory + kHeaderBytes, &number, sizeof(number));
  for (u32 offset = kMinRecordBytes; offset < size; ++offset) {
    memory[offset] = GetFill(number, offset);
  }
  return memory;
}

ReadRecord Parse(const CommandHeader& header) {
  const auto* memory = reinterpret_cast<const std::byte*>(&header);
  ReadRecord record{.number = 0, .size = header.size, .intact = true};
  std::memcpy(&record.number, memory + kHeaderBytes, sizeof(record.number));
  for (u32 offset = kMinRecordBytes; offset < header.size; ++offset) {
    record.intact = record.intact && memory[offset] == GetFill(record.number, offset);
  }
  return record;
}

// Reads on its own thread until the ring stops. Catch2 assertions are for the main thread.
class Reader {
 public:
  explicit Reader(CommandRing& ring)
      : ring_(ring), thread_([this] {
          ring_.Read([this](const CommandHeader& header) {
            records_.push_back(Parse(header));
            return true;
          });
        }) {}

  // Publishes nothing. Stops the ring and returns what was read.
  const std::vector<ReadRecord>& Finish() {
    ring_.Stop();
    thread_.join();
    return records_;
  }

 private:
  CommandRing& ring_;
  std::vector<ReadRecord> records_;
  std::jthread thread_;
};

// All that was read after a stop, on the calling thread.
std::vector<ReadRecord> ReadAll(CommandRing& ring) {
  std::vector<ReadRecord> records;
  ring.Read([&records](const CommandHeader& header) {
    records.push_back(Parse(header));
    return true;
  });
  return records;
}

bool AreInOrder(const std::vector<ReadRecord>& records) {
  for (size_t i = 0; i < records.size(); ++i) {
    if (records[i].number != i || !records[i].intact) {
      return false;
    }
  }
  return true;
}

}  // namespace

REX_TEST_CASE("command records keep their order and content over many wraps", "[gpu]") {
  constexpr u64 kRecords = 20000;
  CommandRing ring(1024);
  Reader reader(ring);
  std::mt19937 random(1234);
  std::vector<u32> sizes;
  sizes.reserve(kRecords);
  for (u64 number = 0; number < kRecords; ++number) {
    sizes.push_back(kMinRecordBytes + 8 * static_cast<u32>(random() % 30));
    Write(ring, sizes.back(), number);
  }
  ring.Publish();
  const std::vector<ReadRecord>& records = reader.Finish();

  REQUIRE(records.size() == kRecords);
  CHECK(AreInOrder(records));
  CHECK(std::ranges::equal(records, sizes, {}, &ReadRecord::size));
}

REX_TEST_CASE("a command record can end at the end of the ring", "[gpu]") {
  constexpr u32 kSize = 64;
  CommandRing ring(4 * kSize);
  Reader reader(ring);
  std::vector<const std::byte*> addresses;
  addresses.reserve(9);
  for (u64 number = 0; number < 9; ++number) {
    addresses.push_back(Write(ring, kSize, number));
  }
  ring.Publish();
  const std::vector<ReadRecord>& records = reader.Finish();

  CHECK(addresses[3] == addresses[0] + 3 * kSize);
  CHECK(addresses[4] == addresses[0]);
  CHECK(addresses[8] == addresses[0]);
  REQUIRE(records.size() == 9);
  CHECK(AreInOrder(records));
}

REX_TEST_CASE("a command record as large as the ring fits at any offset", "[gpu]") {
  constexpr u32 kRingBytes = 256;
  for (u32 offset = kMinRecordBytes; offset < kRingBytes; offset += 8) {
    CAPTURE(offset);
    CommandRing ring(kRingBytes);
    Reader reader(ring);
    Write(ring, offset, 0);
    Write(ring, kRingBytes, 1);
    ring.Publish();
    const std::vector<ReadRecord>& records = reader.Finish();

    REQUIRE(records.size() == 2);
    CHECK(AreInOrder(records));
    CHECK(records[1].size == kRingBytes);
  }
}

REX_TEST_CASE("the writer of a full command ring waits for the reader", "[gpu]") {
  constexpr u32 kSize = 64;
  constexpr u64 kFit = 4;
  CommandRing ring(kFit * kSize);
  std::atomic<bool> released{false};
  std::vector<ReadRecord> records;
  // The first record stays in the ring until the reader is released.
  std::jthread reader([&] {
    ring.Read([&](const CommandHeader& header) {
      released.wait(false);
      records.push_back(Parse(header));
      return true;
    });
  });
  std::atomic<bool> full{false};
  std::atomic<bool> released_first{false};
  std::jthread writer([&] {
    for (u64 number = 0; number < kFit; ++number) {
      Write(ring, kSize, number);
    }
    full.store(true);
    full.notify_one();
    Write(ring, kSize, kFit);
    released_first.store(released.load());
    ring.Publish();
  });
  full.wait(false);
  released.store(true);
  released.notify_one();
  writer.join();
  ring.Stop();
  reader.join();

  CHECK(released_first.load());
  REQUIRE(records.size() == kFit + 1);
  CHECK(AreInOrder(records));
}

REX_TEST_CASE("a fast command reader follows a slow writer", "[gpu]") {
  constexpr u64 kRecords = 200;
  CommandRing ring(4096);
  Reader reader(ring);
  for (u64 number = 0; number < kRecords; ++number) {
    Write(ring, 32, number);
    ring.Publish();
    std::this_thread::yield();
  }
  const std::vector<ReadRecord>& records = reader.Finish();

  REQUIRE(records.size() == kRecords);
  CHECK(AreInOrder(records));
}

REX_TEST_CASE("a stop ends the wait of a command reader", "[gpu]") {
  CommandRing ring(4096);
  std::atomic<u32> read{0};
  std::jthread reader([&] {
    ring.Read([&](const CommandHeader&) {
      read.fetch_add(1);
      read.notify_one();
      return true;
    });
  });
  Write(ring, 32, 0);
  ring.Publish();
  read.wait(0);
  // The reader has nothing left and waits, or is about to.
  ring.Stop();
  reader.join();
  CHECK(read.load() == 1);
}

REX_TEST_CASE("a stop frees a waiting command writer, whose records are dropped", "[gpu]") {
  constexpr u32 kSize = 64;
  constexpr u64 kFit = 4;
  CommandRing ring(kFit * kSize);
  std::atomic<bool> full{false};
  std::jthread writer([&] {
    for (u64 number = 0; number < kFit; ++number) {
      Write(ring, kSize, number);
    }
    full.store(true);
    full.notify_one();
    // Without a reader, only the stop ends the first of these.
    for (u64 number = kFit; number < 20 * kFit; ++number) {
      Write(ring, kSize, number);
    }
    ring.Publish();
  });
  full.wait(false);
  ring.Stop();
  writer.join();
  const std::vector<ReadRecord> records = ReadAll(ring);

  CHECK(records.size() <= kFit);
  CHECK(AreInOrder(records));
}

REX_TEST_CASE("published command records run after a stop, and no later ones", "[gpu]") {
  CommandRing ring(4096);
  for (u64 number = 0; number < 8; ++number) {
    Write(ring, 32, number);
  }
  ring.Publish();
  ring.Stop();
  Write(ring, 32, 8);
  Write(ring, 4096, 9);
  Write(ring, 32, 10);
  ring.Publish();
  const std::vector<ReadRecord> records = ReadAll(ring);

  REQUIRE(records.size() == 8);
  CHECK(AreInOrder(records));
}

REX_TEST_CASE("a submit value is visible after its record ran", "[gpu]") {
  CommandRing ring(4096);
  SubmitProgress progress;
  std::atomic<u64> ran{0};
  std::jthread reader([&] {
    ring.Read([&](const CommandHeader& header) {
      const u64 value = Parse(header).number;
      ran.store(value);
      // The queue rejects value 2.
      progress.SetSubmitted(value, value != 2);
      return true;
    });
  });
  CHECK_FALSE(progress.IsSubmitted(1));
  for (u64 value = 1; value <= 2; ++value) {
    Write(ring, 32, value);
    ring.Publish();
    CHECK(progress.WaitForSubmit(value));
    CHECK(ran.load() == value);
  }
  ring.Stop();
  reader.join();

  CHECK(progress.IsSuccessful(1));
  CHECK_FALSE(progress.IsSuccessful(2));
}

REX_TEST_CASE("a wait for a submit ends at the end of the reader and at its time limit", "[gpu]") {
  SubmitProgress progress;
  CHECK_FALSE(progress.WaitForSubmit(1, std::chrono::milliseconds(10)));

  std::atomic<bool> submitted{true};
  std::jthread waiter([&] { submitted.store(progress.WaitForSubmit(1)); });
  progress.End();
  waiter.join();
  CHECK_FALSE(submitted.load());
}
