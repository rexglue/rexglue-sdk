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
#include <deque>
#include <map>
#include <memory>
#include <optional>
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
  BufferUse* use = nullptr;
  u64 address = 0;
  BufferResource* rewritten = nullptr;  // has changed data, and the fields above have no buffer
};

constexpr size_t kMinRecentRanges = 4096;
constexpr size_t kCacheLineSize = 64;
constexpr u32 kPageSize = 0x1000;

}  // namespace

struct BufferManagerData {
  struct alignas(kCacheLineSize) RecentRange {
    u32 generation = 0;  // 0 for an entry without a range
    u32 version = 0;     // BufferUse::version
    nri::Buffer* buffer = nullptr;
    BufferUse* use = nullptr;  // valid while the generation is that of the manager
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
    BufferUse use;
    DataRange changed;  // the bytes of the range that the block does not have
    // The data in video memory, which draws read in place of the block. Empty for none.
    BufferSlice video;
    u64 copy_submit = 0;  // the submit that copied it from the block
    StaticWait wait;
    // Holds the data after a change that the block could not take during a use by the GPU.
    std::unique_ptr<BufferResource> separate;

    // The last submit that reads the block here.
    u64 GetBlockUse() const { return video ? copy_submit : use.last_use; }
  };
  struct MemoryBlock {
    u32 size = 0;
    u32 largest_range = 0;  // also of the separate buffers
    BufferSlice slice;
    u64 video_size = 0;  // of the copies in video memory, which repeat ranges that overlap
    std::map<u32, UploadedRange> ranges;
  };
  // The open locks of a buffer.
  struct BufferLock {
    DataRange range;  // that the title can write
    u32 count = 0;
  };
  // An upload that can move to video memory.
  struct WaitingUpload {
    u32 address = 0;        // of the header, or of the data in a memory block
    bool in_block = false;  // the address is that of the data
    u64 serial = 0;         // StaticWait::upload_serial
    u64 submit = 0;         // the submit value when the upload was added here
  };
  BufferPool pool;
  std::map<u32, MemoryBlock> blocks;
  std::unordered_map<u32, std::unique_ptr<BufferResource>> title_buffers;
  std::unordered_map<u32, BufferLock> locks;  // by header
  std::deque<WaitingUpload> waiting_uploads;  // the oldest first
  u64 last_upload_serial = 0;
  bool video_memory_full = false;
  u64 last_cleanup = 0;  // the submit of the last search for idle buffers
  // Changes when a header can have other data without a change of its words or of a version.
  u32 generation = 1;
  // A hash table with linear probing, at most half full. The size is a power of two.
  std::vector<RecentRange> recent_ranges = std::vector<RecentRange>(kMinRecentRanges);
  size_t recent_range_count = 0;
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
// A smaller rewritten buffer is uploaded at the unlock.
constexpr u32 kMinDrawUploadBuffer = 16 * 1024;
// The work of one list for the copies to video memory. The last copy can exceed the size.
constexpr size_t kMaxVideoCopies = 256;
constexpr u64 kMaxVideoCopySize = u64{8} * 1024 * 1024;

// The buffer whose unlock function of the title runs, which can call D3DResource_Unlock.
constinit thread_local u32 unlocking_buffer = 0;

// Returns the 32 bit words that hold the bytes, up to the size of the buffer. The byte order can
// exchange the bytes of a word.
DataRange GetWords(u64 begin, u64 end, u32 size) {
  constexpr u64 kWord = sizeof(u32);
  return {.begin = static_cast<u32>(std::min(begin, u64{size}) / kWord * kWord),
          .end = static_cast<u32>(std::min(rex::AlignUp(end, kWord), u64{size}))};
}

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

// Adds new data to the queue of CopyStaticData, unless uploads go to video memory themselves.
void AddWaitingUpload(const HostDevice& host, const FrameRing& frames,
                      BufferManagerData& manager_data, StaticWait& wait, u32 address,
                      bool in_block) {
  if (manager_data.video_memory_full || StaticLocation(host) != nri::MemoryLocation::HOST_UPLOAD) {
    return;
  }
  wait.upload_serial = ++manager_data.last_upload_serial;
  wait.upload_submit = frames.GetSubmitValue();
  manager_data.waiting_uploads.push_back({.address = address,
                                          .in_block = in_block,
                                          .serial = wait.upload_serial,
                                          .submit = wait.upload_submit});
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
    spare = spares.insert(
        spares.end(),
        {.slice = added, .last_use = 0, .outdated = {.begin = 0, .end = buffer.size}});
  }
  const BufferResource::SpareSlice next = *spare;
  spares.erase(spare);
  spares.push_back(
      {.slice = buffer.slice, .last_use = buffer.use.last_use, .outdated = buffer.changed});
  buffer.slice = next.slice;
  buffer.changed = next.outdated;
  buffer.use.last_use = 0;
  ++buffer.use.version;
  buffer.rewritten = true;
  return true;
}

