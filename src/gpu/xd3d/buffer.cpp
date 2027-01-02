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
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/hash.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/xenos/texture.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

struct BufferRange {
  nri::Buffer* buffer = nullptr;
  u32 offset = 0;
  u32 size = 0;
  u32 vertex_buffer_slot = 0;
  BufferEncoding encoding;
  u64* last_use = nullptr;
  u64 address = 0;
};

constexpr size_t kMinRecentRanges = 4096;
constexpr size_t kCacheLineSize = 64;
constexpr u32 kPageSize = 0x1000;

}  // namespace

struct BufferManagerData {
  struct alignas(kCacheLineSize) RecentRange {
    u64 generation = 0;  // 0 for an entry without a range
    nri::Buffer* buffer = nullptr;
    u64* last_use = nullptr;
    u64 address = 0;
    u32 header = 0;  // 0 for an unused entry
    // The words of the title header that select the range.
    be_u32 title_common;
    be_u32 title_address;
    be_u32 title_size;
    u32 offset = 0;
    u32 size = 0;
    u32 vertex_buffer_slot = 0;
    u8 endian = 0;
    bool index_32bit = false;
    bool from_title_header = false;  // false for a buffer of the renderer
  };
  struct UploadedRange {
    u32 size = 0;
    BufferEncoding encoding;
    u64 last_use = 0;      // the last submit that reads the block here
    bool changed = false;  // the title wrote the memory after the upload
    // Holds the data after a change that the block could not take during a use by the GPU.
    std::unique_ptr<BufferResource> separate;
  };
  struct MemoryBlock {
    u32 size = 0;
    u32 largest_range = 0;  // also of the separate buffers
    BufferSlice slice;
    std::map<u32, UploadedRange> ranges;
  };
  BufferPool pool;
  std::map<u32, MemoryBlock> blocks;
  std::unordered_map<u32, std::unique_ptr<BufferResource>> title_buffers;
  u64 last_cleanup = 0;  // the submit of the last search for idle buffers
  // Changes when a header can have another host buffer without a change of its words.
  u64 generation = 1;
  // A hash table with linear probing, at most half full. The size is a power of two.
  std::vector<RecentRange> recent_ranges = std::vector<RecentRange>(kMinRecentRanges);
  size_t recent_range_count = 0;
  RecentRange missing_range;  // the result of a lookup without a buffer
};
static_assert(sizeof(BufferManagerData::RecentRange) == kCacheLineSize);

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
// Above this count, idle buffers are destroyed even when their header has not changed.
constexpr size_t kMaxTitleBuffers = 16384;
constexpr size_t kMaxSpareSlices = 4;

// The format has the byte order in the low two bits and a flag for 32 bit indices above them.
BufferEncoding GetIndexEncoding(u32 format) {
  return {.endian = static_cast<xenos::Endian>(format & 3), .index_32bit = (format & 4) != 0};
}

nri::MemoryLocation StaticLocation(const HostDevice& host) {
  const nri::DeviceDesc& desc = GetNRI().GetDeviceDesc(host.Get());
  const bool device = desc.adapterDesc.architecture == nri::Architecture::INTEGRATED ||
                      (desc.memory.deviceUploadHeapSize != 0 &&
                       desc.memory.deviceUploadHeapSize >= desc.adapterDesc.videoMemorySize / 2);
  return device ? nri::MemoryLocation::DEVICE_UPLOAD : nri::MemoryLocation::HOST_UPLOAD;
}

void WriteSlice(FrameRing& frames, const BufferSlice& slice, u32 offset,
                std::span<const std::byte> data, const BufferEncoding& encoding) {
  CopyBufferData(encoding, slice.memory + offset, data);
  frames.CountUpload(data.size());
}

