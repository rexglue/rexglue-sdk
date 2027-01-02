/**
 * @file        gpu/xd3d/buffer_pool.h
 * @brief       Parts of larger host buffers for the vertex and index data of the title
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/utility.h>

#include "gpu/xd3d/nri.h"

namespace rex::gpu::xd3d {

class FrameRing;
class HostDevice;

// A part of a host buffer. The title can read past the end, where another slice follows.
struct BufferSlice {
  nri::Buffer* buffer = nullptr;
  u32 offset = 0;
  u32 size = 0;                 // with the padding at the end
  u32 vertex_buffer_slot = 0;   // Direct3D 12 raw view of the whole host buffer, 0 for none
  u64 address = 0;              // of the slice
  std::byte* memory = nullptr;  // null in memory that the CPU cannot write

  explicit operator bool() const { return buffer != nullptr; }
};

// A host buffer needs 64 KB in a Direct3D 12 heap, so small slices share larger host buffers.
// Requires the renderer mutex.
class BufferPool : public NonCopyable {
 public:
  // Empty on failure.
  BufferSlice Allocate(HostDevice& host, nri::MemoryLocation location, u32 size);
  // Clears the slice. Its memory is free after the GPU finished the list that is open or comes
  // next.
  void Free(const FrameRing& frames, BufferSlice& slice);
  // Each swap. Takes back the memory of freed slices and destroys host buffers without a slice.
  void Update(FrameRing& frames);
  // Destroys every host buffer, and no slice is valid after that.
  void Clear(FrameRing& frames);

 private:
  // The free ranges of a host buffer. A slice takes the smallest one that fits.
  class FreeList {
   public:
    explicit FreeList(u32 size) { Add(0, size); }
    std::optional<u32> Allocate(u32 size);
    // Joins the range with the free ranges next to it.
    void Free(u32 offset, u32 size);

   private:
    void Add(u32 offset, u32 size);
    void Remove(std::map<u32, u32>::iterator range);

    std::map<u32, u32> by_offset_;           // offset to size
    std::set<std::pair<u32, u32>> by_size_;  // size and offset
  };

  struct Block {
    Block(nri::MemoryLocation location, u32 size) : location(location), size(size), free(size) {}

    nri::MemoryLocation location;
    NRIPtr<nri::Buffer> buffer;
    u32 size;
    u32 vertex_buffer_slot = 0;
    u64 address = 0;
    std::byte* memory = nullptr;
    FreeList free;
    u32 slice_count = 0;
    u64 last_use = 0;  // the submit value when the last slice was freed
  };

  struct FreedSlice {
    BufferSlice slice;
    u64 last_use = 0;  // the last submit that can read the slice
  };

  static BufferSlice TakeSlice(Block& block, u32 size);
  Block* CreateBlock(HostDevice& host, nri::MemoryLocation location, u32 size);
  static void DestroyBlock(FrameRing& frames, Block& block);

  std::vector<Block> blocks_;
  std::vector<FreedSlice> freed_;
};

}  // namespace rex::gpu::xd3d
