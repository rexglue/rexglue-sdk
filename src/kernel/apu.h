/**
 * @file        kernel/apu.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include <rex/platform.h>
#include <rex/apu/audio_system.h>
#include <rex/platform/lock_order.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/result.h>
#include <rex/kernel/types/status.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex {
namespace kernel {
class TitleRuntime;
}  // namespace kernel
}  // namespace rex

namespace rex::kernel {

class XMADecoder;

/** Owns 8 render client slots, the "Audio Worker" thread and the XMA decoder. */
class APU : public NonCopyable {
 public:
  static constexpr u32 kMaxClients = 8;

  /**
   * Creates the APU.
   *
   * @param runtime The runtime the worker belongs to.
   * @param audio The audio system the clients play through, null when the program has none and
   *        every client is refused.
   */
  APU(TitleRuntime& runtime, rex::apu::IAudioSystem* audio);

  ~APU();

  /**
   * Starts the XMA decoder and the audio worker.
   *
   * @return Ok, or a Runtime error with the decoder status as its code.
   */
  [[nodiscard]] Result<void> Setup();

  /** Stops the worker and the decoder and waits for the worker to end. */
  void StopWorker();

  /** Stops the worker and the decoder and closes every client stream. */
  void Shutdown();

  /**
   * Registers a render client and opens its stream.
   *
   * @param callback Guest function the worker calls once per credit.
   * @param callback_arg Title argument passed to the callback.
   * @return The slot index, or a Runtime error with code X_STATUS_NO_MEMORY when 8 clients are
   *         registered or no guest memory is left, or X_STATUS_UNSUCCESSFUL when the audio system
   *         refuses the stream.
   */
  [[nodiscard]] Result<u32> RegisterClient(u32 callback, u32 callback_arg);

  /**
   * Closes a client stream and drains its credits. While the callback of the client runs, a call
   * from a thread that does not run it returns after that callback.
   *
   * @param index A slot index from RegisterClient.
   * @return True when the index was a client.
   */
  bool UnregisterClient(u32 index);

  /**
   * Submits a title frame of a client.
   *
   * @param index A slot index from RegisterClient.
   * @param samples_ptr Guest address of the frame.
   */
  void SubmitFrame(u32 index, u32 samples_ptr);

  /** Parks or resumes the worker and the XMA decoder. A repeated value returns at once. */
  void SetPaused(bool paused);

  bool IsPaused() const { return paused_.load(); }

  /**
   * Plays silence in place of every frame the clients submit from now on. The next frame of each
   * client fades out, and every played frame still returns its credit.
   */
  void Silence();

  bool IsSilenced() const { return silenced_.load(); }

  XMADecoder& GetXMADecoder() { return *xma_decoder_; }

  /**
   * Returns the channel count of the audio device. The count is 6 or 2, and 2 with no audio system.
   */
  u32 GetOutputChannels() const;

  /** Returns the credits a slot holds. Used by tests. The credits are the semaphore count. */
  u32 CountCredits(u32 index);

  /**
   * Takes a credit without waiting. Used by tests.
   *
   * @return True when a credit was taken.
   */
  bool TakeCredit(u32 index);

 private:
  struct Client {
    rex::apu::AudioStreamID stream{};
    u32 callback = 0;
    u32 callback_arg = 0;
    u32 wrapped_callback_arg = 0;
    bool in_use = false;
    bool refused_logged = false;
    bool faded = false;
  };

  void WorkerMain();
  /**
   * Frees the argument block of a callback that returned when its client is gone and wakes the
   * threads that wait for the callback.
   */
  void FinishCallback();

  TitleRuntime& runtime_;
  rex::apu::IAudioSystem* audio_;
  u32 queued_frames_;
  std::unique_ptr<XMADecoder> xma_decoder_;
  std::atomic<bool> worker_running_{false};
  X_HANDLE worker_thread_ = 0;
  platform::RankedMutex mutex_{rex::platform::lock_rank::kObjectState};
  std::array<Client, kMaxClients> clients_{};
  /** The argument block of the callback that runs, 0 while none does. */
  u32 running_callback_arg_ = 0;
  /** True when UnregisterClient left the block of the running callback to the worker. */
  bool free_running_callback_arg_ = false;
  /** The thread that runs the callback. */
  std::thread::id callback_thread_;
  /** Set when the running callback returns, null while no caller waits for it. */
  std::shared_ptr<platform::Event> callback_returned_;
  std::array<std::unique_ptr<platform::Semaphore>, kMaxClients> semaphores_;
  std::unique_ptr<platform::Event> shutdown_event_;
  std::array<platform::WaitHandle*, kMaxClients + 1> wait_handles_{};
  std::mutex pause_mutex_;
  std::atomic<bool> paused_{false};
  std::atomic<bool> silenced_{false};
  bool parked_ = false;
  platform::Fence pause_fence_;
  std::unique_ptr<platform::Event> resume_event_;
};

}  // namespace rex::kernel