// Keeps the slice that the GPU reads for a later upload and takes another one. False on failure.
bool TakeSpareSlice(HostDevice& host, FrameRing& frames, BufferPool& pool, BufferResource& buffer) {
  std::vector<BufferResource::SpareSlice>& spares = buffer.spares;
  auto spare = std::ranges::find_if(
      spares, [&frames](const auto& other) { return frames.IsComplete(other.last_use); });
  if (spare == spares.end()) {
    const BufferSlice added = pool.Allocate(host, nri::MemoryLocation::HOST_UPLOAD, buffer.size);
    if (!added) {
      return false;
    }
    if (spares.size() == kMaxSpareSlices) {
      pool.Free(frames, spares.front().slice);
      spares.erase(spares.begin());
    }
    spare = spares.insert(spares.end(), {.slice = added, .last_use = 0});
  }
  const BufferResource::SpareSlice next = *spare;
  spares.erase(spare);
  spares.push_back({.slice = buffer.slice, .last_use = buffer.last_use});
  buffer.slice = next.slice;
  buffer.last_use = 0;
  return true;
}

// False when nothing was uploaded.
bool UploadBuffer(HostDevice& host, FrameRing& frames, BufferPool& pool,
                  const kernel::GuestMemory& memory, BufferResource& buffer) {
  const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size);
  if (!data) {
    REXGPU_WARN_FIRST(8, "The data of a buffer at {:08X} is not readable", buffer.data_address);
    return false;
  }
  if (!buffer.slice) {
    buffer.slice = pool.Allocate(host, StaticLocation(host), buffer.size);
  } else if (!frames.IsComplete(buffer.last_use) && !TakeSpareSlice(host, frames, pool, buffer)) {
    return false;
  }
  if (!buffer.slice) {
    return false;
  }
  WriteSlice(frames, buffer.slice, 0, *data, buffer.encoding);
  return true;
}