void AddChange(BufferResource& buffer, const DataRange& range) {
  buffer.changed.Add(range);
  for (BufferResource::SpareSlice& spare : buffer.spares) {
    spare.outdated.Add(range);
  }
  ++buffer.change_count;
  buffer.draw_upload_size = 0;
}

// True when a draw can upload the part that it reads.
bool UsesDrawUploads(const BufferResource& buffer) {
  return buffer.rewritten && buffer.slice && !buffer.changed.IsEmpty() &&
         buffer.size >= kMinDrawUploadBuffer;
}

// Uploads the changed bytes, or all bytes to a new slice. False when nothing was uploaded.
bool UploadBuffer(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                  const kernel::GuestMemory& memory, BufferResource& buffer) {
  BufferPool& pool = manager_data.pool;
  const auto data = memory.GetReadOnlySpan(buffer.data_address, buffer.size);
  if (!data) {
    REXGPU_WARN_FIRST(8, "The data of a buffer at {:08X} is not readable", buffer.data_address);
    return false;
  }
  if (buffer.slice && buffer.slice.memory == nullptr) {
    pool.Free(frames, buffer.slice);
    buffer.wait.Extend();
  }
  if (!buffer.slice) {
    buffer.slice = pool.Allocate(host, StaticLocation(host), buffer.size);
    buffer.changed = {.begin = 0, .end = buffer.size};
    buffer.use.last_use = 0;
    ++buffer.use.version;
  } else if (!frames.IsComplete(buffer.use.last_use) &&
             !TakeSpareSlice(host, frames, pool, buffer)) {
    return false;
  }
  if (!buffer.slice) {
    return false;
  }
  const DataRange changed = std::exchange(buffer.changed, {});
  WriteSlice(frames, buffer.slice, changed.begin,
             data->subspan(changed.begin, changed.end - changed.begin), buffer.encoding);
  AddWaitingUpload(host, frames, manager_data, buffer.wait,
                   buffer.in_block ? buffer.data_address : buffer.title_address, buffer.in_block);
  return true;
}

// After a change, which a rewritten buffer keeps for the next draw.
void UpdateBuffer(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                  const kernel::GuestMemory& memory, BufferResource& buffer) {
  if (UsesDrawUploads(buffer)) {
    ++buffer.use.version;
  } else if (!buffer.slice || !buffer.changed.IsEmpty()) {
    UploadBuffer(host, frames, manager_data, memory, buffer);
  }
}

// Returns the data on the host, or a rewritten buffer with changed data when `draw_uploads` is set.
BufferRange UseResource(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                        const kernel::GuestMemory& memory, BufferResource& buffer,
                        bool draw_uploads) {
  if (draw_uploads && UsesDrawUploads(buffer)) {
    return {.size = buffer.size, .encoding = buffer.encoding, .rewritten = &buffer};
  }
  if (!buffer.slice || !buffer.changed.IsEmpty()) {
    UploadBuffer(host, frames, manager_data, memory, buffer);
  }
  return {.buffer = buffer.slice.buffer,
          .offset = buffer.slice.offset,
          .size = buffer.size,
          .vertex_buffer_slot = buffer.slice.vertex_buffer_slot,
          .encoding = buffer.encoding,
          .use = &buffer.use};
}

