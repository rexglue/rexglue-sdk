/**
 * @file        gpu/xd3d/command_ring.h
 * @brief       The ring of command records between two threads, and the submit values of its reader
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/platform/perf.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::gpu::xd3d {

enum class CommandType : u8 {
  kPadding,
  kList,
  kEndList,
  kSubmit,
  kPipelineLayout,
  kDescriptorSet,
  kRootDescriptor,
  kRootConstants,
  kPipeline,
  kViewport,
  kScissor,
  kStencilReference,
  kBlendConstants,
  kVertexBuffers,
  kIndexBuffer,
  kDraw,
  kDrawIndexed,
  kClear,
  kBeginRendering,
  kEndRendering,
  kBarrier,
  kCopyTexture,
  kCopyBuffer,
  kZeroBuffer,
  kUploadTexture,
  kBeginAnnotation,
  kEndAnnotation,
  kResetQueries,
  kBeginQuery,
  kBeginNativeQuery,
  kEndQuery,
  kCopyQueries,
};

struct alignas(8) CommandHeader {
  CommandType type;
  u16 count;
  // Bytes of the record with this header, a multiple of 8.
  u32 size;
};
static_assert(sizeof(CommandHeader) == 8);

// A ring of command records. One thread writes at a time, and one thread reads. Only the writer
// publishes records and wakes the reader. After a stop, the writer never sleeps, and no record from
// its first dropped one on reaches the reader.
class CommandRing : public NonCopyable {
 public:
  // The size is a power of two, and no record is larger.
  explicit CommandRing(u64 ring_bytes)
      : ring_bytes_(ring_bytes),
        mask_(ring_bytes - 1),
        publish_bytes_(ring_bytes / 128),
        wake_bytes_(ring_bytes / 16),
        memory_(std::make_unique<u64[]>(ring_bytes / sizeof(u64))),
        base_(reinterpret_cast<std::byte*>(memory_.get())) {
    REX_ASSERT(std::has_single_bit(ring_bytes));
  }

  // Writer. Memory for one record of size bytes, a multiple of 8.
  std::byte* Reserve(u32 size) {
    if (position_ + size > limit_) [[unlikely]] {
      return MakeRoom(size);
    }
    std::byte* const memory = base_ + (position_ & mask_);
    position_ += size;
    return memory;
  }
  // Writer. Makes the records so far visible to the reader and wakes it.
  void Publish();
  // Writer. Returns the wakes of the reader since the last call.
  u32 TakeWakes() { return std::exchange(wakes_, 0); }
  // Writer. Returns the waits for room since the last call.
  u32 TakeFullWaits() { return std::exchange(full_waits_, 0); }

  // Any thread.
  void Stop();
  // Any thread. Returns the time that the reader worked on records since the last call.
  std::chrono::nanoseconds TakeBusyTime() {
    return std::chrono::nanoseconds(busy_ns_.exchange(0, std::memory_order_relaxed));
  }

  // Reader. Calls handler for each record. Returns after a stop when no published record is left,
  // or when handler returns false.
  template <typename Handler>
  void Read(Handler handler);

 private:
  std::byte* MakeRoom(u32 size);
  // False after a stop.
  bool WaitForRoom(u64 bytes);
  std::byte* Drop(u32 size);
  void Release(u64 read);

  const u64 ring_bytes_;
  const u64 mask_;
  const u64 publish_bytes_;
  const u64 wake_bytes_;
  std::unique_ptr<u64[]> memory_;
  std::byte* base_;

  // Writer only.
  alignas(64) u64 position_ = 0;
  u64 limit_ = 0;
  u64 read_cache_ = 0;
  u64 published_position_ = 0;
  u32 wakes_ = 0;
  u32 full_waits_ = 0;
  std::vector<u64> dropped_;

  alignas(64) std::atomic<u64> published_{0};
  alignas(64) std::atomic<u64> read_{0};
  alignas(64) std::atomic<u32> reader_waiting_{0};
  std::atomic<u32> writer_waiting_{0};
  std::atomic<i64> busy_ns_{0};
  std::atomic<bool> stop_{false};
};

// The submit values that the reader of a ring completed, for any thread to wait on.
class SubmitProgress : public NonCopyable {
 public:
  // From the thread that submitted the list of the value, or skipped it.
  void SetSubmitted(u64 value, bool succeeded);
  bool IsSubmitted(u64 value) const { return submitted_.load(std::memory_order_acquire) >= value; }
  // After IsSubmitted. True when the queue took the list of the value.
  bool IsSuccessful(u64 value) const { return succeeded_.load(std::memory_order_acquire) >= value; }
  // False when End was called or the limit passed before the submit.
  bool WaitForSubmit(u64 value, std::chrono::milliseconds limit = std::chrono::milliseconds::max());
  // No submit follows. Releases the waiting threads.
  void End();
  // Returns the waits since the last call.
  u32 TakeWaits() { return waits_.exchange(0, std::memory_order_relaxed); }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool ended_ = false;  // under mutex_
  std::atomic<u64> submitted_{0};
  std::atomic<u64> succeeded_{0};
  std::atomic<u32> waits_{0};
};

inline std::byte* CommandRing::MakeRoom(u32 size) {
  REX_ASSERT(size <= ring_bytes_);
  if (stop_.load()) {
    return Drop(size);
  }
  // A record does not cross the end of the ring. The padding before it gets room of its own, or a
  // large record would need more than the ring.
  if (const u64 offset = position_ & mask_; offset + size > ring_bytes_) {
    const u32 padding = static_cast<u32>(ring_bytes_ - offset);
    if (!WaitForRoom(padding)) {
      return Drop(size);
    }
    ::new (base_ + offset)
        CommandHeader{.type = CommandType::kPadding, .count = 0, .size = padding};
    position_ += padding;
  }
  if (!WaitForRoom(size)) {
    return Drop(size);
  }
  // The records before this one are complete.
  if (position_ + size - published_position_ > publish_bytes_) {
    if (position_ - read_.load(std::memory_order_relaxed) >= wake_bytes_) {
      Publish();
    } else {
      published_.store(position_, std::memory_order_release);
      published_position_ = position_;
    }
  }
  const u64 ring_end = (position_ | mask_) + 1;
  limit_ = std::max(position_ + size, std::min({published_position_ + publish_bytes_,
                                                read_cache_ + ring_bytes_, ring_end}));
  std::byte* const memory = base_ + (position_ & mask_);
  position_ += size;
  return memory;
}

inline bool CommandRing::WaitForRoom(u64 bytes) {
  if (position_ + bytes - read_cache_ <= ring_bytes_) {
    return true;
  }
  read_cache_ = read_.load(std::memory_order_acquire);
  if (position_ + bytes - read_cache_ <= ring_bytes_) {
    return true;
  }
  Publish();
  ++full_waits_;
  // More than the record needs, to wait less often.
  const u64 target = std::max(bytes, wake_bytes_);
  bool room = false;
  while (!room && !stop_.load()) {
    writer_waiting_.store(1);
    read_cache_ = read_.load();
    room = ring_bytes_ - (position_ - read_cache_) >= target;
    if (!room && !stop_.load()) {
      writer_waiting_.wait(1);
    }
  }
  writer_waiting_.store(0, std::memory_order_relaxed);
  return room;
}

inline std::byte* CommandRing::Drop(u32 size) {
  // Every later record comes here too.
  limit_ = position_;
  if (dropped_.size() < size / sizeof(u64)) {
    dropped_.resize(size / sizeof(u64));
  }
  return reinterpret_cast<std::byte*>(dropped_.data());
}

inline void CommandRing::Publish() {
  // After a dropped record, no later one may run.
  if (stop_.load()) {
    return;
  }
  published_position_ = position_;
  // On x86 the exchange is a locked instruction. It also writes out the upload memory, which comes
  // before the submit on the other thread.
  published_.exchange(position_);
  if (reader_waiting_.load() != 0) {
    reader_waiting_.store(0);
    reader_waiting_.notify_one();
    ++wakes_;
  }
}

inline void CommandRing::Stop() {
  stop_.store(true);
  reader_waiting_.store(0);
  reader_waiting_.notify_one();
  writer_waiting_.store(0);
  writer_waiting_.notify_one();
}

template <typename Handler>
void CommandRing::Read(Handler handler) {
  u64 read = read_.load(std::memory_order_relaxed);
  for (;;) {
    // Before the position, which a writer publishes before it stops the ring.
    const bool stopping = stop_.load();
    const u64 end = published_.load(std::memory_order_acquire);
    if (read == end) {
      if (stopping) {
        return;
      }
      reader_waiting_.store(1);
      if (published_.load() == read && !stop_.load()) {
        reader_waiting_.wait(1);
      }
      reader_waiting_.store(0, std::memory_order_relaxed);
      continue;
    }
    REX_PROFILE_SCOPE("CommandRing::Read");
    const auto start = std::chrono::steady_clock::now();
    u64 released = read;
    while (read != end) {
      const auto& header = *reinterpret_cast<const CommandHeader*>(base_ + (read & mask_));
      if (header.type != CommandType::kPadding && !handler(header)) {
        return;
      }
      read += header.size;
      if (read - released >= publish_bytes_) {
        Release(read);
        released = read;
      }
    }
    const std::chrono::nanoseconds busy = std::chrono::steady_clock::now() - start;
    busy_ns_.fetch_add(busy.count(), std::memory_order_relaxed);
    Release(read);
  }
}

inline void CommandRing::Release(u64 read) {
  read_.store(read);
  if (writer_waiting_.load() != 0) {
    writer_waiting_.store(0);
    writer_waiting_.notify_one();
  }
}

inline void SubmitProgress::SetSubmitted(u64 value, bool succeeded) {
  {
    std::lock_guard lock(mutex_);
    if (succeeded) {
      succeeded_.store(value, std::memory_order_release);
    }
    submitted_.store(value, std::memory_order_release);
  }
  changed_.notify_all();
}

inline bool SubmitProgress::WaitForSubmit(u64 value, std::chrono::milliseconds limit) {
  if (IsSubmitted(value)) {
    return true;
  }
  waits_.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock lock(mutex_);
  const auto done = [this, value] { return IsSubmitted(value) || ended_; };
  if (limit == std::chrono::milliseconds::max()) {
    changed_.wait(lock, done);
  } else {
    changed_.wait_for(lock, limit, done);
  }
  return IsSubmitted(value);
}

inline void SubmitProgress::End() {
  {
    std::lock_guard lock(mutex_);
    ended_ = true;
  }
  changed_.notify_all();
}

}  // namespace rex::gpu::xd3d