void FreeSlices(const FrameRing& frames, BufferPool& pool, BufferResource& buffer) {
  pool.Free(frames, buffer.slice);
  for (BufferResource::SpareSlice& spare : buffer.spares) {
    pool.Free(frames, spare.slice);
  }
  buffer.spares.clear();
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

// Gives the header and the data of a new buffer their memory. Both are 0 without room for both.
template <typename Render>
std::pair<u32, u32> AllocateBuffer(Render& render, u32 size, u32 type) {
  u32 address = 0;
  u32 data = 0;
  render.AllocateOrReclaim([&] {
    address = render.CreateResourceHeader(sizeof(kernel::xd3d::BufferHeader), type);
    data = address != 0 ? render.AllocateGuestMemory(size, kDataAlignment) : 0;
    if (data == 0) {
      render.FreeGuestMemory(address);
      address = 0;
    }
  });
  return {address, data};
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
  result.encoding =
      result.is_index_buffer ? GetIndexEncoding(common >> kIndexFormatShift) : BufferEncoding{};
  result.data_address = result.is_index_buffer ? static_cast<u32>(words->address)
                                               : words->address & kVertexFetchAddressMask;
  result.size =
      result.is_index_buffer ? static_cast<u32>(words->size) : words->size & kVertexFetchSizeMask;
  return result.data_address != 0;
}

void DestroySeparateBuffer(const FrameRing& frames, BufferPool& pool,
                           BufferManagerData::UploadedRange& range) {
  if (range.separate != nullptr) {
    FreeSlices(frames, pool, *range.separate);
    range.separate.reset();
  }
}

void DestroyBlockResources(const FrameRing& frames, BufferPool& pool,
                           BufferManagerData::MemoryBlock& block) {
  for (auto& [offset, range] : block.ranges) {
    DestroySeparateBuffer(frames, pool, range);
  }
  block.ranges.clear();
  block.largest_range = 0;
  pool.Free(frames, block.slice);
}

// Calls the function for each range that overlaps the bytes, until it returns false.
template <typename Function>
void VisitOverlaps(BufferManagerData::MemoryBlock& block, u32 offset, u32 size,
                   const Function& function) {
  const u64 end = u64{offset} + size;
  for (auto entry = block.ranges.lower_bound(offset - std::min(offset, block.largest_range));
       entry != block.ranges.end() && entry->first < end; ++entry) {
    if (u64{entry->first} + entry->second.size > offset && !function(entry->second)) {
      return;
    }
  }
}

bool IsInUse(const FrameRing& frames, BufferManagerData::MemoryBlock& block, u32 offset, u32 size) {
  bool in_use = false;
  VisitOverlaps(block, offset, size, [&](const BufferManagerData::UploadedRange& range) {
    in_use = range.last_use != 0 && !frames.IsComplete(range.last_use);
    return !in_use;
  });
  return in_use;
}

// Returns true when it replaced the data of a range that has another encoding.
bool WriteBlock(FrameRing& frames, BufferManagerData::MemoryBlock& block, u32 offset,
                std::span<const std::byte> data, BufferManagerData::UploadedRange& range) {
  WriteSlice(frames, block.slice, offset, data, range.encoding);
  range.changed = false;
  bool replaced = false;
  VisitOverlaps(block, offset, range.size, [&](BufferManagerData::UploadedRange& other) {
    if (other.separate == nullptr && other.encoding != range.encoding) {
      other.changed = true;
      replaced = true;
    }
    return true;
  });
  return replaced;
}

// Uploads the ranges that overlap the title memory from address to end again. Returns true when a
// range needs another lookup before its next use.
bool UpdateBlock(FrameRing& frames, BufferPool& pool, const kernel::GuestMemory& memory, u32 base,
                 BufferManagerData::MemoryBlock& block, u32 address, u64 end) {
  if (!block.slice) {
    return false;
  }
  bool outdated = false;
  const u32 first = address - std::min(address, base);
  for (auto entry = block.ranges.lower_bound(first - std::min(first, block.largest_range));
       entry != block.ranges.end() && u64{base} + entry->first < end; ++entry) {
    auto& [offset, range] = *entry;
    const u32 range_size =
        range.separate != nullptr ? std::max(range.size, range.separate->size) : range.size;
    if (u64{base} + offset + range_size <= address) {
      continue;
    }
    range.changed = true;
    if (range.separate != nullptr &&
        range.separate->last_use + kMaxIdleSubmits < frames.GetSubmitValue()) {
      DestroySeparateBuffer(frames, pool, range);
      outdated = true;
    }
    if (range.separate != nullptr || IsInUse(frames, block, offset, range.size)) {
      outdated = true;
      continue;
    }
    const auto data = memory.GetReadOnlySpan(base + offset, range.size);
    outdated |= !data || WriteBlock(frames, block, offset, *data, range);
  }
  return outdated;
}

BufferRange UseSeparateBuffer(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                              const kernel::GuestMemory& memory,
                              BufferManagerData::UploadedRange& range,
                              const BufferResource& buffer) {
  if (range.separate != nullptr && (range.separate->size < buffer.size ||
                                    range.separate->is_index_buffer != buffer.is_index_buffer ||
                                    range.separate->encoding != buffer.encoding)) {
    DestroySeparateBuffer(frames, manager_data.pool, range);
    ++manager_data.generation;
  }
  if (range.separate == nullptr) {
    range.separate = std::make_unique<BufferResource>();
    range.separate->title_address = buffer.data_address;
    range.separate->data_address = buffer.data_address;
    range.separate->size = buffer.size;
    range.separate->is_index_buffer = buffer.is_index_buffer;
    range.separate->encoding = buffer.encoding;
  }
  if (range.changed || !range.separate->slice) {
    range.changed = !UploadBuffer(host, frames, manager_data.pool, memory, *range.separate);
    ++manager_data.generation;
  }
  return {.buffer = range.separate->slice.buffer,
          .offset = range.separate->slice.offset,
          .size = buffer.size,
          .vertex_buffer_slot = range.separate->slice.vertex_buffer_slot,
          .encoding = buffer.encoding,
          .last_use = &range.separate->last_use};
}

BufferRange UseBlock(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                     const kernel::GuestMemory& memory, u32 base,
                     BufferManagerData::MemoryBlock& block, const BufferResource& buffer) {
  const u32 offset = buffer.data_address - base;
  if (buffer.size > block.size - offset) {
    REXGPU_WARN_FIRST(8,
                      "The buffer at {:08X} of {} bytes extends past the end of its memory block",
                      buffer.data_address, buffer.size);
    return {.encoding = buffer.encoding};
  }
  if (!block.slice) {
    block.slice = manager_data.pool.Allocate(host, StaticLocation(host), block.size);
    if (!block.slice) {
      return {.encoding = buffer.encoding};
    }
  }
  BufferManagerData::UploadedRange& range = block.ranges[offset];
  block.largest_range = std::max(block.largest_range, buffer.size);
  if (range.separate == nullptr &&
      (range.changed || range.size < buffer.size || range.encoding != buffer.encoding)) {
    if (IsInUse(frames, block, offset, std::max(range.size, buffer.size))) {
      return UseSeparateBuffer(host, frames, manager_data, memory, range, buffer);
    }
    bool outdated =
        range.size != 0 && (range.size > buffer.size || range.encoding != buffer.encoding);
    range.size = buffer.size;
    range.encoding = buffer.encoding;
    if (const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size)) {
      outdated |= WriteBlock(frames, block, offset, *data, range);
    }
    if (outdated) {
      ++manager_data.generation;
    }
  }
  if (range.separate != nullptr) {
    return UseSeparateBuffer(host, frames, manager_data, memory, range, buffer);
  }
  return {.buffer = block.slice.buffer,
          .offset = block.slice.offset + offset,
          .size = buffer.size,
          .vertex_buffer_slot = block.slice.vertex_buffer_slot,
          .encoding = buffer.encoding,
          .last_use = &range.last_use};
}