void FreeSlices(const FrameRing& frames, BufferPool& pool, BufferResource& buffer) {
  pool.Free(frames, buffer.slice);
  for (BufferResource::SpareSlice& spare : buffer.spares) {
    pool.Free(frames, spare.slice);
  }
  buffer.spares.clear();
}

// The next draws read the block again.
void FreeVideoCopy(const FrameRing& frames, BufferPool& pool, BufferManagerData::MemoryBlock& block,
                   BufferManagerData::UploadedRange& range) {
  if (range.video) {
    range.use.last_use = range.copy_submit;
    ++range.use.version;
    block.video_size -= range.video.size;
    pool.Free(frames, range.video);
  }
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
    FreeVideoCopy(frames, pool, block, range);
  }
  block.ranges.clear();
  block.largest_range = 0;
  pool.Free(frames, block.slice);
}

// Calls the function with the offset of each range that overlaps the bytes, until it returns false.
template <typename Function>
void VisitOverlaps(BufferManagerData::MemoryBlock& block, u32 offset, u32 size,
                   const Function& function) {
  const u64 end = u64{offset} + size;
  for (auto entry = block.ranges.lower_bound(offset - std::min(offset, block.largest_range));
       entry != block.ranges.end() && entry->first < end; ++entry) {
    if (u64{entry->first} + entry->second.size > offset && !function(entry->first, entry->second)) {
      return;
    }
  }
}

bool IsInUse(const FrameRing& frames, BufferManagerData::MemoryBlock& block, u32 offset, u32 size) {
  bool in_use = false;
  VisitOverlaps(block, offset, size, [&](u32, const BufferManagerData::UploadedRange& range) {
    in_use = !frames.IsComplete(range.GetBlockUse());
    return !in_use;
  });
  return in_use;
}

// Uploads the changed bytes of a range. A range with another encoding loses them in the block.
// False while the GPU reads the block there, and for memory that is not readable.
bool WriteBlock(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                const kernel::GuestMemory& memory, u32 base, BufferManagerData::MemoryBlock& block,
                u32 offset, BufferManagerData::UploadedRange& range) {
  const u32 first = offset + range.changed.begin;
  const u32 size = range.changed.end - range.changed.begin;
  const auto data = memory.GetReadOnlySpan(base + first, size);
  if (!data || IsInUse(frames, block, first, size)) {
    return false;
  }
  WriteSlice(frames, block.slice, first, *data, range.encoding);
  range.changed = {};
  VisitOverlaps(block, first, size, [&](u32 start, BufferManagerData::UploadedRange& other) {
    if (other.encoding != range.encoding) {
      other.changed.Add(
          GetWords(first - std::min(first, start), u64{first} + size - start, other.size));
      if (other.separate == nullptr && !other.video) {
        ++other.use.version;
      }
    }
    return true;
  });
  AddWaitingUpload(host, frames, manager_data, range.wait, base + offset, true);
  return true;
}

// Uploads the ranges that overlap the title memory from address to end again, only the bytes in
// both when `exact` is true.
void UpdateBlock(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                 const kernel::GuestMemory& memory, u32 base, BufferManagerData::MemoryBlock& block,
                 u32 address, u64 end, bool exact) {
  if (!block.slice) {
    return;
  }
  const u32 first = address - std::min(address, base);
  for (auto entry = block.ranges.lower_bound(first - std::min(first, block.largest_range));
       entry != block.ranges.end() && u64{base} + entry->first < end; ++entry) {
    auto& [offset, range] = *entry;
    const u32 range_size =
        range.separate != nullptr ? std::max(range.size, range.separate->size) : range.size;
    if (u64{base} + offset + range_size <= address) {
      continue;
    }
    const u64 start = u64{base} + offset;
    const u64 written_begin = exact ? std::max(u64{address}, start) - start : 0;
    const u64 written_end = exact ? end - start : range_size;
    range.changed.Add(GetWords(written_begin, written_end, range.size));
    if (range.video) {
      FreeVideoCopy(frames, manager_data.pool, block, range);
      range.wait.Extend();
    }
    if (range.separate != nullptr &&
        std::max(range.separate->use.last_use, range.separate->draw_upload_submit) +
                kMaxIdleSubmits <
            frames.GetSubmitValue()) {
      DestroySeparateBuffer(frames, manager_data.pool, range);
      ++manager_data.generation;
    }
    if (range.separate != nullptr) {
      AddChange(*range.separate, GetWords(written_begin, written_end, range.separate->size));
      ++range.separate->use.version;
    } else if (!range.changed.IsEmpty() &&
               !WriteBlock(host, frames, manager_data, memory, base, block, offset, range)) {
      ++range.use.version;
    }
  }
}

