/**
 * @file        hid/tap_latch.h
 * @brief       Keeps brief button presses until the title reads the pad
 *
 * @copyright   Copyright (c) 2026 Dwreck
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <chrono>
#include <thread>
#include <utility>

#include <rex/types.h>

namespace rex::hid::detail {

/**
 * Tracks button presses of one user that no read has observed yet. A button pressed and released
 * between two reads is up in both, so the next read reports it down once. Each reading thread keeps
 * its own pending mask so an overlay reading the pad does not consume the title's press. Not thread
 * safe.
 */
class TapLatch {
 public:
  using Clock = std::chrono::steady_clock;

  /** The longest time between two reads of a thread over which a press is kept. */
  static constexpr std::chrono::milliseconds kReaderGap{100};

  /** Adds buttons that went down. */
  void Add(u16 pressed) {
    for (Reader& reader : readers_) {
      reader.pending = static_cast<u16>(reader.pending | pressed);
    }
  }

  /** Discards the pending presses of every reader. */
  void Drop() {
    for (Reader& reader : readers_) {
      reader.pending = 0;
    }
  }

  /**
   * Returns the buttons pressed since the last read of `thread` that are already up in `held`, and
   * clears them. The first read of a thread registers it and returns 0.
   */
  u16 Take(std::thread::id thread, u16 held, Clock::time_point now) {
    Reader* reader = nullptr;
    Reader* oldest = &readers_[0];
    for (Reader& candidate : readers_) {
      if (candidate.thread == thread) {
        reader = &candidate;
        break;
      }
      if (candidate.last_read < oldest->last_read) {
        oldest = &candidate;
      }
    }
    if (!reader) {
      *oldest = Reader{thread, now, 0};
      return 0;
    }
    const bool recent = now - reader->last_read <= kReaderGap;
    reader->last_read = now;
    const u16 pending = std::exchange(reader->pending, u16{0});
    return recent ? static_cast<u16>(pending & ~held) : u16{0};
  }

 private:
  struct Reader {
    std::thread::id thread;
    Clock::time_point last_read;
    u16 pending = 0;
  };

  std::array<Reader, 4> readers_{};
};

}  // namespace rex::hid::detail