bool HasSameData(const BufferResource& first, const BufferResource& second) {
  return first.data_address == second.data_address && first.size == second.size &&
         first.is_index_buffer == second.is_index_buffer && first.encoding == second.encoding;
}

u64 HashBuffer(const kernel::GuestMemory& memory, const BufferResource& buffer) {
  const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size);
  return data ? HashXXH3({reinterpret_cast<const u8*>(data->data()), data->size()}) : 0;
}

// With `preload`, the title set the address of the data, which it can write until the first draw.
BufferRange GetBufferRange(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                           const kernel::GuestMemory& memory, BufferResource* registered,
                           u32 header, bool preload = false) {
  if (registered != nullptr) {
    if (!registered->slice) {
      UploadBuffer(host, frames, manager_data.pool, memory, *registered);
    }
    return {.buffer = registered->slice.buffer,
            .offset = registered->slice.offset,
            .size = registered->size,
            .vertex_buffer_slot = registered->slice.vertex_buffer_slot,
            .encoding = registered->encoding,
            .last_use = &registered->last_use};
  }
  BufferResource current;
  if (header == 0 || !ReadHeader(memory, header, current)) {
    return {};
  }
  if (current.size == 0) {
    return {.encoding = current.encoding};
  }
  if (const auto block = FindBlock(manager_data, current.data_address);
      block != manager_data.blocks.end()) {
    return UseBlock(host, frames, manager_data, memory, block->first, block->second, current);
  }
  std::unique_ptr<BufferResource>& entry = manager_data.title_buffers[header];
  if (preload && entry != nullptr) {
    entry->preloaded = true;
    entry->preloaded_hash = 0;
  }
  if (entry == nullptr || !HasSameData(*entry, current)) {
    if (entry != nullptr) {
      FreeSlices(frames, manager_data.pool, *entry);
    }
    entry = std::make_unique<BufferResource>();
    entry->title_address = header;
    entry->data_address = current.data_address;
    entry->size = current.size;
    entry->is_index_buffer = current.is_index_buffer;
    entry->encoding = current.encoding;
    if (preload) {
      entry->preloaded = true;
      entry->preloaded_hash = HashBuffer(memory, *entry);
    }
    UploadBuffer(host, frames, manager_data.pool, memory, *entry);
  } else if (!preload && std::exchange(entry->preloaded, false) &&
             (entry->preloaded_hash == 0 || entry->preloaded_hash != HashBuffer(memory, *entry))) {
    UploadBuffer(host, frames, manager_data.pool, memory, *entry);
  }
  return {.buffer = entry->slice.buffer,
          .offset = entry->slice.offset,
          .size = entry->size,
          .vertex_buffer_slot = entry->slice.vertex_buffer_slot,
          .encoding = entry->encoding,
          .last_use = &entry->last_use};
}