BufferRange UseSeparateBuffer(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                              const kernel::GuestMemory& memory,
                              BufferManagerData::UploadedRange& range, const BufferResource& buffer,
                              bool draw_uploads) {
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
    range.separate->in_block = true;
    range.separate->rewritten = true;
    ++range.use.version;
  }
  BufferRange result =
      UseResource(host, frames, manager_data, memory, *range.separate, draw_uploads);
  result.size = buffer.size;
  return result;
}

BufferRange UseBlock(HostDevice& host, FrameRing& frames, BufferManagerData& manager_data,
                     const kernel::GuestMemory& memory, u32 base,
                     BufferManagerData::MemoryBlock& block, const BufferResource& buffer,
                     bool draw_uploads) {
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
      (range.size < buffer.size || range.encoding != buffer.encoding)) {
    FreeVideoCopy(frames, manager_data.pool, block, range);
    if (IsInUse(frames, block, offset, std::max(range.size, buffer.size))) {
      return UseSeparateBuffer(host, frames, manager_data, memory, range, buffer, draw_uploads);
    }
    // A header with another size or encoding can use the range too.
    ++range.use.version;
    range.size = buffer.size;
    range.encoding = buffer.encoding;
    range.changed = {.begin = 0, .end = buffer.size};
  }
  if (range.separate != nullptr ||
      (!range.video && !range.changed.IsEmpty() &&
       !WriteBlock(host, frames, manager_data, memory, base, block, offset, range))) {
    return UseSeparateBuffer(host, frames, manager_data, memory, range, buffer, draw_uploads);
  }
  const BufferSlice& slice = range.video ? range.video : block.slice;
  return {.buffer = slice.buffer,
          .offset = range.video ? slice.offset : slice.offset + offset,
          .size = buffer.size,
          .vertex_buffer_slot = slice.vertex_buffer_slot,
          .encoding = buffer.encoding,
          .use = &range.use};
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
                           u32 header, bool draw_uploads, bool preload = false) {
  if (registered != nullptr) {
    return UseResource(host, frames, manager_data, memory, *registered, draw_uploads);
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
    return UseBlock(host, frames, manager_data, memory, block->first, block->second, current,
                    draw_uploads);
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
    UploadBuffer(host, frames, manager_data, memory, *entry);
  } else if (!preload && std::exchange(entry->preloaded, false)) {
    if (entry->preloaded_hash == 0 || entry->preloaded_hash != HashBuffer(memory, *entry)) {
      AddChange(*entry, {.begin = 0, .end = entry->size});
    } else {
      AddWaitingUpload(host, frames, manager_data, entry->wait, header, false);
    }
  }
  return UseResource(host, frames, manager_data, memory, *entry, draw_uploads);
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

bool IsCurrent(const BufferManagerData& manager_data, const BufferManagerData::RecentRange& entry) {
  return entry.generation == manager_data.generation && entry.version == entry.use->version;
}

// Removes the entries that no draw can use or whose data no draw used for a while.
void RebuildRecentRanges(BufferManagerData& manager_data, u64 submit_value) {
  const auto is_live = [&](const BufferManagerData::RecentRange& entry) {
    return entry.header != 0 && IsCurrent(manager_data, entry) &&
           entry.use->last_use + kMaxIdleSubmits >= submit_value;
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

// Returns the data of the last draw with the buffer, null when the data needs another lookup. Valid
// until the next call of LookUpBuffer.
template <typename Render>
const BufferManagerData::RecentRange* FindCurrentRange(Render& render,
                                                       BufferManagerData& manager_data,
                                                       u32 header) {
  const BufferManagerData::RecentRange& recent =
      FindRecentRange(manager_data.recent_ranges, header);
  if (header == 0 || recent.header != header || !IsCurrent(manager_data, recent) ||
      (recent.from_title_header &&
       !HasEqualWords(*render.title_view, *render.title_memory, recent))) {
    return nullptr;
  }
  recent.use->last_use = render.frames.GetSubmitValue();
  return &recent;
}

// Without a buffer when the header has no data, and for a rewritten buffer, which only a call with
// `draw_uploads` returns.
template <typename Render>
BufferRange LookUpBuffer(Render& render, BufferManagerData& manager_data, u32 header,
                         bool draw_uploads) {
  if (header == 0) {
    return {};
  }
  BufferManagerData::RecentRange* recent = &FindRecentRange(manager_data.recent_ranges, header);
  recent->generation = 0;
  BufferResource* const registered = render.FindBuffer(header);
  kernel::xd3d::BufferHeader title_header{};
  if (registered == nullptr) {
    const auto words = render.title_memory->template Load<kernel::xd3d::BufferHeader>(header);
    if (!words) {
      return {};
    }
    title_header = *words;
  }
  BufferRange range = GetBufferRange(render.host, render.frames, manager_data, *render.title_memory,
                                     registered, header, draw_uploads);
  if (range.buffer == nullptr) {
    return range;
  }
  range.address = GetNRI().GetBufferDeviceAddress(*range.buffer) + range.offset;
  range.use->last_use = render.frames.GetSubmitValue();
  if (recent->header == 0) {
    if ((manager_data.recent_range_count + 1) * 2 > manager_data.recent_ranges.size()) {
      RebuildRecentRanges(manager_data, render.frames.GetSubmitValue());
      recent = &FindRecentRange(manager_data.recent_ranges, header);
    }
    ++manager_data.recent_range_count;
  }
  *recent = {.generation = manager_data.generation,
             .version = range.use->version,
             .buffer = range.buffer,
             .use = range.use,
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
  return range;
}

// The range is a RecentRange or a BufferRange.
template <typename Range, typename Binding>
void SetVertexBinding(const Range& range, u32 offset, Binding& binding) {
  if (range.buffer == nullptr || offset >= range.size) {
    binding = {};
    return;
  }
  binding = {.buffer = {range.buffer, u64{range.offset} + offset},
             .size = range.size - offset,
             .vertex_buffer_slot = range.vertex_buffer_slot,
             .address = range.address + offset};
}

// False when the draws since the last change read more than the whole buffer.
bool CountDrawUpload(const FrameRing& frames, BufferResource& buffer, u64 size) {
  if (buffer.draw_upload_size + size > buffer.size) {
    return false;
  }
  buffer.draw_upload_size += size;
  buffer.draw_upload_submit = frames.GetSubmitValue();
  return true;
}

// Uploads a part of a buffer to memory of this frame, or returns the last upload that has it. Null
// when an upload of the whole buffer is better.
const BufferResource::DrawUpload* UploadForDraw(FrameRing& frames,
                                                const kernel::GuestMemory& memory,
                                                BufferResource& buffer, const DataRange& range) {
  BufferResource::DrawUpload& last = buffer.draw_upload;
  if (last.frame == frames.GetFrameNumber() && last.change_count == buffer.change_count &&
      last.memory.memory != nullptr && last.range.begin <= range.begin &&
      last.range.end >= range.end) {
    return &last;
  }
  const u32 size = range.end - range.begin;
  const auto data = memory.GetReadOnlySpan(buffer.data_address + range.begin, size);
  if (!data || !CountDrawUpload(frames, buffer, size)) {
    return nullptr;
  }
  const UploadAllocation upload = frames.Allocate(size, kDataAlignment);
  if (upload.memory == nullptr) {
    return nullptr;
  }
  CopyBufferData(buffer.encoding, upload.memory, *data);
  last = {.range = range,
          .memory = upload,
          .frame = frames.GetFrameNumber(),
          .change_count = buffer.change_count};
  return &last;
}

void BeginLock(BufferManagerData& manager_data, u32 header, u32 offset, u32 size, u32 flags) {
  BufferManagerData::BufferLock& lock = manager_data.locks[header];
  ++lock.count;
  if ((flags & kLockReadOnly) == 0) {
    const u64 end = size != 0 ? u64{offset} + size : UINT32_MAX;
    lock.range.Add({.begin = offset, .end = static_cast<u32>(std::min(end, u64{UINT32_MAX}))});
  }
}

// Returns the bytes that the title can have written, none without a lock that the renderer saw.
std::optional<DataRange> EndLock(BufferManagerData& manager_data, u32 header) {
  const auto found = manager_data.locks.find(header);
  if (found == manager_data.locks.end()) {
    return std::nullopt;
  }
  const DataRange range = found->second.range;
  if (--found->second.count == 0) {
    manager_data.locks.erase(found);
  }
  return range;
}

struct VideoCopy {
  BufferSlice source;
  BufferSlice destination;
};

// Copies a slice of upload memory to video memory in the open list. Empty without room for it.
BufferSlice CopyToVideoMemory(HostDevice& host, BufferManagerData& manager_data, BufferSlice source,
                              std::vector<VideoCopy>& copies) {
  const BufferSlice video =
      manager_data.pool.Allocate(host, nri::MemoryLocation::DEVICE, source.size);
  if (video) {
    copies.push_back({.source = source, .destination = video});
  }
  manager_data.video_memory_full |= !video;
  return video;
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

bool BufferManager::Impl::GetVertexBinding(u32 header, u32 offset, Binding& binding) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  if (const auto* const recent = FindCurrentRange(render, *buffers, header)) {
    SetVertexBinding(*recent, offset, binding);
    return true;
  }
  const BufferRange range = LookUpBuffer(render, *buffers, header, true);
  SetVertexBinding(range, offset, binding);
  return range.rewritten == nullptr;
}

void BufferManager::Impl::GetReadVertexBinding(u32 header, u32 offset,
                                               std::optional<DataRange> read,
                                               Binding& binding) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const BufferRange range = LookUpBuffer(render, *buffers, header, read.has_value());
  BufferResource* const buffer = range.rewritten;
  if (buffer == nullptr || !read || offset >= range.size) {
    SetVertexBinding(range, offset, binding);
    return;
  }
  const DataRange words = GetWords(read->begin, read->end, buffer->size);
  if (words.end <= buffer->changed.begin || words.begin >= buffer->changed.end) {
    // The title did not change what the draw reads.
    buffer->use.last_use = render.frames.GetSubmitValue();
    binding = {.buffer = {buffer->slice.buffer, u64{buffer->slice.offset} + offset},
               .size = range.size - offset,
               .vertex_buffer_slot = buffer->slice.vertex_buffer_slot,
               .address = buffer->slice.address + offset};
    return;
  }
  const BufferResource::DrawUpload* const upload =
      UploadForDraw(render.frames, *render.title_memory, *buffer, words);
  if (upload == nullptr) {
    SetVertexBinding(LookUpBuffer(render, *buffers, header, false), offset, binding);
    return;
  }
  // The offset can be below 0, before it is added to the one of the first vertex.
  const u64 start = u64{offset} - upload->range.begin;
  binding = {.buffer = {upload->memory.buffer.buffer, upload->memory.buffer.offset + start},
             .size = range.size - offset,
             .vertex_buffer_slot = 0,
             .address = upload->memory.address + start};
}

void BufferManager::Impl::GetIndexBinding(u32 header, u32 index_count, BufferEncoding& encoding,
                                          Binding& binding) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  const auto bind = [&encoding, &binding](const auto& range, const BufferEncoding& range_encoding) {
    encoding = range_encoding;
    binding = {.buffer = {range.buffer, range.offset},
               .size = range.buffer != nullptr ? range.size : 0,
               .vertex_buffer_slot = range.vertex_buffer_slot,
               .address = range.address};
  };
  if (const auto* const recent = FindCurrentRange(render, *buffers, header)) {
    bind(*recent, {.endian = static_cast<xenos::Endian>(recent->endian),
                   .index_32bit = recent->index_32bit});
    return;
  }
  const BufferRange range = LookUpBuffer(render, *buffers, header, true);
  if (range.rewritten != nullptr &&
      !CountDrawUpload(
          render.frames, *range.rewritten,
          u64{index_count} * (range.encoding.index_32bit ? sizeof(u32) : sizeof(u16)))) {
    bind(LookUpBuffer(render, *buffers, header, false), range.encoding);
    return;
  }
  bind(range, range.encoding);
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
  buffers->locks.erase(buffer.title_address);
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
    if (buffer->use.last_use + kMaxIdleSubmits >= submit ||
        (!crowded && ReadHeader(memory, header, current) && HasSameData(*buffer, current))) {
      return false;
    }
    FreeSlices(render.frames, buffers->pool, *buffer);
    buffers->locks.erase(header);
    return true;
  });
  if (destroyed != 0) {
    ResetRecentRanges();
  }
}

