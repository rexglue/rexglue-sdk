/**
 * @file        gpu/xd3d/frame_ring.cpp
 * @brief       The frames in flight, their command lists, fence, upload memory and deferred destroy
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/frame_ring.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <utility>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform/perf.h>
#include <rex/platform/thread.h>

#include "gpu/xd3d/host_device.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u64 kUploadChunkSize = u64{16} * 1024 * 1024;
constexpr u64 kZeroBufferSize = 4096;
constexpr u64 kConstantViewSize = 256;
// A command thread that submits nothing for this long hangs in the driver.
constexpr std::chrono::seconds kSubmitTimeout{5};
// The most logical processors with which auto starts no command thread.
constexpr u32 kMaxProcessorsWithoutCommandThread = 6;
// The frames in a row with a full stream after which auto changes to direct calls.
constexpr u32 kFullStreamFramesBeforeDirectCalls = 60;
// DestroyUnused destroys this many textures and buffers of each kind, and all above the limit.
constexpr size_t kDestroysPerFrame = 24;
constexpr size_t kMaxUnusedObjects = 512;

// Takes the objects that one frame destroys.
template <typename T>
std::vector<NRIPtr<T>> TakeUnused(std::deque<NRIPtr<T>>& unused) {
  const size_t excess = unused.size() - std::min(unused.size(), kMaxUnusedObjects);
  const size_t count = std::min(unused.size(), std::max(excess, kDestroysPerFrame));
  const auto end = unused.begin() + static_cast<std::ptrdiff_t>(count);
  std::vector<NRIPtr<T>> taken(std::make_move_iterator(unused.begin()),
                               std::make_move_iterator(end));
  unused.erase(unused.begin(), end);
  return taken;
}

}  // namespace

FrameRing::~FrameRing() {
  Destroy();
}

Result<void> FrameRing::Create(HostDevice& device, std::string_view command_thread) {
  device_ = &device;
  submitted_value_ = 0;
  frame_index_ = 0;
  keep_stream_ = false;
  may_use_direct_calls_ = command_thread == "auto";
  direct_ = false;
  waiting_frames_ = 0;
  const NRIFunctions& nri = GetNRI();

  zero_buffer_ = device.CreateBuffer({.size = kZeroBufferSize,
                                      .structureStride = {},
                                      .usage = nri::BufferUsageBits::VERTEX,
                                      .byteAddress = {},
                                      .shared = {}},
                                     nri::MemoryLocation::HOST_UPLOAD, "zero buffer");
  if (zero_buffer_ == nullptr) {
    return Err(ErrorCategory::kRuntime, "creating the zero buffer failed");
  }
  void* zero = nri.MapBuffer(*zero_buffer_, 0, nri::WHOLE_SIZE);
  if (zero == nullptr) {
    return Err(ErrorCategory::kRuntime, "mapping the zero buffer failed");
  }
  std::memset(zero, 0, kZeroBufferSize);
  nri.UnmapBuffer(*zero_buffer_);

  fence_ = device.CreateFence(0, "frame fence");
  if (fence_ == nullptr) {
    return Err(ErrorCategory::kRuntime, "creating the frame fence failed");
  }
  if (command_thread == "on" ||
      (command_thread == "auto" &&
       rex::platform::GetLogicalProcessorCount() > kMaxProcessorsWithoutCommandThread)) {
    stream_ = std::make_unique<CommandStream>();
    if (!stream_->Start(device)) {
      return Err(ErrorCategory::kRuntime, "creating the command thread failed");
    }
  }
  return Ok();
}

void FrameRing::Destroy() {
  if (device_ == nullptr) {
    return;
  }
  StopThread();
  if (device_->IsLost()) {
    for (Frame& frame : frames_) {
      for (auto& list : frame.lists) {
        Abandon(list);
      }
      for (UploadChunk& chunk : frame.chunks) {
        Abandon(chunk.view);
        Abandon(chunk.buffer);
      }
      Leak(frame.deferred);
    }
    for (auto& texture : unused_textures_) {
      Abandon(texture);
    }
    for (auto& buffer : unused_buffers_) {
      Abandon(buffer);
    }
    unused_textures_.clear();
    unused_buffers_.clear();
    Abandon(fence_);
    Abandon(zero_buffer_);
  } else {
    DestroyCompleted();
  }
  frames_ = {};
  if (stream_ != nullptr && (keep_stream_ || stream_->IsStuck())) {
    Abandon(stream_);
  }
  stream_.reset();
  open_ = nullptr;
  fence_.reset();
  zero_buffer_.reset();
  device_ = nullptr;
}

void FrameRing::StopThread() {
  if (stream_ != nullptr) {
    stream_->Stop();
  }
}

void FrameRing::AbandonThread() {
  StopThread();
  keep_stream_ = true;
}

bool FrameRing::WaitForSubmit(u64 value) const {
  if (stream_ == nullptr) {
    return true;
  }
  SubmitProgress& progress = stream_->GetSubmitProgress();
  return progress.WaitForSubmit(value) && progress.IsSuccessful(value);
}

CommandList* FrameRing::GetList() {
  if (device_ == nullptr || device_->IsLost()) {
    return nullptr;
  }
  if (open_ != nullptr) {
    return open_;
  }
  if (stopped_.load(std::memory_order_acquire)) {
    return nullptr;
  }
  Frame& frame = frames_[frame_index_];
  if (frame.used == frame.lists.size()) {
    auto list = std::make_unique<CommandList>();
    if (!list->Init(*device_, *zero_buffer_, direct_ ? nullptr : stream_.get())) {
      REXGPU_ERROR("Creating a command list failed");
      return nullptr;
    }
    frame.lists.push_back(std::move(list));
  }
  CommandList* list = frame.lists[frame.used].get();
  if (!list->Begin(device_->GetDescriptorPool())) {
    REXGPU_ERROR("Beginning a command list failed");
    return nullptr;
  }
  ++frame.used;
  ++list_number_;
  device_->BindPipelineLayout(*list);
  open_ = list;
  return list;
}

u64 FrameRing::Submit(const nri::FenceSubmitDesc* wait, const nri::FenceSubmitDesc* signal) {
  if (open_ == nullptr) {
    return 0;
  }
  REX_PROFILE_SCOPE("FrameRing::Submit");
  CommandList* list = std::exchange(open_, nullptr);
  const bool lost = device_->IsLost();
  if (UsesStream()) {
    REX_ASSERT(wait == nullptr && signal == nullptr);
    // No End on a lost device, on which an attachment can point into a destroyed texture. The
    // submit is queued all the same, and its value covers the records of the list.
    if (!lost) {
      [[maybe_unused]] const bool queued = list->End();
    }
    const u64 value = ++submitted_value_;
    frames_[frame_index_].value = value;
    stream_->Submit(device_->GetQueue(), *fence_, *list->Buffer(), value);
    return lost ? 0 : value;
  }
  if (lost) {
    return 0;
  }
  if (!list->End()) {
    REXGPU_ERROR("Ending a command list failed");
    device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "command list end");
    return 0;
  }
  const u64 value = submitted_value_ + 1;
  std::array<nri::FenceSubmitDesc, 2> signals{};
  signals[0] = {.fence = fence_.get(), .value = value, .stages = nri::StageBits::ALL};
  u32 signal_count = 1;
  if (signal != nullptr) {
    signals[signal_count++] = *signal;
  }
  const nri::CommandBuffer* const buffer = list->Buffer();
  nri::QueueSubmitDesc submit{};
  submit.waitFences = wait;
  submit.waitFenceNum = wait != nullptr ? 1 : 0;
  submit.commandBuffers = &buffer;
  submit.commandBufferNum = 1;
  submit.signalFences = signals.data();
  submit.signalFenceNum = signal_count;
  const nri::Result result = GetNRI().QueueSubmit(device_->GetQueue(), submit);
  if (result != nri::Result::SUCCESS) {
    REXGPU_ERROR("Queue submit failed with result {}", static_cast<i32>(result));
    device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "queue submit");
    return 0;
  }
  submitted_value_ = value;
  frames_[frame_index_].value = value;
  if (stream_ != nullptr) {
    // After the change to direct calls, a wait for the value still asks the stream.
    stream_->GetSubmitProgress().SetSubmitted(value, true);
  }
  return value;
}

void FrameRing::AdvanceFrame() {
  if (device_ == nullptr) {
    return;
  }
  Submit();
  const u32 next = (frame_index_ + 1) % kFrameCount;
  Frame& frame = frames_[next];
  const bool idle = WaitForValue(frame.value);
  DeferredResources deferred;
  {
    std::lock_guard lock(deferred_mutex_);
    frame_index_ = next;
    deferred = std::exchange(frame.deferred, {});
  }
  if (idle) {
    Free(deferred);
  } else {
    Leak(deferred);
  }
  frame.used = 0;
  frame.chunk = 0;
  frame.offset = 0;
  if (UsesStream()) {
    waiting_frames_ = stream_->TakeFullWaits() != 0 ? waiting_frames_ + 1 : 0;
    if (may_use_direct_calls_ && waiting_frames_ >= kFullStreamFramesBeforeDirectCalls) {
      UseDirectCalls();
    }
  }
}

void FrameRing::UseDirectCalls() {
  // No list is open, and after the last submit the thread has no record left.
  if (!stream_->GetSubmitProgress().WaitForSubmit(submitted_value_)) {
    return;
  }
  direct_ = true;
  for (Frame& frame : frames_) {
    for (auto& list : frame.lists) {
      list->UseDirectCalls();
    }
  }
  REXGPU_WARN(
      "The command thread of the XD3D renderer does not keep up. The render thread makes the "
      "graphics API calls until the program restarts");
}

bool FrameRing::WaitForValue(u64 value) {
  if (value == 0) {
    return true;
  }
  REX_PROFILE_SCOPE("FrameRing::WaitForValue");
  // Also on a lost device, on which the thread can still use the objects of the list.
  if (stream_ != nullptr && !stream_->GetSubmitProgress().WaitForSubmit(value)) {
    return false;
  }
  while (!device_->IsLost() && !IsComplete(value)) {
    GetNRI().Wait(*fence_, value);
    if (!IsComplete(value)) {
      const nri::QueueSubmitDesc submit{};
      device_->CheckDeviceLost(GetNRI().QueueSubmit(device_->GetQueue(), submit),
                               "frame fence wait");
    }
  }
  return true;
}

void FrameRing::WaitIdle() {
  if (device_ == nullptr) {
    return;
  }
  if (stream_ != nullptr &&
      !stream_->GetSubmitProgress().WaitForSubmit(submitted_value_, kSubmitTimeout)) {
    device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "command thread wait");
    stream_->Stop();
  }
  WaitForValue(submitted_value_);
}

bool FrameRing::IsComplete(u64 value) const {
  if (fence_ == nullptr) {
    return true;
  }
  const u64 completed = GetNRI().GetFenceValue(*fence_);
  return completed != UINT64_MAX && completed >= value;
}

void FrameRing::Free(DeferredResources& deferred) {
  // A view is destroyed before its resource.
  deferred.views.clear();
  for (const u32 slot : deferred.texture_slots) {
    device_->FreeTextureSlot(slot);
  }
  for (const u32 slot : deferred.vertex_buffer_slots) {
    device_->FreeVertexBufferSlot(slot);
  }
  std::lock_guard lock(deferred_mutex_);
  std::ranges::move(deferred.textures, std::back_inserter(unused_textures_));
  std::ranges::move(deferred.buffers, std::back_inserter(unused_buffers_));
}

void FrameRing::DestroyUnused() {
  std::vector<NRIPtr<nri::Texture>> textures;
  std::vector<NRIPtr<nri::Buffer>> buffers;
  {
    std::lock_guard lock(deferred_mutex_);
    textures = TakeUnused(unused_textures_);
    buffers = TakeUnused(unused_buffers_);
  }
}

void FrameRing::Leak(DeferredResources& deferred) {
  for (auto& view : deferred.views) {
    Abandon(view);
  }
  for (auto& texture : deferred.textures) {
    Abandon(texture);
  }
  for (auto& buffer : deferred.buffers) {
    Abandon(buffer);
  }
}

void FrameRing::DestroyCompleted() {
  if (device_ == nullptr || device_->IsLost()) {
    return;
  }
  for (Frame& frame : frames_) {
    DeferredResources deferred;
    {
      std::lock_guard lock(deferred_mutex_);
      deferred = std::exchange(frame.deferred, {});
    }
    Free(deferred);
  }
  std::lock_guard lock(deferred_mutex_);
  unused_textures_.clear();
  unused_buffers_.clear();
}

bool FrameRing::CreateChunk(UploadChunk& chunk, u64 size) {
  UploadChunk created;
  created.buffer = device_->CreateBuffer(
      {.size = size,
       .structureStride = {},
       .usage = nri::BufferUsageBits::CONSTANT | nri::BufferUsageBits::VERTEX |
                nri::BufferUsageBits::INDEX | nri::BufferUsageBits::SHADER_RESOURCE,
       .byteAddress = true,
       .shared = {}},
      nri::MemoryLocation::HOST_UPLOAD, "upload chunk");
  if (created.buffer == nullptr) {
    return false;
  }
  created.view = device_->CreateBufferView({.buffer = created.buffer.get(),
                                            .type = nri::BufferView::CONSTANT_BUFFER,
                                            .offset = {},
                                            .size = kConstantViewSize,
                                            .format = {},
                                            .structureStride = {}},
                                           "upload chunk");
  if (created.view == nullptr) {
    return false;
  }
  const NRIFunctions& nri = GetNRI();
  created.memory = static_cast<u8*>(nri.MapBuffer(*created.buffer, 0, nri::WHOLE_SIZE));
  if (created.memory == nullptr) {
    REXGPU_ERROR("Mapping an upload chunk of {} bytes failed", size);
    return false;
  }
  created.address = nri.GetBufferDeviceAddress(*created.buffer);
  chunk = std::move(created);
  return true;
}

UploadAllocation FrameRing::Allocate(u32 size, u32 alignment) {
  if (device_ == nullptr || device_->IsLost() || size == 0) {
    return {};
  }
  if (size > kUploadChunkSize) {
    UploadChunk chunk;
    if (!CreateChunk(chunk, size)) {
      return {};
    }
    const UploadAllocation allocation{.memory = chunk.memory,
                                      .buffer = {chunk.buffer.get(), 0},
                                      .view = chunk.view.get(),
                                      .address = chunk.address,
                                      .size = size};
    DestroyDeferred(std::move(chunk.view));
    DestroyDeferred(std::move(chunk.buffer));
    return allocation;
  }
  Frame& frame = frames_[frame_index_];
  u32 offset = rex::AlignUp(frame.offset, std::max(alignment, 1u));
  if (offset + u64{size} > kUploadChunkSize) {
    ++frame.chunk;
    offset = 0;
  }
  if (frame.chunks.size() <= frame.chunk) {
    frame.chunks.resize(frame.chunk + 1);
  }
  UploadChunk& chunk = frame.chunks[frame.chunk];
  if (chunk.buffer == nullptr && !CreateChunk(chunk, kUploadChunkSize)) {
    return {};
  }
  frame.offset = offset + size;
  return {.memory = chunk.memory + offset,
          .buffer = {chunk.buffer.get(), offset},
          .view = chunk.view.get(),
          .address = chunk.address + offset,
          .size = size};
}

void FrameRing::DestroyDeferred(NRIPtr<nri::Texture> texture) {
  std::lock_guard lock(deferred_mutex_);
  if (texture != nullptr) {
    frames_[frame_index_].deferred.textures.push_back(std::move(texture));
  }
}

void FrameRing::DestroyDeferred(NRIPtr<nri::Descriptor> view) {
  std::lock_guard lock(deferred_mutex_);
  if (view != nullptr) {
    frames_[frame_index_].deferred.views.push_back(std::move(view));
  }
}

void FrameRing::DestroyDeferred(NRIPtr<nri::Buffer> buffer) {
  std::lock_guard lock(deferred_mutex_);
  if (buffer != nullptr) {
    frames_[frame_index_].deferred.buffers.push_back(std::move(buffer));
  }
}

void FrameRing::FreeTextureSlotDeferred(u32 slot) {
  std::lock_guard lock(deferred_mutex_);
  frames_[frame_index_].deferred.texture_slots.push_back(slot);
}

void FrameRing::FreeVertexBufferSlotDeferred(u32 slot) {
  std::lock_guard lock(deferred_mutex_);
  frames_[frame_index_].deferred.vertex_buffer_slots.push_back(slot);
}

}  // namespace rex::gpu::xd3d