// Returns the index where the search for the entry of a header starts.
size_t GetFirstRangeIndex(const std::vector<BufferManagerData::RecentRange>& ranges, u32 header) {
  constexpr u32 kHashFactor = 0x9E3779B1;
  return (header * kHashFactor) >> (32 - std::countr_zero(ranges.size()));
}

// Returns the entry of the header, or the unused entry where it belongs.
BufferManagerData::RecentRange& FindRecentRange(std::vector<BufferManagerData::RecentRange>& ranges,
                                                u32 header) {
  const size_t mask = ranges.size() - 1;
  size_t index = GetFirstRangeIndex(ranges, header);
  while (ranges[index].header != 0 && ranges[index].header != header) {
    index = (index + 1) & mask;
  }
  return ranges[index];
}

// Removes the entries that no draw can use or whose data no draw used for a while.
void RebuildRecentRanges(BufferManagerData& manager_data, u64 submit_value) {
  const auto is_live = [&](const BufferManagerData::RecentRange& entry) {
    return entry.header != 0 && entry.generation == manager_data.generation &&
           *entry.last_use + kMaxIdleSubmits >= submit_value;
  };
  std::vector<BufferManagerData::RecentRange> previous = std::move(manager_data.recent_ranges);
  const auto count = static_cast<size_t>(std::ranges::count_if(previous, is_live));
  manager_data.recent_ranges = std::vector<BufferManagerData::RecentRange>(
      std::max(previous.size(), std::bit_ceil(count * 4)));
  manager_data.recent_range_count = count;
  for (const BufferManagerData::RecentRange& entry : previous) {
    if (is_live(entry)) {
      FindRecentRange(manager_data.recent_ranges, entry.header) = entry;
    }
  }
}

bool HasEqualWords(const kernel::MemoryView& view, const kernel::GuestMemory& memory,
                   const BufferManagerData::RecentRange& entry) {
  const auto is_equal = [&entry](const kernel::xd3d::BufferHeader& words) {
    return words.resource.common == entry.title_common && words.address == entry.title_address &&
           words.size == entry.title_size;
  };
  // The protection of one page covers the whole header.
  if (entry.header % kPageSize <= kPageSize - sizeof(kernel::xd3d::BufferHeader)) {
    if (const auto* words =
            view.TryTranslateVirtual<const kernel::xd3d::BufferHeader*>(entry.header)) {
      return is_equal(*words);
    }
  }
  const auto words = memory.Load<kernel::xd3d::BufferHeader>(entry.header);
  return words && is_equal(*words);
}

const BufferManagerData::RecentRange& GetMissingRange(BufferManagerData& manager_data,
                                                      const BufferEncoding& encoding) {
  manager_data.missing_range.endian = static_cast<u8>(encoding.endian);
  manager_data.missing_range.index_32bit = encoding.index_32bit;
  return manager_data.missing_range;
}

