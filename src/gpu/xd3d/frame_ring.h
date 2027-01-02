/**
 * @file        gpu/xd3d/frame_ring.h
 * @brief       The frames in flight, their command lists, fence, upload memory and deferred destroy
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
#include <chrono>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "gpu/xd3d/command_list.h"
#include "gpu/xd3d/nri.h"

namespace rex::gpu::xd3d {

class HostDevice;

inline constexpr u32 kFrameCount = 2;

struct UploadAllocation {
  u8* memory = nullptr;
  BufferRef buffer;
  nri::Descriptor* view = nullptr;
  u64 address = 0;
  u32 size = 0;
};

// The work between two calls of FrameRing::AdvanceFrame.
struct FrameWork {
  std::chrono::nanoseconds command_thread{};
  std::chrono::nanoseconds gpu_wait{};
  u64 uploaded_bytes = 0;
  u32 draws = 0;
  u32 copies = 0;
};

class FrameRing : public NonCopyable {
 public:
  FrameRing() = default;
  ~FrameRing();

  // command_thread takes the values of gpu.xd3d.command_thread. With a command thread, another
  // thread makes the NRI calls of the lists and submits them.
  [[nodiscard]] Result<void> Create(HostDevice& device, std::string_view command_thread = "off");
  // Ends the command thread after its published records.
  void StopThread();
  // Ends the command thread and leaks its stream, to which a stopped thread of the title can still
  // write.
  void AbandonThread();
  // Any thread. Waits for the submit of the value. False when the queue did not take the list.
  bool WaitForSubmit(u64 value) const;
  // Only after WaitIdle. A lost device leaks its objects.
  void Destroy();

  CommandList* GetList();
  CommandList* GetOpenList() const { return open_; }
  bool IsOpen() const { return open_ != nullptr; }
  u64 GetListNumber() const { return list_number_; }
  // Changes in AdvanceFrame, after which the memory of Allocate can have other data.
  u64 GetFrameNumber() const { return frame_number_; }
  u64 Submit(const nri::FenceSubmitDesc* wait = nullptr,
             const nri::FenceSubmitDesc* signal = nullptr);
  void AdvanceFrame();
  void WaitIdle();
  // Only after WaitIdle and with no open list.
  void DestroyCompleted();
  bool IsComplete(u64 value) const;
  u64 GetSubmitValue() const { return submitted_value_ + 1; }
  nri::Buffer& GetZeroBuffer() const { return *zero_buffer_; }

  UploadAllocation Allocate(u32 size, u32 alignment);
  // Counts an upload to other memory than that of Allocate.
  void CountUpload(u64 size) { work_.uploaded_bytes += size; }
  // After AdvanceFrame. Returns the work since the last call.
  FrameWork TakeWork() { return std::exchange(work_, {}); }

  // Any thread.
  void DestroyDeferred(NRIPtr<nri::Texture> texture);
  void DestroyDeferred(NRIPtr<nri::Descriptor> view);
  void DestroyDeferred(NRIPtr<nri::Buffer> buffer);
  void FreeTextureSlotDeferred(u32 slot);
  void FreeVertexBufferSlotDeferred(u32 slot);

  // Any thread, no lock.
  void DisableLists() { stopped_.store(true); }
  void EnableLists() { stopped_.store(false); }
  bool AreListsDisabled() const { return stopped_.load(); }

 private:
  struct UploadChunk {
    NRIPtr<nri::Buffer> buffer;
    NRIPtr<nri::Descriptor> view;
    u8* memory = nullptr;
    u64 address = 0;
  };
  struct DeferredResources {
    std::vector<NRIPtr<nri::Descriptor>> views;
    std::vector<NRIPtr<nri::Texture>> textures;
    std::vector<NRIPtr<nri::Buffer>> buffers;
    std::vector<u32> texture_slots;
    std::vector<u32> vertex_buffer_slots;
  };
  struct Frame {
    std::vector<std::unique_ptr<CommandList>> lists;
    u32 used = 0;
    u64 value = 0;
    std::vector<UploadChunk> chunks;
    u32 chunk = 0;
    u32 offset = 0;
    DeferredResources deferred;
  };

  [[nodiscard]] bool CreateChunk(UploadChunk& chunk, u64 size);
  // False when the command thread can still use the objects of the value.
  bool WaitForValue(u64 value);
  void Free(DeferredResources& deferred);
  static void Leak(DeferredResources& deferred);
  bool UsesStream() const { return stream_ != nullptr && !direct_; }
  void UseDirectCalls();

  HostDevice* device_ = nullptr;
  NRIPtr<nri::Fence> fence_;
  NRIPtr<nri::Buffer> zero_buffer_;
  // Before the frames, whose lists write to it.
  std::unique_ptr<CommandStream> stream_;
  bool keep_stream_ = false;
  // A lasting change to direct calls, for a command thread that does not keep up.
  bool may_use_direct_calls_ = false;
  bool direct_ = false;
  u32 waiting_frames_ = 0;  // the frames in a row in which the stream was full
  std::array<Frame, kFrameCount> frames_;
  u32 frame_index_ = 0;
  CommandList* open_ = nullptr;
  u64 list_number_ = 0;
  u64 frame_number_ = 0;
  u64 submitted_value_ = 0;
  FrameWork work_;
  std::atomic<bool> stopped_{false};
  std::mutex deferred_mutex_;
};

}  // namespace rex::gpu::xd3d
