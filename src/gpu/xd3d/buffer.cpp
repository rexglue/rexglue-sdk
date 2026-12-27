/**
 * @file        gpu/xd3d/buffer.cpp
 * @brief       Vertex and index buffers and the memory blocks
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/gpu/xd3d.h>

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/xenos/texture.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

struct BufferManagerData {
  struct UploadedRange {
    u32 size = 0;
    u32 element = 4;
  };
  struct MemoryBlock {
    u32 size = 0;
    NRIPtr<nri::Buffer> buffer;
    u32 vertex_buffer_slot = 0;
    std::map<u32, UploadedRange> ranges;
  };
  struct DynamicBuffer {
    u32 size = 0;
    u32 next = 0;
    std::array<NRIPtr<nri::Buffer>, 2> spares;
    std::array<u32, 2> slots{};
    std::array<u64, 2> last_use{};  // the submit after which a spare is free
  };
  std::map<u32, MemoryBlock> blocks;
  std::unordered_map<u32, std::unique_ptr<BufferResource>> title_buffers;
  std::unordered_map<u32, DynamicBuffer> dynamic_buffers;
};

void DataDeleter::operator()(BufferManagerData* manager_data) const {
  delete manager_data;
}

DataPtr<BufferManagerData> CreateBufferManagerData() {
  return DataPtr<BufferManagerData>(std::make_unique<BufferManagerData>().release());
}

namespace {

constexpr u32 kResourceTypeMask = 0xF;
constexpr u32 kTypeVertexBuffer = 1;
constexpr u32 kTypeIndexBuffer = 2;
constexpr u32 kDataAlignment = 16;

constexpr u32 kVertexFetchType = 3;
constexpr u32 kVertexFetchAddressMask = ~3u;
constexpr u32 kVertexFetchSizeMask = 0x3FFFFFC;
constexpr u32 kVertexFetchSizeFlags = 0x10000002;
constexpr u32 kIndexFormatShift = 29;
constexpr u32 kIndexWide = 0x80000000;
constexpr u32 kFormatIndex32 = 6;

u32 ElementSize(const BufferResource& buffer) {
  return buffer.is_index_buffer && !buffer.index_32bit ? 2u : 4u;
}

nri::MemoryLocation StaticLocation(const HostDevice& host) {
  const nri::DeviceDesc& desc = GetNRI().GetDeviceDesc(host.Get());
  const bool device = desc.adapterDesc.architecture == nri::Architecture::INTEGRATED ||
                      (desc.memory.deviceUploadHeapSize != 0 &&
                       desc.memory.deviceUploadHeapSize >= desc.adapterDesc.videoMemorySize / 2);
  return device ? nri::MemoryLocation::DEVICE_UPLOAD : nri::MemoryLocation::HOST_UPLOAD;
}

NRIPtr<nri::Buffer> CreateGeometryBuffer(HostDevice& host, u32 size, nri::BufferUsageBits usage,
                                         nri::MemoryLocation location, const char* name,
                                         u32& vertex_buffer_slot) {
  const bool vertex = (usage & nri::BufferUsageBits::VERTEX) != 0;
  const nri::BufferDesc desc{.size = rex::RoundUpPow2(std::max(size, 4u), 4u),
                             .structureStride = {},
                             .usage = usage,
                             .byteAddress = vertex,
                             .shared = {}};
  NRIPtr<nri::Buffer> buffer = host.CreateBuffer(desc, location, name);
  vertex_buffer_slot = 0;
  if (buffer == nullptr || !vertex || host.IsVulkan()) {
    return buffer;
  }
  const nri::BufferViewDesc view{.buffer = buffer.get(),
                                 .type = nri::BufferView::BYTE_ADDRESS_BUFFER,
                                 .offset = 0,
                                 .size = nri::WHOLE_SIZE,
                                 .format = {},
                                 .structureStride = {}};
  const NRIPtr<nri::Descriptor> descriptor = host.CreateBufferView(view, name);
  vertex_buffer_slot = descriptor != nullptr ? host.AllocateVertexBufferSlot(*descriptor) : 0;
  if (vertex_buffer_slot == 0) {
    REXGPU_WARN_FIRST(4, "No descriptor is left for a new vertex buffer, shaders cannot read it");
  }
  return buffer;
}

void DestroyBufferDeferred(FrameRing& frames, NRIPtr<nri::Buffer>& buffer,
                           u32& vertex_buffer_slot) {
  if (vertex_buffer_slot != 0) {
    frames.FreeVertexBufferSlotDeferred(vertex_buffer_slot);
    vertex_buffer_slot = 0;
  }
  frames.DestroyDeferred(std::move(buffer));
}

void WriteSwapped(nri::Buffer& buffer, u64 offset, std::span<const std::byte> data, u32 element) {
  const u32 size = static_cast<u32>(data.size() & ~static_cast<size_t>(element - 1));
  if (size == 0) {
    return;
  }
  void* mapped = GetNRI().MapBuffer(buffer, offset, size);
  if (mapped == nullptr) {
    REXGPU_WARN_FIRST(4, "Mapping a buffer failed");
    return;
  }
  rex::xenos::CopySwapBlock(element == 2 ? xenos::Endian::k8in16 : xenos::Endian::k8in32, mapped,
                            data.data(), size);
  GetNRI().UnmapBuffer(buffer);
}

nri::BufferUsageBits UsageOf(bool index) {
  return index ? nri::BufferUsageBits::INDEX
               : nri::BufferUsageBits::VERTEX | nri::BufferUsageBits::SHADER_RESOURCE;
}

bool UploadBuffer(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                  const kernel::GuestMemory& memory, BufferResource& buffer) {
  const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size);
  if (!data) {
    REXGPU_WARN_FIRST(8, "The data of a buffer at {:08X} is not readable", buffer.data_address);
    return false;
  }
  const nri::Buffer* before = buffer.buffer.get();
  const u32 element = ElementSize(buffer);
  if (buffer.buffer == nullptr) {
    buffer.buffer = CreateGeometryBuffer(host, buffer.size, UsageOf(buffer.is_index_buffer),
                                         StaticLocation(host), "buffer", buffer.vertex_buffer_slot);
  } else if (!buffer.rewritten) {
    buffer.rewritten = true;
    BufferManagerData::DynamicBuffer& dynamic_buffer =
        manager_data.dynamic_buffers[buffer.title_address];
    dynamic_buffer.size = buffer.size;
    for (size_t i = 0; i < dynamic_buffer.spares.size(); ++i) {
      dynamic_buffer.spares[i] = CreateGeometryBuffer(
          host, buffer.size, UsageOf(buffer.is_index_buffer), nri::MemoryLocation::HOST_UPLOAD,
          "rewritten buffer", dynamic_buffer.slots[i]);
    }
    u32 slot = 0;
    NRIPtr<nri::Buffer> first =
        CreateGeometryBuffer(host, buffer.size, UsageOf(buffer.is_index_buffer),
                             nri::MemoryLocation::HOST_UPLOAD, "rewritten buffer", slot);
    DestroyBufferDeferred(frames, buffer.buffer, buffer.vertex_buffer_slot);
    buffer.buffer = std::move(first);
    buffer.vertex_buffer_slot = slot;
  } else if (const auto found = manager_data.dynamic_buffers.find(buffer.title_address);
             found != manager_data.dynamic_buffers.end()) {
    BufferManagerData::DynamicBuffer& dynamic_buffer = found->second;
    const u32 next = dynamic_buffer.next;
    if (!frames.IsComplete(dynamic_buffer.last_use[next])) {
      DestroyBufferDeferred(frames, dynamic_buffer.spares[next], dynamic_buffer.slots[next]);
      dynamic_buffer.spares[next] = CreateGeometryBuffer(
          host, buffer.size, UsageOf(buffer.is_index_buffer), nri::MemoryLocation::HOST_UPLOAD,
          "rewritten buffer", dynamic_buffer.slots[next]);
      dynamic_buffer.last_use[next] = 0;
    }
    if (dynamic_buffer.spares[next] != nullptr) {
      std::swap(buffer.buffer, dynamic_buffer.spares[next]);
      std::swap(buffer.vertex_buffer_slot, dynamic_buffer.slots[next]);
      dynamic_buffer.last_use[next] = frames.GetSubmitValue();
      dynamic_buffer.next = (next + 1) % static_cast<u32>(dynamic_buffer.spares.size());
    }
  }
  if (buffer.buffer != nullptr) {
    WriteSwapped(*buffer.buffer, 0, *data, element);
  }
  return buffer.buffer.get() != before;
}

void RemoveDynamicBuffer(FrameRing& frames, BufferManagerData& manager_data, u32 header) {
  const auto found = manager_data.dynamic_buffers.find(header);
  if (found == manager_data.dynamic_buffers.end()) {
    return;
  }
  for (size_t i = 0; i < found->second.spares.size(); ++i) {
    DestroyBufferDeferred(frames, found->second.spares[i], found->second.slots[i]);
  }
  manager_data.dynamic_buffers.erase(found);
}

std::map<u32, BufferManagerData::MemoryBlock>::iterator FindBlock(BufferManagerData& manager_data,
                                                                  u32 address) {
  auto found = manager_data.blocks.upper_bound(address);
  if (found == manager_data.blocks.begin()) {
    return manager_data.blocks.end();
  }
  --found;
  return address - found->first < found->second.size ? found : manager_data.blocks.end();
}

bool ReadHeader(const kernel::GuestMemory& memory, u32 header, BufferResource& result) {
  const auto words = memory.Load<kernel::xd3d::BufferHeader>(header);
  if (!words) {
    return false;
  }
  const u32 common = words->resource.common;
  const u32 type = common & kResourceTypeMask;
  if (type != kTypeVertexBuffer && type != kTypeIndexBuffer) {
    return false;
  }
  result.title_address = header;
  result.is_index_buffer = type == kTypeIndexBuffer;
  result.index_32bit = result.is_index_buffer && (common & kIndexWide) != 0;
  result.data_address = result.is_index_buffer ? static_cast<u32>(words->address)
                                               : words->address & kVertexFetchAddressMask;
  result.size =
      result.is_index_buffer ? static_cast<u32>(words->size) : words->size & kVertexFetchSizeMask;
  return result.data_address != 0 && result.size != 0;
}

struct BufferRange {
  nri::Buffer* buffer = nullptr;
  u32 offset = 0;
  u32 size = 0;
  u32 vertex_buffer_slot = 0;
  bool index_32bit = false;
};

BufferRange UseBlock(HostDevice& host, const kernel::GuestMemory& memory, u32 base,
                     BufferManagerData::MemoryBlock& block, const BufferResource& buffer) {
  const u32 offset = buffer.data_address - base;
  if (buffer.size > block.size - offset) {
    REXGPU_WARN_FIRST(8,
                      "The buffer at {:08X} of {} bytes extends past the end of its memory block",
                      buffer.data_address, buffer.size);
    return {};
  }
  if (block.buffer == nullptr) {
    block.buffer =
        CreateGeometryBuffer(host, block.size,
                             nri::BufferUsageBits::VERTEX | nri::BufferUsageBits::INDEX |
                                 nri::BufferUsageBits::SHADER_RESOURCE,
                             StaticLocation(host), "memory block", block.vertex_buffer_slot);
    if (block.buffer == nullptr) {
      return {};
    }
  }
  const u32 element = ElementSize(buffer);
  auto [range, added] = block.ranges.try_emplace(offset);
  if (added || range->second.size < buffer.size || range->second.element != element) {
    range->second = {buffer.size, element};
    if (const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size)) {
      WriteSwapped(*block.buffer, offset, *data, element);
    }
  }
  return {block.buffer.get(), offset, buffer.size, block.vertex_buffer_slot, buffer.index_32bit};
}

BufferRange GetBufferRange(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                           const kernel::GuestMemory& memory, BufferResource* registered,
                           u32 header) {
  if (registered != nullptr) {
    if (registered->buffer == nullptr) {
      UploadBuffer(host, frames, manager_data, memory, *registered);
    }
    return {registered->buffer.get(), 0, registered->size, registered->vertex_buffer_slot,
            registered->index_32bit};
  }
  BufferResource current;
  if (header == 0 || !ReadHeader(memory, header, current)) {
    return {};
  }
  if (const auto block = FindBlock(manager_data, current.data_address);
      block != manager_data.blocks.end()) {
    return UseBlock(host, memory, block->first, block->second, current);
  }
  std::unique_ptr<BufferResource>& entry = manager_data.title_buffers[header];
  if (entry == nullptr || entry->data_address != current.data_address ||
      entry->size != current.size || entry->is_index_buffer != current.is_index_buffer ||
      entry->index_32bit != current.index_32bit) {
    if (entry != nullptr) {
      DestroyBufferDeferred(frames, entry->buffer, entry->vertex_buffer_slot);
    }
    RemoveDynamicBuffer(frames, manager_data, header);
    entry = std::make_unique<BufferResource>();
    entry->title_address = header;
    entry->data_address = current.data_address;
    entry->size = current.size;
    entry->is_index_buffer = current.is_index_buffer;
    entry->index_32bit = current.index_32bit;
    UploadBuffer(host, frames, manager_data, memory, *entry);
  }
  return {entry->buffer.get(), 0, entry->size, entry->vertex_buffer_slot, entry->index_32bit};
}

}  // namespace

BufferManager::Impl::Impl(BufferManager& owner)
    : owner(owner), buffers(CreateBufferManagerData()) {}

BufferManager::Impl::Binding BufferManager::Impl::GetVertexBinding(u32 header, u32 offset) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const BufferRange range =
      GetBufferRange(render.host, render.frames, *buffers, owner.GetDevice().GetMemory(),
                     render.FindBuffer(header), header);
  if (range.buffer == nullptr || offset >= range.size) {
    return {};
  }
  const u64 start = u64{range.offset} + offset;
  return {.buffer = {range.buffer, start},
          .size = range.size - offset,
          .vertex_buffer_slot = range.vertex_buffer_slot,
          .address = GetNRI().GetBufferDeviceAddress(*range.buffer) + start};
}

BufferManager::Impl::Binding BufferManager::Impl::GetIndexBinding(u32 header,
                                                                  bool& index_32bit) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const BufferRange range =
      GetBufferRange(render.host, render.frames, *buffers, owner.GetDevice().GetMemory(),
                     render.FindBuffer(header), header);
  index_32bit = range.index_32bit;
  if (range.buffer == nullptr) {
    return {};
  }
  return {.buffer = {range.buffer, range.offset},
          .size = range.size,
          .vertex_buffer_slot = range.vertex_buffer_slot,
          .address = GetNRI().GetBufferDeviceAddress(*range.buffer) + range.offset};
}

std::span<const std::byte> BufferManager::Impl::GetIndexMemory(u32 header) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const kernel::GuestMemory& memory = owner.GetDevice().GetMemory();
  BufferResource current;
  if (const BufferResource* registered = render.FindBuffer(header)) {
    current.data_address = registered->data_address;
    current.size = registered->size;
  } else if (!ReadHeader(memory, header, current)) {
    return {};
  }
  const auto data = memory.GetReadOnlySpan(current.data_address, current.size);
  return data ? *data : std::span<const std::byte>{};
}

bool BufferManager::Impl::UploadRendererBuffer(u32 buffer) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return true;
  }
  BufferResource* resource = render.FindBuffer(buffer);
  const bool own = resource != nullptr;
  if (!own) {
    const auto found = buffers->title_buffers.find(buffer);
    resource = found != buffers->title_buffers.end() ? found->second.get() : nullptr;
  }
  if (resource != nullptr && UploadBuffer(render.host, render.frames, *buffers,
                                          owner.GetDevice().GetMemory(), *resource)) {
    owner.GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  }
  return own;
}

BufferManager::BufferManager(RenderDevice& device)
    : kernel::xd3d::BufferManager(device), impl_(std::make_unique<Impl>(*this)) {}

BufferManager::~BufferManager() = default;

bool BufferManager::TrackPhysicalMemory(u32 address, u32 size) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || size == 0 || !GetDevice().GetMemory().GetReadOnlySpan(address, size)) {
    return false;
  }
  BufferManagerData::MemoryBlock& block = GetImpl().buffers->blocks[address];
  DestroyBufferDeferred(render.frames, block.buffer, block.vertex_buffer_slot);
  block.ranges.clear();
  block.size = size;
  return true;
}

void BufferManager::UntrackPhysicalMemory(u32 address) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return;
  }
  BufferManagerData& manager_data = *GetImpl().buffers;
  const auto found = manager_data.blocks.find(address);
  if (found == manager_data.blocks.end()) {
    return;
  }
  const u32 size = found->second.size;
  DestroyBufferDeferred(render.frames, found->second.buffer, found->second.vertex_buffer_slot);
  manager_data.blocks.erase(found);
  std::erase_if(manager_data.title_buffers, [&](auto& entry) {
    BufferResource& buffer = *entry.second;
    if (buffer.data_address - address >= size) {
      return false;
    }
    RemoveDynamicBuffer(render.frames, manager_data, entry.first);
    DestroyBufferDeferred(render.frames, buffer.buffer, buffer.vertex_buffer_slot);
    return true;
  });
}

void BufferManager::SyncPhysicalMemory(u32 address, u32 size) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || size == 0) {
    return;
  }
  BufferManagerData& manager_data = *GetImpl().buffers;
  const kernel::GuestMemory& memory = GetDevice().GetMemory();
  const u64 end = u64{address} + size;
  for (auto& [base, block] : manager_data.blocks) {
    for (const auto& [offset, range] : block.ranges) {
      const u64 start = u64{base} + offset;
      if (start >= end || start + range.size <= address || block.buffer == nullptr) {
        continue;
      }
      if (const auto data = memory.GetReadOnlySpan(base + offset, range.size)) {
        WriteSwapped(*block.buffer, offset, *data, range.element);
      }
    }
  }
  bool changed = false;
  for (const auto& [header, buffer] : manager_data.title_buffers) {
    if (buffer->data_address < end && u64{buffer->data_address} + buffer->size > address) {
      changed |= UploadBuffer(render.host, render.frames, manager_data, memory, *buffer);
    }
  }
  if (changed) {
    GetRenderDevice().GetDrawManager().GetImpl().MarkAllDirty();
  }
}

u32 BufferManager::CreateVertexBuffer(u32 size, [[maybe_unused]] u32 usage,
                                      [[maybe_unused]] u32 pool) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsAttached() || size == 0) {
    return 0;
  }
  const u32 address =
      render.CreateResourceHeader(sizeof(kernel::xd3d::BufferHeader), kTypeVertexBuffer);
  if (address == 0) {
    return 0;
  }
  const u32 data = render.AllocateGuestMemory(size, kDataAlignment);
  if (data == 0) {
    render.FreeGuestMemory(address);
    return 0;
  }
  const kernel::MemoryView view = GetDevice().GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel::xd3d::BufferHeader*>(address);
  header->address = data | kVertexFetchType;
  header->size = (size & kVertexFetchSizeMask) | kVertexFetchSizeFlags;

  auto buffer = std::make_unique<BufferResource>();
  buffer->title_address = address;
  buffer->data_address = data;
  buffer->size = size;
  RemoveDynamicBuffer(render.frames, *GetImpl().buffers, address);
  {
    std::unique_lock registry(render.registry_mutex);
    render.buffers[address] = std::move(buffer);
  }
  return address;
}

u32 BufferManager::CreateIndexBuffer(u32 size, [[maybe_unused]] u32 usage, u32 format,
                                     [[maybe_unused]] u32 pool) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsAttached() || size == 0) {
    return 0;
  }
  const u32 address =
      render.CreateResourceHeader(sizeof(kernel::xd3d::BufferHeader), kTypeIndexBuffer);
  if (address == 0) {
    return 0;
  }
  const u32 data = render.AllocateGuestMemory(size, kDataAlignment);
  if (data == 0) {
    render.FreeGuestMemory(address);
    return 0;
  }
  const kernel::MemoryView view = GetDevice().GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel::xd3d::BufferHeader*>(address);
  header->resource.common = kTypeIndexBuffer | (format << kIndexFormatShift);
  header->address = data;
  header->size = size;

  auto buffer = std::make_unique<BufferResource>();
  buffer->title_address = address;
  buffer->data_address = data;
  buffer->size = size;
  buffer->is_index_buffer = true;
  buffer->index_32bit = format == kFormatIndex32;
  RemoveDynamicBuffer(render.frames, *GetImpl().buffers, address);
  {
    std::unique_lock registry(render.registry_mutex);
    render.buffers[address] = std::move(buffer);
  }
  return address;
}

u32 BufferManager::LockVertexBuffer(u32 buffer, u32 offset, u32 size, u32 flags) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached()) {
    return 0;
  }
  if (const BufferResource* resource = render.FindBuffer(buffer)) {
    return offset < resource->size ? resource->data_address + offset : 0;
  }
  lock.unlock();
  return kernel::xd3d::BufferManager::LockVertexBuffer(buffer, offset, size,
                                                       flags | kLockNoGPUCacheInvalidation);
}

u32 BufferManager::LockIndexBuffer(u32 buffer, u32 offset, u32 size, u32 flags) {
  auto& render = GetRenderDevice().GetImpl();
  std::unique_lock lock(render.mutex);
  if (!render.IsAttached()) {
    return 0;
  }
  if (const BufferResource* resource = render.FindBuffer(buffer)) {
    return offset < resource->size ? resource->data_address + offset : 0;
  }
  lock.unlock();
  return kernel::xd3d::BufferManager::LockIndexBuffer(buffer, offset, size,
                                                      flags | kLockNoGPUCacheInvalidation);
}

void BufferManager::UnlockVertexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    kernel::xd3d::BufferManager::UnlockVertexBuffer(buffer);
  }
}

void BufferManager::UnlockIndexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    kernel::xd3d::BufferManager::UnlockIndexBuffer(buffer);
  }
}

void BufferManager::OffsetResourceAddress(u32 resource, u32 base_address) {
  kernel::xd3d::BufferManager::OffsetResourceAddress(resource, base_address);
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || render.FindBuffer(resource) != nullptr) {
    return;
  }
  GetBufferRange(render.host, render.frames, *GetImpl().buffers, GetDevice().GetMemory(), nullptr,
                 resource);
}

void BufferManager::OnDetachTitle() {
  auto& render = GetRenderDevice().GetImpl();
  if (!render.abandoned) {
    std::lock_guard lock(render.mutex);
    if (render.host.IsCreated()) {
      BufferManagerData& manager_data = *GetImpl().buffers;
      for (const auto& [address, buffer] : render.buffers) {
        DestroyBufferDeferred(render.frames, buffer->buffer, buffer->vertex_buffer_slot);
      }
      for (const auto& [header, buffer] : manager_data.title_buffers) {
        DestroyBufferDeferred(render.frames, buffer->buffer, buffer->vertex_buffer_slot);
      }
      for (auto& [base, block] : manager_data.blocks) {
        DestroyBufferDeferred(render.frames, block.buffer, block.vertex_buffer_slot);
      }
      for (auto& [header, dynamic_buffer] : manager_data.dynamic_buffers) {
        for (size_t i = 0; i < dynamic_buffer.spares.size(); ++i) {
          DestroyBufferDeferred(render.frames, dynamic_buffer.spares[i], dynamic_buffer.slots[i]);
        }
      }
      manager_data.title_buffers.clear();
      manager_data.blocks.clear();
      manager_data.dynamic_buffers.clear();
    }
  }
  kernel::xd3d::BufferManager::OnDetachTitle();
}

}  // namespace rex::gpu::xd3d