// The entry is valid until the next call.
template <typename Render>
const BufferManagerData::RecentRange& UseBuffer(Render& render, BufferManagerData& manager_data,
                                                u32 header) {
  if (header == 0) {
    return GetMissingRange(manager_data, {});
  }
  BufferManagerData::RecentRange* recent = &FindRecentRange(manager_data.recent_ranges, header);
  bool found = recent->header == header && recent->generation == manager_data.generation;
  if (found && recent->from_title_header) {
    found = HasEqualWords(*render.title_view, *render.title_memory, *recent);
  }
  if (!found) {
    recent->generation = 0;
    BufferResource* const registered = render.FindBuffer(header);
    kernel::xd3d::BufferHeader title_header{};
    if (registered == nullptr) {
      const auto words = render.title_memory->template Load<kernel::xd3d::BufferHeader>(header);
      if (!words) {
        return GetMissingRange(manager_data, {});
      }
      title_header = *words;
    }
    BufferRange range = GetBufferRange(render.host, render.frames, manager_data,
                                       *render.title_memory, registered, header);
    if (range.buffer == nullptr) {
      return GetMissingRange(manager_data, range.encoding);
    }
    range.address = GetNRI().GetBufferDeviceAddress(*range.buffer) + range.offset;
    if (recent->header == 0) {
      if ((manager_data.recent_range_count + 1) * 2 > manager_data.recent_ranges.size()) {
        RebuildRecentRanges(manager_data, render.frames.GetSubmitValue());
        recent = &FindRecentRange(manager_data.recent_ranges, header);
      }
      ++manager_data.recent_range_count;
    }
    *recent = {.generation = manager_data.generation,
               .buffer = range.buffer,
               .last_use = range.last_use,
               .address = range.address,
               .header = header,
               .title_common = title_header.resource.common,
               .title_address = title_header.address,
               .title_size = title_header.size,
               .offset = range.offset,
               .size = range.size,
               .vertex_buffer_slot = range.vertex_buffer_slot,
               .endian = static_cast<u8>(range.encoding.endian),
               .index_32bit = range.encoding.index_32bit,
               .from_title_header = registered == nullptr};
  }
  *recent->last_use = render.frames.GetSubmitValue();
  return *recent;
}

}  // namespace

void CopyBufferData(const BufferEncoding& encoding, void* output, std::span<const std::byte> data) {
  if (!encoding.index_32bit) {
    xenos::CopySwapBlock(encoding.endian, output, data.data(), data.size());
    return;
  }
  // The output can be upload memory, which is slow to read.
  std::array<u32, 256> indices{};
  auto* bytes = static_cast<std::byte*>(output);
  while (!data.empty()) {
    const std::span<const std::byte> part = data.first(std::min(data.size(), sizeof(indices)));
    xenos::CopySwapBlock(encoding.endian, indices.data(), part.data(), part.size());
    for (u32& index : indices) {
      index &= kIndexMask;
    }
    std::memcpy(bytes, indices.data(), part.size());
    bytes += part.size();
    data = data.subspan(part.size());
  }
}

BufferManager::Impl::Impl(BufferManager& owner)
    : owner(owner), buffers(CreateBufferManagerData()) {}

void BufferManager::Impl::GetVertexBinding(u32 header, u32 offset, Binding& binding) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const BufferManagerData::RecentRange& range = UseBuffer(render, *buffers, header);
  if (range.buffer == nullptr || offset >= range.size) {
    binding = {};
    return;
  }
  binding = {.buffer = {range.buffer, u64{range.offset} + offset},
             .size = range.size - offset,
             .vertex_buffer_slot = range.vertex_buffer_slot,
             .address = range.address + offset};
}

void BufferManager::Impl::GetIndexBinding(u32 header, BufferEncoding& encoding,
                                          Binding& binding) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const BufferManagerData::RecentRange& range = UseBuffer(render, *buffers, header);
  encoding = {.endian = static_cast<xenos::Endian>(range.endian), .index_32bit = range.index_32bit};
  if (range.buffer == nullptr) {
    binding = {};
    return;
  }
  binding = {.buffer = {range.buffer, range.offset},
             .size = range.size,
             .vertex_buffer_slot = range.vertex_buffer_slot,
             .address = range.address};
}