void BufferManager::Impl::CopyStaticData(CommandList& list) const {
  auto& render = owner.GetRenderDevice().GetImpl();
  BufferManagerData& manager_data = *buffers;
  std::deque<BufferManagerData::WaitingUpload>& waiting = manager_data.waiting_uploads;
  const u64 submit = render.frames.GetSubmitValue();
  std::vector<VideoCopy> copies;
  u64 copied_size = 0;
  const auto is_ready = [&](const StaticWait& wait,
                            const BufferManagerData::WaitingUpload& upload) {
    if (wait.upload_submit + wait.submits <= submit) {
      return true;
    }
    waiting.push_back(upload);
    waiting.back().submit = submit;
    return false;
  };
  const auto copy_buffer = [&](BufferResource* buffer,
                               const BufferManagerData::WaitingUpload& upload) {
    // The title can still write preloaded data, and its first draw adds the buffer again.
    if (buffer == nullptr || buffer->wait.upload_serial != upload.serial ||
        !buffer->changed.IsEmpty() || buffer->preloaded || !is_ready(buffer->wait, upload)) {
      return;
    }
    if (const BufferSlice video =
            CopyToVideoMemory(render.host, manager_data, buffer->slice, copies)) {
      FreeSlices(render.frames, manager_data.pool, *buffer);
      buffer->slice = video;
      buffer->rewritten = false;
      ++buffer->use.version;
      copied_size += video.size;
    }
  };
  while (!waiting.empty() && waiting.front().submit + StaticWait::kMinSubmits <= submit &&
         copies.size() < kMaxVideoCopies && copied_size < kMaxVideoCopySize &&
         !manager_data.video_memory_full) {
    const BufferManagerData::WaitingUpload upload = waiting.front();
    waiting.pop_front();
    if (!upload.in_block) {
      BufferResource* buffer = render.FindBuffer(upload.address);
      if (buffer == nullptr) {
        const auto found = manager_data.title_buffers.find(upload.address);
        buffer = found != manager_data.title_buffers.end() ? found->second.get() : nullptr;
      }
      copy_buffer(buffer, upload);
      continue;
    }
    const auto found = FindBlock(manager_data, upload.address);
    if (found == manager_data.blocks.end()) {
      continue;
    }
    auto& [base, block] = *found;
    const auto entry = block.ranges.find(upload.address - base);
    if (entry == block.ranges.end()) {
      continue;
    }
    BufferManagerData::UploadedRange& range = entry->second;
    if (range.separate != nullptr) {
      copy_buffer(range.separate.get(), upload);
    } else if (range.changed.IsEmpty() && range.wait.upload_serial == upload.serial &&
               block.video_size + range.size <= 2 * u64{block.size} &&
               is_ready(range.wait, upload)) {
      BufferSlice source = block.slice;
      source.offset += entry->first;
      source.size = range.size;
      range.video = CopyToVideoMemory(render.host, manager_data, source, copies);
      if (range.video) {
        range.copy_submit = submit;
        ++range.use.version;
        block.video_size += range.video.size;
        copied_size += range.video.size;
      }
    }
  }
  if (copies.empty()) {
    return;
  }
  REX_PROFILE_GPU_SCOPE(render.profile_zones, "Static buffers");
  std::vector<nri::Buffer*> destinations;
  for (const VideoCopy& copy : copies) {
    if (!std::ranges::contains(destinations, copy.destination.buffer)) {
      destinations.push_back(copy.destination.buffer);
    }
  }
  // No draw of this list read the buffers yet. Direct3D 12 starts each list in the common state.
  for (nri::Buffer* const buffer : destinations) {
    list.Transition(buffer, render.host.IsVulkan() ? kBufferDrawRead : nri::AccessStage{},
                    kBufferCopyDestination);
  }
  for (const auto& [source, destination] : copies) {
    list.CopyBuffer({destination.buffer, destination.offset}, {source.buffer, source.offset},
                    source.size);
  }
  for (nri::Buffer* const buffer : destinations) {
    list.Transition(buffer, kBufferCopyDestination, kBufferDrawRead);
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
  if (!own && unlocking_buffer == buffer) {
    return false;
  }
  const std::optional<DataRange> locked = EndLock(*buffers, buffer);
  const DataRange written = locked.value_or(DataRange{.begin = 0, .end = UINT32_MAX});
  if (!own) {
    BufferResource current;
    if (!written.IsEmpty() && ReadHeader(memory, buffer, current) && written.begin < current.size) {
      if (const auto block = FindBlock(*buffers, current.data_address);
          block != buffers->blocks.end()) {
        UpdateBlock(render.host, render.frames, *buffers, memory, block->first, block->second,
                    current.data_address + written.begin,
                    u64{current.data_address} + std::min(written.end, current.size),
                    locked.has_value());
      }
    }
    const auto found = buffers->title_buffers.find(buffer);
    resource = found != buffers->title_buffers.end() ? found->second.get() : nullptr;
  }
  if (resource != nullptr) {
    AddChange(*resource, GetWords(written.begin, written.end, resource->size));
    UpdateBuffer(render.host, render.frames, *buffers, memory, *resource);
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
  for (auto& [base, block] : manager_data.blocks) {
    UpdateBlock(render.host, render.frames, manager_data, memory, base, block, address, end, true);
  }
  for (const auto& [header, buffer] : manager_data.title_buffers) {
    const u64 start = buffer->data_address;
    if (start < end && start + buffer->size > address) {
      AddChange(*buffer,
                GetWords(std::max(u64{address}, start) - start, end - start, buffer->size));
      UpdateBuffer(render.host, render.frames, manager_data, memory, *buffer);
    }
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
  const BufferResource* const resource = render.FindBuffer(buffer);
  if (resource != nullptr && offset >= resource->size) {
    return 0;
  }
  BeginLock(*GetImpl().buffers, buffer, offset, size, flags);
  if (resource != nullptr) {
    return resource->data_address + offset;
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
  const BufferResource* const resource = render.FindBuffer(buffer);
  if (resource != nullptr && offset >= resource->size) {
    return 0;
  }
  BeginLock(*GetImpl().buffers, buffer, offset, size, flags);
  if (resource != nullptr) {
    return resource->data_address + offset;
  }
  lock.unlock();
  return kernel::xd3d::BufferManagerBase::LockIndexBuffer(buffer, offset, size,
                                                          flags | kLockNoGPUCacheInvalidation);
}

void BufferManager::UnlockVertexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    const ScopeGuard reset([] { unlocking_buffer = 0; });
    unlocking_buffer = buffer;
    kernel::xd3d::BufferManagerBase::UnlockVertexBuffer(buffer);
  }
}

void BufferManager::UnlockIndexBuffer(u32 buffer) {
  if (!GetImpl().UploadRendererBuffer(buffer)) {
    const ScopeGuard reset([] { unlocking_buffer = 0; });
    unlocking_buffer = buffer;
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
                 resource, false, true);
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
      manager_data.locks.clear();
      manager_data.waiting_uploads.clear();
      manager_data.video_memory_full = false;
      manager_data.pool.Clear(render.frames);
      ++manager_data.generation;
    }
  }
  kernel::xd3d::BufferManagerBase::OnDetachTitle();
}

}  // namespace rex::gpu::xd3d
