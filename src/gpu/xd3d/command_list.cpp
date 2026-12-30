/**
 * @file        gpu/xd3d/command_list.cpp
 * @brief       A command list with its render pass and barrier tracking
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/command_list.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/module.h>
#include <rex/platform/dynlib.h>
#include <rex/platform/perf.h>

#include "gpu/xd3d/host_device.h"
#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr std::chrono::seconds kStopTimeout{5};
// The guest threads run on logical processors 0 to 5.
constexpr u64 kGuestProcessors = 0x3F;
constexpr size_t kMaxNameBytes = 1024;
constexpr size_t kMaxRectsPerRecord = 1024;

template <CommandType Type>
struct alignas(8) EmptyCommand {
  static constexpr CommandType kType = Type;
  CommandHeader header;
};
using EndListCommand = EmptyCommand<CommandType::kEndList>;
using EndRenderingCommand = EmptyCommand<CommandType::kEndRendering>;
using BeginAnnotationCommand = EmptyCommand<CommandType::kBeginAnnotation>;
using EndAnnotationCommand = EmptyCommand<CommandType::kEndAnnotation>;

struct alignas(8) ListCommand {
  static constexpr CommandType kType = CommandType::kList;
  CommandHeader header;
  nri::CommandBuffer* buffer;
};

struct alignas(8) SubmitCommand {
  static constexpr CommandType kType = CommandType::kSubmit;
  CommandHeader header;
  nri::Queue* queue;
  nri::Fence* fence;
  nri::CommandBuffer* buffer;
  u64 value;
};

struct alignas(8) PipelineLayoutCommand {
  static constexpr CommandType kType = CommandType::kPipelineLayout;
  CommandHeader header;
  const nri::PipelineLayout* layout;
};

struct alignas(8) DescriptorSetCommand {
  static constexpr CommandType kType = CommandType::kDescriptorSet;
  CommandHeader header;
  nri::SetDescriptorSetDesc desc;
};

struct alignas(8) RootDescriptorCommand {
  static constexpr CommandType kType = CommandType::kRootDescriptor;
  CommandHeader header;
  nri::SetRootDescriptorDesc desc;
};

// The constants follow the record.
struct alignas(8) RootConstantsCommand {
  static constexpr CommandType kType = CommandType::kRootConstants;
  CommandHeader header;
  nri::SetRootConstantsDesc desc;
};

struct alignas(8) PipelineCommand {
  static constexpr CommandType kType = CommandType::kPipeline;
  CommandHeader header;
  const nri::Pipeline* pipeline;
};

struct alignas(8) ViewportCommand {
  static constexpr CommandType kType = CommandType::kViewport;
  CommandHeader header;
  nri::Viewport viewport;
};

struct alignas(8) ScissorCommand {
  static constexpr CommandType kType = CommandType::kScissor;
  CommandHeader header;
  nri::Rect rect;
};

struct alignas(8) StencilReferenceCommand {
  static constexpr CommandType kType = CommandType::kStencilReference;
  CommandHeader header;
  u8 reference;
};

struct alignas(8) BlendConstantsCommand {
  static constexpr CommandType kType = CommandType::kBlendConstants;
  CommandHeader header;
  nri::Color32f color;
};

// header.count views follow the record.
struct alignas(8) VertexBuffersCommand {
  static constexpr CommandType kType = CommandType::kVertexBuffers;
  CommandHeader header;
  u32 first;
};

struct alignas(8) IndexBufferCommand {
  static constexpr CommandType kType = CommandType::kIndexBuffer;
  CommandHeader header;
  nri::Buffer* buffer;
  u64 offset;
  nri::IndexType type;
};

struct alignas(8) DrawCommand {
  static constexpr CommandType kType = CommandType::kDraw;
  CommandHeader header;
  nri::DrawDesc draw;
};

struct alignas(8) DrawIndexedCommand {
  static constexpr CommandType kType = CommandType::kDrawIndexed;
  CommandHeader header;
  nri::DrawIndexedDesc draw;
};

// header.count clears follow the record, then rect_count rectangles.
struct alignas(8) ClearCommand {
  static constexpr CommandType kType = CommandType::kClear;
  CommandHeader header;
  u32 rect_count;
};

// pass.colorNum color attachments follow the record.
struct alignas(8) BeginRenderingCommand {
  static constexpr CommandType kType = CommandType::kBeginRendering;
  CommandHeader header;
  nri::RenderingDesc pass;
};

// buffer_count buffer barriers follow the record, then texture_count texture barriers.
struct alignas(8) BarrierCommand {
  static constexpr CommandType kType = CommandType::kBarrier;
  CommandHeader header;
  u32 buffer_count;
  u32 texture_count;
};

struct alignas(8) CopyTextureCommand {
  static constexpr CommandType kType = CommandType::kCopyTexture;
  CommandHeader header;
  nri::Texture* destination;
  nri::Texture* source;
  nri::TextureRegionDesc destination_region;
  nri::TextureRegionDesc source_region;
  bool has_destination_region;
  bool has_source_region;
};

struct alignas(8) CopyBufferCommand {
  static constexpr CommandType kType = CommandType::kCopyBuffer;
  CommandHeader header;
  BufferRef destination;
  BufferRef source;
  u64 size;
};

struct alignas(8) ZeroBufferCommand {
  static constexpr CommandType kType = CommandType::kZeroBuffer;
  CommandHeader header;
  BufferRef destination;
  u64 size;
};

struct alignas(8) UploadTextureCommand {
  static constexpr CommandType kType = CommandType::kUploadTexture;
  CommandHeader header;
  nri::Texture* destination;
  nri::Buffer* source;
  nri::TextureRegionDesc region;
  nri::TextureDataLayoutDesc data;
};

struct alignas(8) ResetQueriesCommand {
  static constexpr CommandType kType = CommandType::kResetQueries;
  CommandHeader header;
  nri::QueryPool* pool;
  u32 first;
  u32 count;
};

struct alignas(8) BeginQueryCommand {
  static constexpr CommandType kType = CommandType::kBeginQuery;
  CommandHeader header;
  nri::QueryPool* pool;
  u32 index;
};

struct alignas(8) BeginNativeQueryCommand {
  static constexpr CommandType kType = CommandType::kBeginNativeQuery;
  CommandHeader header;
  NativeQueryBegin begin;
  const void* context;
  u32 index;
};

struct alignas(8) EndQueryCommand {
  static constexpr CommandType kType = CommandType::kEndQuery;
  CommandHeader header;
  nri::QueryPool* pool;
  u32 index;
};

struct alignas(8) CopyQueriesCommand {
  static constexpr CommandType kType = CommandType::kCopyQueries;
  CommandHeader header;
  const nri::QueryPool* pool;
  u32 first;
  u32 count;
  BufferRef destination;
};

template <typename T>
const T& As(const CommandHeader& header) {
  return *reinterpret_cast<const T*>(&header);
}

// The data after a record. Every record has a size that is a multiple of 8.
template <typename T, typename Record>
const T* Trailing(const Record& record) {
  return reinterpret_cast<const T*>(&record + 1);
}

template <typename T, typename Record>
T* WritableTrailing(Record* record) {
  return reinterpret_cast<T*>(record + 1);
}

// False when the command buffer did not end.
bool Execute(const NRIFunctions& nri, nri::CommandBuffer& buffer, const CommandHeader& header) {
  switch (header.type) {
    case CommandType::kPadding:
    case CommandType::kList:
    case CommandType::kSubmit:
      break;
    case CommandType::kEndList:
      return nri.EndCommandBuffer(buffer) == nri::Result::SUCCESS;
    case CommandType::kPipelineLayout:
      nri.CmdSetPipelineLayout(buffer, nri::BindPoint::GRAPHICS,
                               *As<PipelineLayoutCommand>(header).layout);
      break;
    case CommandType::kDescriptorSet:
      nri.CmdSetDescriptorSet(buffer, As<DescriptorSetCommand>(header).desc);
      break;
    case CommandType::kRootDescriptor:
      nri.CmdSetRootDescriptor(buffer, As<RootDescriptorCommand>(header).desc);
      break;
    case CommandType::kRootConstants: {
      const auto& command = As<RootConstantsCommand>(header);
      nri::SetRootConstantsDesc desc = command.desc;
      desc.data = Trailing<u8>(command);
      nri.CmdSetRootConstants(buffer, desc);
      break;
    }
    case CommandType::kPipeline:
      nri.CmdSetPipeline(buffer, *As<PipelineCommand>(header).pipeline);
      break;
    case CommandType::kViewport:
      nri.CmdSetViewports(buffer, &As<ViewportCommand>(header).viewport, 1);
      break;
    case CommandType::kScissor:
      nri.CmdSetScissors(buffer, &As<ScissorCommand>(header).rect, 1);
      break;
    case CommandType::kStencilReference: {
      const u8 reference = As<StencilReferenceCommand>(header).reference;
      nri.CmdSetStencilReference(buffer, reference, reference);
      break;
    }
    case CommandType::kBlendConstants:
      nri.CmdSetBlendConstants(buffer, As<BlendConstantsCommand>(header).color);
      break;
    case CommandType::kVertexBuffers: {
      const auto& command = As<VertexBuffersCommand>(header);
      nri.CmdSetVertexBuffers(buffer, command.first, Trailing<nri::VertexBufferDesc>(command),
                              header.count);
      break;
    }
    case CommandType::kIndexBuffer: {
      const auto& command = As<IndexBufferCommand>(header);
      nri.CmdSetIndexBuffer(buffer, *command.buffer, command.offset, command.type);
      break;
    }
    case CommandType::kDraw:
      nri.CmdDraw(buffer, As<DrawCommand>(header).draw);
      break;
    case CommandType::kDrawIndexed:
      nri.CmdDrawIndexed(buffer, As<DrawIndexedCommand>(header).draw);
      break;
    case CommandType::kClear: {
      const auto& command = As<ClearCommand>(header);
      const auto* clears = Trailing<nri::ClearAttachmentDesc>(command);
      const auto* rects = reinterpret_cast<const nri::Rect*>(clears + header.count);
      nri.CmdClearAttachments(buffer, clears, header.count,
                              command.rect_count != 0 ? rects : nullptr, command.rect_count);
      break;
    }
    case CommandType::kBeginRendering: {
      const auto& command = As<BeginRenderingCommand>(header);
      nri::RenderingDesc pass = command.pass;
      pass.colors = pass.colorNum != 0 ? Trailing<nri::AttachmentDesc>(command) : nullptr;
      nri.CmdBeginRendering(buffer, pass);
      break;
    }
    case CommandType::kEndRendering:
      nri.CmdEndRendering(buffer);
      break;
    case CommandType::kBarrier: {
      const auto& command = As<BarrierCommand>(header);
      const auto* buffers = Trailing<nri::BufferBarrierDesc>(command);
      nri::BarrierDesc barriers{};
      barriers.buffers = buffers;
      barriers.bufferNum = command.buffer_count;
      barriers.textures =
          reinterpret_cast<const nri::TextureBarrierDesc*>(buffers + command.buffer_count);
      barriers.textureNum = command.texture_count;
      nri.CmdBarrier(buffer, barriers);
      break;
    }
    case CommandType::kCopyTexture: {
      const auto& command = As<CopyTextureCommand>(header);
      nri.CmdCopyTexture(buffer, *command.destination,
                         command.has_destination_region ? &command.destination_region : nullptr,
                         *command.source,
                         command.has_source_region ? &command.source_region : nullptr);
      break;
    }
    case CommandType::kCopyBuffer: {
      const auto& command = As<CopyBufferCommand>(header);
      nri.CmdCopyBuffer(buffer, *command.destination.buffer, command.destination.offset,
                        *command.source.buffer, command.source.offset, command.size);
      break;
    }
    case CommandType::kZeroBuffer: {
      const auto& command = As<ZeroBufferCommand>(header);
      nri.CmdZeroBuffer(buffer, *command.destination.buffer, command.destination.offset,
                        command.size);
      break;
    }
    case CommandType::kUploadTexture: {
      const auto& command = As<UploadTextureCommand>(header);
      nri.CmdUploadBufferToTexture(buffer, *command.destination, command.region, *command.source,
                                   command.data);
      break;
    }
    case CommandType::kBeginAnnotation:
      nri.CmdBeginAnnotation(buffer, Trailing<char>(As<BeginAnnotationCommand>(header)),
                             nri::BGRA_UNUSED);
      break;
    case CommandType::kEndAnnotation:
      nri.CmdEndAnnotation(buffer);
      break;
    case CommandType::kResetQueries: {
      const auto& command = As<ResetQueriesCommand>(header);
      nri.CmdResetQueries(buffer, *command.pool, command.first, command.count);
      break;
    }
    case CommandType::kBeginQuery: {
      const auto& command = As<BeginQueryCommand>(header);
      nri.CmdBeginQuery(buffer, *command.pool, command.index);
      break;
    }
    case CommandType::kBeginNativeQuery: {
      const auto& command = As<BeginNativeQueryCommand>(header);
      command.begin(command.context, buffer, command.index);
      break;
    }
    case CommandType::kEndQuery: {
      const auto& command = As<EndQueryCommand>(header);
      nri.CmdEndQuery(buffer, *command.pool, command.index);
      break;
    }
    case CommandType::kCopyQueries: {
      const auto& command = As<CopyQueriesCommand>(header);
      nri.CmdCopyQueries(buffer, *command.pool, command.first, command.count,
                         *command.destination.buffer, command.destination.offset);
      break;
    }
  }
  return true;
}

template <typename T>
T* NewRecord(std::byte* memory, u32 size) {
  static_assert(alignof(T) <= 8 && sizeof(T) % 8 == 0);
  T* const record = ::new (memory) T;
  record->header = {.type = T::kType, .count = 0, .size = size};
  return record;
}

}  // namespace

CommandStream::CommandStream(u64 ring_bytes)
    : ring_bytes_(ring_bytes),
      mask_(ring_bytes - 1),
      publish_bytes_(ring_bytes / 128),
      wake_bytes_(ring_bytes / 16),
      memory_(std::make_unique<u64[]>(ring_bytes / sizeof(u64))),
      ring_(reinterpret_cast<std::byte*>(memory_.get())) {
  REX_ASSERT(std::has_single_bit(ring_bytes));
}

CommandStream::~CommandStream() {
  Stop();
}

bool CommandStream::Start(HostDevice& device) {
  device_ = &device;
  thread_ = rex::platform::Thread::Create({}, [this] { Run(); });
  if (thread_ == nullptr) {
    return false;
  }
  const u64 others = thread_->GetAffinityMask() & ~kGuestProcessors;
  if (others != 0) {
    thread_->SetAffinityMask(others);
  }
  return true;
}

void CommandStream::Stop() {
  if (thread_ == nullptr) {
    return;
  }
  stop_.store(true);
  worker_waiting_.store(0);
  worker_waiting_.notify_one();
  writer_waiting_.store(0);
  writer_waiting_.notify_one();
  if (rex::platform::Wait(thread_.get(), false, kStopTimeout) ==
      rex::platform::WaitResult::kSuccess) {
    thread_.reset();
  } else {
    stuck_.store(true);
    REXGPU_ERROR(
        "The command thread of the XD3D renderer did not end. Restart the program before you load "
        "another title");
    device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "command thread stop");
    // The thread can return into this library after the module unloads.
    auto library = std::make_unique<rex::platform::DynamicLibrary>();
    if (!library->LoadNamed(rex::modules::kGraphicsXD3D.GetText())) {
      REXGPU_ERROR("{}", library->GetLastError());
    }
    Abandon(library);
    Abandon(thread_);
  }
  {
    std::lock_guard lock(submit_mutex_);
    ended_ = true;
  }
  submit_done_.notify_all();
}

std::byte* CommandStream::MakeRoom(u32 size) {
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
    ::new (ring_ + offset)
        CommandHeader{.type = CommandType::kPadding, .count = 0, .size = padding};
    position_ += padding;
  }
  if (!WaitForRoom(size)) {
    return Drop(size);
  }
  // The records before this one are complete.
  if (position_ + size - published_position_ > publish_bytes_) {
    if (position_ - read_.load(std::memory_order_relaxed) >= wake_bytes_) {
      Wake();
    } else {
      published_.store(position_, std::memory_order_release);
      published_position_ = position_;
    }
  }
  const u64 ring_end = (position_ | mask_) + 1;
  limit_ = std::max(position_ + size, std::min({published_position_ + publish_bytes_,
                                                read_cache_ + ring_bytes_, ring_end}));
  std::byte* const memory = ring_ + (position_ & mask_);
  position_ += size;
  return memory;
}

bool CommandStream::WaitForRoom(u64 bytes) {
  if (position_ + bytes - read_cache_ <= ring_bytes_) {
    return true;
  }
  read_cache_ = read_.load(std::memory_order_acquire);
  if (position_ + bytes - read_cache_ <= ring_bytes_) {
    return true;
  }
  Wake();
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

std::byte* CommandStream::Drop(u32 size) {
  // Every later record comes here too.
  limit_ = position_;
  if (dropped_.size() < size / sizeof(u64)) {
    dropped_.resize(size / sizeof(u64));
  }
  return reinterpret_cast<std::byte*>(dropped_.data());
}

void CommandStream::Wake() {
  // After a dropped record, no later one may run.
  if (stop_.load()) {
    return;
  }
  published_position_ = position_;
  // On x86 the exchange is a locked instruction. It also writes out the upload memory, which comes
  // before the submit on the other thread.
  published_.exchange(position_);
  if (worker_waiting_.load() != 0) {
    worker_waiting_.store(0);
    worker_waiting_.notify_one();
    ++wakes_;
  }
}

void CommandStream::Submit(nri::Queue& queue, nri::Fence& fence, nri::CommandBuffer& buffer,
                           u64 value) {
  constexpr u32 kSize = sizeof(SubmitCommand);
  auto* command = NewRecord<SubmitCommand>(Reserve(kSize), kSize);
  command->queue = &queue;
  command->fence = &fence;
  command->buffer = &buffer;
  command->value = value;
  Wake();
}

u32 CommandStream::TakeFullWaits() {
  REX_PROFILE_PLOT("gpu/xd3d/command_wakes", wakes_);
  REX_PROFILE_PLOT("gpu/xd3d/command_full_waits", full_waits_);
  REX_PROFILE_PLOT("gpu/xd3d/command_submit_waits",
                   submit_waits_.exchange(0, std::memory_order_relaxed));
  wakes_ = 0;
  return std::exchange(full_waits_, 0);
}

void CommandStream::SetSubmitted(u64 value, bool succeeded) {
  {
    std::lock_guard lock(submit_mutex_);
    if (succeeded) {
      succeeded_.store(value, std::memory_order_release);
    }
    submitted_.store(value, std::memory_order_release);
  }
  submit_done_.notify_all();
}

bool CommandStream::WaitForSubmit(u64 value, std::chrono::milliseconds limit) {
  if (IsSubmitted(value)) {
    return true;
  }
  submit_waits_.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock lock(submit_mutex_);
  const auto done = [this, value] { return IsSubmitted(value) || ended_; };
  if (limit == std::chrono::milliseconds::max()) {
    submit_done_.wait(lock, done);
  } else {
    submit_done_.wait_for(lock, limit, done);
  }
  return IsSubmitted(value);
}

void CommandStream::Run() {
  rex::platform::SetCurrentThreadName("xd3d commands");
  REX_PROFILE_THREAD("xd3d commands");
  const NRIFunctions& nri = GetNRI();
  nri::CommandBuffer* buffer = nullptr;
  u64 read = 0;
  for (;;) {
    // Before the position, which a writer publishes before it stops the thread.
    const bool stopping = stop_.load();
    const u64 end = published_.load(std::memory_order_acquire);
    if (read == end) {
      if (stopping) {
        break;
      }
      worker_waiting_.store(1);
      if (published_.load() == read && !stop_.load()) {
        worker_waiting_.wait(1);
      }
      worker_waiting_.store(0, std::memory_order_relaxed);
      continue;
    }
    REX_PROFILE_SCOPE("CommandStream::Run");
    u64 released = read;
    while (read != end) {
      // After a stop that did not end the thread, the device can be gone.
      if (IsStuck()) {
        return;
      }
      const auto& header = *reinterpret_cast<const CommandHeader*>(ring_ + (read & mask_));
      if (header.type == CommandType::kList) {
        buffer = As<ListCommand>(header).buffer;
      } else if (header.type == CommandType::kSubmit) {
        const auto& command = As<SubmitCommand>(header);
        RunSubmit(*command.queue, *command.fence, *command.buffer, command.value);
      } else if (header.type != CommandType::kPadding && !device_->IsLost() &&
                 !Execute(nri, *buffer, header) && !IsStuck()) {
        REXGPU_ERROR("Ending a command list failed");
        device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "command list end");
      }
      read += header.size;
      if (read - released >= publish_bytes_) {
        Release(read);
        released = read;
      }
    }
    Release(read);
  }
}

void CommandStream::Release(u64 read) {
  read_.store(read);
  if (writer_waiting_.load() != 0) {
    writer_waiting_.store(0);
    writer_waiting_.notify_one();
  }
}

void CommandStream::RunSubmit(nri::Queue& queue, nri::Fence& fence, nri::CommandBuffer& buffer,
                              u64 value) {
  REX_PROFILE_SCOPE("CommandStream::RunSubmit");
  bool succeeded = false;
  if (!device_->IsLost()) {
    const nri::FenceSubmitDesc signal{
        .fence = &fence, .value = value, .stages = nri::StageBits::ALL};
    const nri::CommandBuffer* const buffers = &buffer;
    nri::QueueSubmitDesc submit{};
    submit.commandBuffers = &buffers;
    submit.commandBufferNum = 1;
    submit.signalFences = &signal;
    submit.signalFenceNum = 1;
    const nri::Result result = GetNRI().QueueSubmit(queue, submit);
    succeeded = result == nri::Result::SUCCESS;
    if (!succeeded && !IsStuck()) {
      REXGPU_ERROR("Queue submit failed with result {}", static_cast<i32>(result));
      // The fence never gets this value, so no wait on it can end otherwise.
      device_->CheckDeviceLost(nri::Result::DEVICE_LOST, "queue submit");
    }
  }
  // Also without a submit, so that no wait for it hangs.
  SetSubmitted(value, succeeded);
}

template <typename T>
T* CommandList::Add(size_t extra) {
  const u32 size = static_cast<u32>((sizeof(T) + extra + 7) & ~size_t{7});
  std::byte* memory = nullptr;
  if (stream_ != nullptr) {
    memory = stream_->Reserve(size);
  } else {
    if (record_.size() < size / sizeof(u64)) {
      record_.resize(size / sizeof(u64));
    }
    memory = reinterpret_cast<std::byte*>(record_.data());
  }
  return NewRecord<T>(memory, size);
}

bool CommandList::Finish(const CommandHeader& header) {
  return stream_ != nullptr || Execute(GetNRI(), *buffer_, header);
}

bool CommandList::Init(HostDevice& device, nri::Buffer& zero_buffer, CommandStream* stream) {
  const NRIFunctions& nri = GetNRI();
  zero_buffer_ = &zero_buffer;
  stream_ = stream;
  vulkan_ = device.IsVulkan();

  nri::CommandAllocator* allocator = nullptr;
  if (nri.CreateCommandAllocator(device.GetQueue(), allocator) != nri::Result::SUCCESS) {
    return false;
  }
  allocator_.reset(allocator);

  nri::CommandBuffer* buffer = nullptr;
  if (nri.CreateCommandBuffer(*allocator, buffer) != nri::Result::SUCCESS) {
    return false;
  }
  buffer_.reset(buffer);
  return true;
}

bool CommandList::Begin(const nri::DescriptorPool& pool) {
  const NRIFunctions& nri = GetNRI();
  colors_ = {};
  color_count_ = 0;
  depth_ = {};
  pass_open_ = false;
  clear_colors_ = {};
  clear_depth_.reset();
  clear_stencil_.reset();
  viewport_.reset();
  scissor_.reset();
  pipeline_ = nullptr;
  stencil_reference_.reset();
  blend_constants_.reset();
  vertex_buffers_ = {};
  index_buffer_ = {};
  root_descriptors_ = {};
  root_addresses_ = {};
  texture_barriers_.clear();
  buffer_barriers_.clear();
  nri.ResetCommandAllocator(*allocator_);
  if (nri.BeginCommandBuffer(*buffer_, &pool) != nri::Result::SUCCESS) {
    return false;
  }
  if (stream_ != nullptr) {
    Add<ListCommand>()->buffer = buffer_.get();
  }
  return true;
}

bool CommandList::End() {
  UnbindTargets();
  FlushBarriers();
  return Finish(Add<EndListCommand>()->header);
}

void CommandList::SetTargets(const Attachment& color, const Attachment& depth) {
  SetTargets(std::span<const Attachment>(&color, color ? 1u : 0u), depth);
}

void CommandList::SetTargets(std::span<const Attachment> colors, const Attachment& depth) {
  std::array<Attachment, kMaxColorTargets> bound{};
  u32 count = 0;
  while (count < colors.size() && count < kMaxColorTargets && colors[count]) {
    bound[count] = colors[count];
    ++count;
  }
  if (bound == colors_ && depth == depth_) {
    return;
  }
  FlushClears();
  ClosePass();
  colors_ = bound;
  color_count_ = count;
  depth_ = depth;
  ++bind_count_;
}

void CommandList::UnbindTarget(const nri::Texture* texture) {
  const auto uses = [texture](const Attachment& target) { return target.texture == texture; };
  if (texture != nullptr && (std::ranges::any_of(colors_, uses) || depth_.texture == texture)) {
    UnbindTargets();
  }
}

void CommandList::ClearColor(u32 target, const nri::Color32f& color) {
  if (target >= color_count_) {
    return;
  }
  if (!pass_open_) {
    clear_colors_[target] = color;
    return;
  }
  nri::ClearAttachmentDesc clear{};
  clear.value.color.f = color;
  clear.planes = nri::PlaneBits::COLOR;
  clear.colorAttachmentIndex = static_cast<u8>(target);
  AddClear({&clear, 1}, {});
}

void CommandList::ClearDepthStencil(std::optional<f32> depth, std::optional<u8> stencil) {
  if (!depth_) {
    return;
  }
  if (!depth_.has_stencil) {
    stencil.reset();
  }
  if (!depth && !stencil) {
    return;
  }
  if (!pass_open_) {
    if (depth) {
      clear_depth_ = depth;
    }
    if (stencil) {
      clear_stencil_ = stencil;
    }
    return;
  }
  nri::ClearAttachmentDesc clear{};
  clear.value.depthStencil = {depth.value_or(0.0f), stencil.value_or(u8{0})};
  clear.planes = depth && stencil ? nri::PlaneBits::DEPTH | nri::PlaneBits::STENCIL
                 : depth          ? nri::PlaneBits::DEPTH
                                  : nri::PlaneBits::STENCIL;
  AddClear({&clear, 1}, {});
}

void CommandList::ClearRects(std::span<const nri::ClearAttachmentDesc> clears,
                             std::span<const nri::Rect> rects) {
  if (clears.empty() || rects.empty()) {
    return;
  }
  OpenPass();
  if (pass_open_) {
    for (size_t first = 0; first < rects.size(); first += kMaxRectsPerRecord) {
      AddClear(clears, rects.subspan(first, std::min(rects.size() - first, kMaxRectsPerRecord)));
    }
  }
}

void CommandList::AddClear(std::span<const nri::ClearAttachmentDesc> clears,
                           std::span<const nri::Rect> rects) {
  auto* command = Add<ClearCommand>(clears.size_bytes() + rects.size_bytes());
  command->header.count = static_cast<u16>(clears.size());
  command->rect_count = static_cast<u32>(rects.size());
  auto* copies = WritableTrailing<nri::ClearAttachmentDesc>(command);
  std::uninitialized_copy_n(clears.data(), clears.size(), copies);
  std::uninitialized_copy_n(rects.data(), rects.size(),
                            reinterpret_cast<nri::Rect*>(copies + clears.size()));
  Finish(command->header);
}

void CommandList::Transition(nri::Texture* texture, nri::AccessLayoutStage& state,
                             const nri::AccessLayoutStage& after) {
  if (texture == nullptr) {
    return;
  }
  const auto uses = [texture](const Attachment& target) { return target.texture == texture; };
  if (std::ranges::any_of(colors_, uses) || depth_.texture == texture) {
    FlushClears();
  }
  if (state.layout == after.layout) {
    return;
  }
  ClosePass();
  QueueBarrier(texture, state, after);
}

void CommandList::Transition(HostTextureBase& texture, const nri::AccessLayoutStage& after) {
  texture.content_undefined = false;
  Transition(texture.texture.get(), texture.state, after);
}

void CommandList::Transition(nri::Buffer* buffer, const nri::AccessStage& before,
                             const nri::AccessStage& after) {
  ClosePass();
  buffer_barriers_.push_back(
      {.buffer = buffer, .before = before, .after = after, .srcQueue = {}, .dstQueue = {}});
}

void CommandList::QueueBarrier(nri::Texture* texture, nri::AccessLayoutStage& state,
                               const nri::AccessLayoutStage& after) {
  const auto pending =
      std::ranges::find(texture_barriers_, texture, &nri::TextureBarrierDesc::texture);
  // Vulkan orders two passes on one target only through a barrier.
  const bool orders_passes = vulkan_ && (after.layout == kStateColorWrite.layout ||
                                         after.layout == kStateDepthWrite.layout);
  if (state.layout == after.layout) {
    if (orders_passes && pending == texture_barriers_.end()) {
      texture_barriers_.push_back(MakeTextureBarrier(texture, state, after));
    }
    return;
  }
  if (pending == texture_barriers_.end()) {
    texture_barriers_.push_back(MakeTextureBarrier(texture, state, after));
  } else if (pending->before.layout == after.layout && !orders_passes) {
    texture_barriers_.erase(pending);
  } else {
    pending->after = after;
  }
  state = after;
  ++transition_count_;
}

void CommandList::CopyTexture(nri::Texture* destination, nri::Texture* source,
                              const nri::TextureRegionDesc* destination_region,
                              const nri::TextureRegionDesc* source_region) {
  ClosePassAndFlushBarriers();
  auto* command = Add<CopyTextureCommand>();
  command->destination = destination;
  command->source = source;
  command->has_destination_region = destination_region != nullptr;
  if (destination_region != nullptr) {
    command->destination_region = *destination_region;
  }
  command->has_source_region = source_region != nullptr;
  if (source_region != nullptr) {
    command->source_region = *source_region;
  }
  Finish(command->header);
}

void CommandList::CopyBuffer(const BufferRef& destination, const BufferRef& source, u64 size) {
  ClosePassAndFlushBarriers();
  auto* command = Add<CopyBufferCommand>();
  command->destination = destination;
  command->source = source;
  command->size = size;
  Finish(command->header);
}

void CommandList::ZeroBuffer(const BufferRef& destination, u64 size) {
  ClosePassAndFlushBarriers();
  auto* command = Add<ZeroBufferCommand>();
  command->destination = destination;
  command->size = size;
  Finish(command->header);
}

void CommandList::UploadTexture(nri::Texture* destination, const nri::TextureRegionDesc& region,
                                nri::Buffer* source, const nri::TextureDataLayoutDesc& data) {
  ClosePassAndFlushBarriers();
  auto* command = Add<UploadTextureCommand>();
  command->destination = destination;
  command->source = source;
  command->region = region;
  command->data = data;
  Finish(command->header);
}

void CommandList::SetPipelineLayout(const nri::PipelineLayout& layout) {
  root_descriptors_ = {};
  root_addresses_ = {};
  auto* command = Add<PipelineLayoutCommand>();
  command->layout = &layout;
  Finish(command->header);
}

void CommandList::SetDescriptorSet(u32 index, const nri::DescriptorSet* set) {
  auto* command = Add<DescriptorSetCommand>();
  command->desc = {.setIndex = index, .descriptorSet = set, .bindPoint = {}};
  Finish(command->header);
}

void CommandList::BindRootDescriptor(u32 index, nri::Descriptor* view, u32 offset) {
  auto* command = Add<RootDescriptorCommand>();
  command->desc = {
      .rootDescriptorIndex = index, .descriptor = view, .offset = offset, .bindPoint = {}};
  Finish(command->header);
}

void CommandList::SetRootConstants(u32 index, const void* data, u32 size, u32 offset) {
  if (vulkan_ && offset < sizeof(root_addresses_)) {
    u64& bound = root_addresses_[offset / sizeof(u64)];
    if (size != sizeof(u64) || offset % sizeof(u64) != 0) {
      root_addresses_ = {};
    } else if (bound != 0 && std::memcmp(&bound, data, sizeof(u64)) == 0) {
      return;
    } else {
      std::memcpy(&bound, data, sizeof(u64));
    }
  }
  auto* command = Add<RootConstantsCommand>(size);
  command->desc = {
      .rootConstantIndex = index, .data = nullptr, .size = size, .offset = offset, .bindPoint = {}};
  std::memcpy(WritableTrailing<u8>(command), data, size);
  Finish(command->header);
}

void CommandList::SetPipeline(const nri::Pipeline& pipeline) {
  if (pipeline_ == &pipeline) {
    return;
  }
  pipeline_ = &pipeline;
  ++bind_count_;
  if (vulkan_) {
    stencil_reference_.reset();
    blend_constants_.reset();
    vertex_buffers_ = {};
  }
  auto* command = Add<PipelineCommand>();
  command->pipeline = &pipeline;
  Finish(command->header);
}

void CommandList::SetViewport(const nri::Viewport& viewport) {
  if (viewport_ && viewport_->x == viewport.x && viewport_->y == viewport.y &&
      viewport_->width == viewport.width && viewport_->height == viewport.height &&
      viewport_->depthMin == viewport.depthMin && viewport_->depthMax == viewport.depthMax) {
    return;
  }
  viewport_ = viewport;
  ++bind_count_;
  auto* command = Add<ViewportCommand>();
  command->viewport = viewport;
  command->viewport.originBottomLeft = vulkan_;
  Finish(command->header);
}

void CommandList::SetScissor(const nri::Rect& rect) {
  if (scissor_ && scissor_->x == rect.x && scissor_->y == rect.y && scissor_->width == rect.width &&
      scissor_->height == rect.height) {
    return;
  }
  scissor_ = rect;
  ++bind_count_;
  auto* command = Add<ScissorCommand>();
  command->rect = rect;
  Finish(command->header);
}

void CommandList::SetFullViewport(u32 width, u32 height) {
  SetViewport({.x = {},
               .y = {},
               .width = static_cast<f32>(width),
               .height = static_cast<f32>(height),
               .depthMin = {},
               .depthMax = 1.0f,
               .originBottomLeft = {}});
  SetScissor({.x = {},
              .y = {},
              .width = static_cast<nri::Dim_t>(width),
              .height = static_cast<nri::Dim_t>(height)});
}

void CommandList::SetStencilReference(u8 reference) {
  if (stencil_reference_ == reference) {
    return;
  }
  stencil_reference_ = reference;
  ++bind_count_;
  auto* command = Add<StencilReferenceCommand>();
  command->reference = reference;
  Finish(command->header);
}

void CommandList::SetBlendConstants(const nri::Color32f& color) {
  if (blend_constants_ && blend_constants_->x == color.x && blend_constants_->y == color.y &&
      blend_constants_->z == color.z && blend_constants_->w == color.w) {
    return;
  }
  blend_constants_ = color;
  ++bind_count_;
  auto* command = Add<BlendConstantsCommand>();
  command->color = color;
  Finish(command->header);
}

void CommandList::SetVertexBuffers(u32 first, std::span<const nri::VertexBufferDesc> views) {
  const u32 count = std::min(static_cast<u32>(views.size()), kMaxVertexStreams - first);
  bool changed = false;
  for (u32 i = 0; i < count; ++i) {
    std::optional<nri::VertexBufferDesc>& bound = vertex_buffers_[first + i];
    if (!bound || bound->buffer != views[i].buffer || bound->offset != views[i].offset ||
        bound->stride != views[i].stride) {
      bound = views[i];
      changed = true;
    }
  }
  if (!changed) {
    return;
  }
  auto* command = Add<VertexBuffersCommand>(count * sizeof(nri::VertexBufferDesc));
  command->header.count = static_cast<u16>(count);
  command->first = first;
  auto* copies = WritableTrailing<nri::VertexBufferDesc>(command);
  std::uninitialized_copy_n(views.data(), count, copies);
  if (vulkan_) {
    for (u32 i = 0; i < count; ++i) {
      if (copies[i].buffer == nullptr) {
        copies[i] = {.buffer = zero_buffer_, .offset = {}, .stride = {}};
      }
    }
  }
  Finish(command->header);
}

void CommandList::SetIndexBuffer(const BufferRef& indices, nri::IndexType type) {
  if (index_buffer_ == indices && index_type_ == type) {
    return;
  }
  index_buffer_ = indices;
  index_type_ = type;
  auto* command = Add<IndexBufferCommand>();
  command->buffer = indices.buffer;
  command->offset = indices.offset;
  command->type = type;
  Finish(command->header);
}

void CommandList::Draw(const nri::DrawDesc& draw) {
  OpenPass();
  if (pass_open_) {
    auto* command = Add<DrawCommand>();
    command->draw = draw;
    Finish(command->header);
  }
}

void CommandList::DrawIndexed(const nri::DrawIndexedDesc& draw) {
  OpenPass();
  if (pass_open_) {
    auto* command = Add<DrawIndexedCommand>();
    command->draw = draw;
    Finish(command->header);
  }
}

bool CommandList::BeginPass() {
  OpenPass();
  return pass_open_;
}

void CommandList::BeginEvent(const char* name) {
  const size_t length = std::min(std::strlen(name), kMaxNameBytes - 1);
  auto* command = Add<BeginAnnotationCommand>(length + 1);
  char* const copy = WritableTrailing<char>(command);
  std::memcpy(copy, name, length);
  copy[length] = '\0';
  Finish(command->header);
}

void CommandList::EndEvent() {
  Finish(Add<EndAnnotationCommand>()->header);
}

void CommandList::ResetQueries(nri::QueryPool& pool, u32 first, u32 count) {
  ClosePassAndFlushBarriers();
  auto* command = Add<ResetQueriesCommand>();
  command->pool = &pool;
  command->first = first;
  command->count = count;
  Finish(command->header);
}

void CommandList::BeginQuery(nri::QueryPool& pool, u32 index) {
  auto* command = Add<BeginQueryCommand>();
  command->pool = &pool;
  command->index = index;
  Finish(command->header);
}

void CommandList::BeginNativeQuery(NativeQueryBegin begin, const void* context, u32 index) {
  auto* command = Add<BeginNativeQueryCommand>();
  command->begin = begin;
  command->context = context;
  command->index = index;
  Finish(command->header);
}

void CommandList::EndQuery(nri::QueryPool& pool, u32 index) {
  auto* command = Add<EndQueryCommand>();
  command->pool = &pool;
  command->index = index;
  Finish(command->header);
}

void CommandList::CopyQueries(const nri::QueryPool& pool, u32 first, u32 count,
                              const BufferRef& destination) {
  ClosePassAndFlushBarriers();
  auto* command = Add<CopyQueriesCommand>();
  command->pool = &pool;
  command->first = first;
  command->count = count;
  command->destination = destination;
  Finish(command->header);
}

bool CommandList::IsContentUndefined(const Attachment& target) const {
  if (target.state->layout == nri::Layout::UNDEFINED) {
    return true;
  }
  const auto pending =
      std::ranges::find(texture_barriers_, target.texture, &nri::TextureBarrierDesc::texture);
  return pending != texture_barriers_.end() && pending->before.layout == nri::Layout::UNDEFINED;
}

bool CommandList::HasTarget() const {
  return color_count_ != 0 || depth_;
}

void CommandList::OpenPass() {
  if (pass_open_ || !HasTarget()) {
    return;
  }

  std::array<nri::AttachmentDesc, kMaxColorTargets> colors{};
  nri::RenderingDesc pass{};
  for (u32 i = 0; i < color_count_; ++i) {
    if (IsContentUndefined(colors_[i]) && !clear_colors_[i]) {
      clear_colors_[i] = nri::Color32f{};
    }
    QueueBarrier(colors_[i].texture, *colors_[i].state, kStateColorWrite);
    colors[i].descriptor = colors_[i].view;
    if (const std::optional<nri::Color32f> clear = clear_colors_[i]) {
      colors[i].loadOp = nri::LoadOp::CLEAR;
      colors[i].clearValue.color.f = *clear;
    }
  }
  if (color_count_ != 0) {
    pass.colors = colors.data();
    pass.colorNum = color_count_;
  }
  if (depth_) {
    if (IsContentUndefined(depth_)) {
      if (!clear_depth_) {
        clear_depth_ = 1.0f;
      }
      if (!clear_stencil_) {
        clear_stencil_ = u8{0};
      }
    }
    QueueBarrier(depth_.texture, *depth_.state, kStateDepthWrite);
    pass.depth.descriptor = depth_.view;
    if (clear_depth_) {
      pass.depth.loadOp = nri::LoadOp::CLEAR;
      pass.depth.clearValue.depthStencil.depth = *clear_depth_;
    }
    if (depth_.has_stencil) {
      pass.stencil.descriptor = depth_.view;
      if (clear_stencil_) {
        pass.stencil.loadOp = nri::LoadOp::CLEAR;
        pass.stencil.clearValue.depthStencil.stencil = *clear_stencil_;
      }
    }
  }
  clear_colors_ = {};
  clear_depth_.reset();
  clear_stencil_.reset();
  FlushBarriers();
  auto* command = Add<BeginRenderingCommand>(pass.colorNum * sizeof(nri::AttachmentDesc));
  command->pass = pass;
  std::uninitialized_copy_n(colors.data(), pass.colorNum,
                            WritableTrailing<nri::AttachmentDesc>(command));
  Finish(command->header);
  pass_open_ = true;
}

void CommandList::ClosePass() {
  if (!pass_open_) {
    return;
  }
  Finish(Add<EndRenderingCommand>()->header);
  pass_open_ = false;
  ++bind_count_;
}

void CommandList::FlushClears() {
  const bool colors =
      std::ranges::any_of(clear_colors_, [](const auto& clear) { return clear.has_value(); });
  if (colors || clear_depth_ || clear_stencil_) {
    OpenPass();
    ClosePass();
  }
}

void CommandList::FlushBarriers() {
  if (texture_barriers_.empty() && buffer_barriers_.empty()) {
    return;
  }
  auto* command = Add<BarrierCommand>(buffer_barriers_.size() * sizeof(nri::BufferBarrierDesc) +
                                      texture_barriers_.size() * sizeof(nri::TextureBarrierDesc));
  command->buffer_count = static_cast<u32>(buffer_barriers_.size());
  command->texture_count = static_cast<u32>(texture_barriers_.size());
  auto* buffers = WritableTrailing<nri::BufferBarrierDesc>(command);
  std::uninitialized_copy_n(buffer_barriers_.data(), buffer_barriers_.size(), buffers);
  std::uninitialized_copy_n(
      texture_barriers_.data(), texture_barriers_.size(),
      reinterpret_cast<nri::TextureBarrierDesc*>(buffers + buffer_barriers_.size()));
  Finish(command->header);
  texture_barriers_.clear();
  buffer_barriers_.clear();
}

void CommandList::ClosePassAndFlushBarriers() {
  ClosePass();
  FlushBarriers();
}

}  // namespace rex::gpu::xd3d