std::span<const std::byte> BufferManager::Impl::GetIndexMemory(u32 header, u64 size) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const kernel::GuestMemory& memory = owner.GetDevice().GetMemory();
  BufferResource current;
  if (const BufferResource* registered = render.FindBuffer(header)) {
    current.data_address = registered->data_address;
  } else if (!ReadHeader(memory, header, current)) {
    return {};
  }
  const u64 whole_words = rex::AlignUp(size, u64{sizeof(u32)});
  if (whole_words > UINT32_MAX) {
    return {};
  }
  const auto data = memory.GetReadOnlySpan(current.data_address, static_cast<u32>(whole_words));
  return data ? *data : std::span<const std::byte>{};
}

void BufferManager::Impl::ResetRecentRanges() const {
  ++buffers->generation;
}

void BufferManager::Impl::DestroyHostData(BufferResource& buffer) const {
  FreeSlices(owner.GetRenderDevice().GetImpl().frames, buffers->pool, buffer);
}

void BufferManager::Impl::DestroyIdleBuffers() const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const kernel::GuestMemory& memory = owner.GetDevice().GetMemory();
  const u64 submit = render.frames.GetSubmitValue();
  buffers->pool.Update(render.frames);
  if (submit - buffers->last_cleanup < kMaxIdleSubmits) {
    return;
  }
  buffers->last_cleanup = submit;
  const bool crowded = buffers->title_buffers.size() > kMaxTitleBuffers;
  const size_t destroyed = std::erase_if(buffers->title_buffers, [&](auto& entry) {
    auto& [header, buffer] = entry;
    BufferResource current;
    if (buffer->last_use + kMaxIdleSubmits >= submit ||
        (!crowded && ReadHeader(memory, header, current) && HasSameData(*buffer, current))) {
      return false;
    }
    FreeSlices(render.frames, buffers->pool, *buffer);
    return true;
  });
  if (destroyed != 0) {
    ResetRecentRanges();
  }
}

void BufferManager::Impl::PrefetchBuffer(u32 header) const {
  const std::vector<BufferManagerData::RecentRange>& ranges = buffers->recent_ranges;
  __builtin_prefetch(ranges.data() + GetFirstRangeIndex(ranges, header));
}

bool BufferManager::Impl::UploadRendererBuffer(u32 buffer) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning()) {
    return true;
  }
  const kernel::GuestMemory& memory = owner.GetDevice().GetMemory();
  BufferResource* resource = render.FindBuffer(buffer);
  const bool own = resource != nullptr;
  if (!own) {
    BufferResource current;
    if (ReadHeader(memory, buffer, current) && current.size != 0) {
      if (const auto block = FindBlock(*buffers, current.data_address);
          block != buffers->blocks.end()) {
        if (UpdateBlock(render.frames, buffers->pool, memory, block->first, block->second,
                        current.data_address, u64{current.data_address} + current.size)) {
          ResetRecentRanges();
        }
      }
    }
    const auto found = buffers->title_buffers.find(buffer);
    resource = found != buffers->title_buffers.end() ? found->second.get() : nullptr;
  }
  if (resource != nullptr) {
    const u64 previous = resource->slice.address;
    UploadBuffer(render.host, render.frames, buffers->pool, memory, *resource);
    if (resource->slice.address != previous) {
      ResetRecentRanges();
    }
  }
  return own;
}

BufferManager::BufferManager(RenderDevice& device)
    : kernel::xd3d::BufferManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

BufferManager::~BufferManager() = default;

bool BufferManager::TrackPhysicalMemory(u32 address, u32 size) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || size == 0 || !GetDevice().GetMemory().GetReadOnlySpan(address, size)) {
    return false;
  }
  BufferManagerData& manager_data = *GetImpl().buffers;
  BufferManagerData::MemoryBlock& block = manager_data.blocks[address];
  DestroyBlockResources(render.frames, manager_data.pool, block);
  block.size = size;
  ++manager_data.generation;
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
  DestroyBlockResources(render.frames, manager_data.pool, found->second);
  manager_data.blocks.erase(found);
  ++manager_data.generation;
  std::erase_if(manager_data.title_buffers, [&](auto& entry) {
    BufferResource& buffer = *entry.second;
    if (buffer.data_address - address >= size) {
      return false;
    }
    FreeSlices(render.frames, manager_data.pool, buffer);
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
  bool outdated = false;
  for (auto& [base, block] : manager_data.blocks) {
    outdated |= UpdateBlock(render.frames, manager_data.pool, memory, base, block, address, end);
  }
  for (const auto& [header, buffer] : manager_data.title_buffers) {
    if (buffer->data_address < end && u64{buffer->data_address} + buffer->size > address) {
      const u64 previous = buffer->slice.address;
      UploadBuffer(render.host, render.frames, manager_data.pool, memory, *buffer);
      outdated |= buffer->slice.address != previous;
    }
  }
  if (outdated) {
    ++manager_data.generation;
  }
}

u32 BufferManager::CreateVertexBuffer(u32 size, [[maybe_unused]] u32 usage,
                                      [[maybe_unused]] u32 pool) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsAttached() || size == 0) {
    return 0;
  }
  const auto [address, data] = AllocateBuffer(render, size, kTypeVertexBuffer);
  if (address == 0) {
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
  GetImpl().ResetRecentRanges();
  render.buffers[address] = std::move(buffer);
  return address;
}

u32 BufferManager::CreateIndexBuffer(u32 size, [[maybe_unused]] u32 usage, u32 format,
                                     [[maybe_unused]] u32 pool) {
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsAttached() || size == 0) {
    return 0;
  }
  const auto [address, data] = AllocateBuffer(render, size, kTypeIndexBuffer);
  if (address == 0) {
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
  buffer->encoding = GetIndexEncoding(format);
  GetImpl().ResetRecentRanges();
  render.buffers[address] = std::move(buffer);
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
  return kernel::xd3d::BufferManagerBase::LockVertexBuffer(buffer, offset, size,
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
  return kernel::xd3d::BufferManagerBase::LockIndexBuffer(buffer, offset, size,
                                                          flags | kLockNoGPUCacheInvalidation);
}

void BufferManager::UnlockVertexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    kernel::xd3d::BufferManagerBase::UnlockVertexBuffer(buffer);
  }
}

void BufferManager::UnlockIndexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    kernel::xd3d::BufferManagerBase::UnlockIndexBuffer(buffer);
  }
}

void BufferManager::OffsetResourceAddress(u32 resource, u32 base_address) {
  kernel::xd3d::BufferManagerBase::OffsetResourceAddress(resource, base_address);
  auto& render = GetRenderDevice().GetImpl();
  std::lock_guard lock(render.mutex);
  if (!render.IsRunning() || render.FindBuffer(resource) != nullptr) {
    return;
  }
  GetBufferRange(render.host, render.frames, *GetImpl().buffers, GetDevice().GetMemory(), nullptr,
                 resource, true);
  GetImpl().ResetRecentRanges();
}

void BufferManager::OnDetachTitle() {
  auto& render = GetRenderDevice().GetImpl();
  if (!render.abandoned) {
    std::lock_guard lock(render.mutex);
    if (render.host.IsCreated()) {
      BufferManagerData& manager_data = *GetImpl().buffers;
      for (const auto& [address, buffer] : render.buffers) {
        buffer->slice = {};
        buffer->spares.clear();
      }
      manager_data.title_buffers.clear();
      manager_data.blocks.clear();
      manager_data.pool.Clear(render.frames);
      ++manager_data.generation;
    }
  }
  kernel::xd3d::BufferManagerBase::OnDetachTitle();
}

}  // namespace rex::gpu::xd3d
