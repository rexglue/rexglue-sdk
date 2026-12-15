/**
 * @file        tests/unit/gpu/buffer_range_readback_test.cpp
 * @brief       Copies of Direct3D 12 buffer ranges into host memory from any thread.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <thread>
#include <vector>

#include "d3d12_warp_draw.h"

#include "gpu/xenos/d3d12/buffer_range_readback.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"

using rex::PhysicalRange;
using rex::u32;
using rex::u8;
using rex::gpu::d3d12::BufferRangeReadback;
using rex::test::WARPDevice;

namespace {

namespace objects = rex::gpu::d3d12::objects;

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

constexpr u32 kSourceSize = 0x10000;

/** The source byte at an address, for the value of one GPU write. */
u8 GetPattern(u32 address, u32 seed) {
  return static_cast<u8>((address * 37) ^ (address >> 8) ^ seed);
}

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, const D3D12_HEAP_PROPERTIES& heap,
                                    u32 size, D3D12_RESOURCE_FLAGS flags,
                                    D3D12_RESOURCE_STATES state) {
  D3D12_RESOURCE_DESC desc;
  objects::FillBufferResourceDesc(desc, size, flags);
  ComPtr<ID3D12Resource> buffer;
  REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                    nullptr, IID_PPV_ARGS(&buffer))));
  return buffer;
}

/** A buffer the queue writes, left in the unordered access state as the shared memory buffer is. */
struct SourceBuffer {
  explicit SourceBuffer(const WARPDevice& warp) : queue(warp.GetQueue()) {
    ID3D12Device* device = warp.GetDevice();
    buffer = CreateBuffer(device, objects::kHeapPropertiesDefault, kSourceSize,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    upload = CreateBuffer(device, objects::kHeapPropertiesUpload, kSourceSize,
                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    REQUIRE(SUCCEEDED(
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                nullptr, IID_PPV_ARGS(&list))));
    REQUIRE(SUCCEEDED(list->Close()));
  }

  /** Submits a write of the pattern without waiting for it. The previous one must be complete. */
  void Write(u32 seed) {
    u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    for (u32 i = 0; i < kSourceSize; ++i) {
      mapped[i] = GetPattern(i, seed);
    }
    upload->Unmap(0, nullptr);
    REQUIRE(SUCCEEDED(allocator->Reset()));
    REQUIRE(SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
    list->CopyBufferRegion(buffer.Get(), 0, upload.Get(), 0, kSourceSize);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &barrier);
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
  }

  ID3D12CommandQueue* queue;
  ComPtr<ID3D12Resource> buffer;
  ComPtr<ID3D12Resource> upload;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
};

}  // namespace

REX_TEST_CASE("Buffer range readback copies what the queue wrote before it", "[gpu][dxbc][warp]") {
  WARPDevice warp;
  if (!warp.IsAvailable()) {
    SKIP("No software Direct3D 12 device");
  }
  SourceBuffer source(warp);
  BufferRangeReadback readback;
  u32 largest_buffer = 0;
  std::vector<u8> memory;
  const auto copy = [&](const std::vector<PhysicalRange>& ranges, u32 skipped_address) {
    bool copied = false;
    // The thread that accesses guest memory is not the one that submits.
    std::thread([&] {
      copied = readback.Copy(
          warp.GetDevice(), warp.GetQueue(), source.buffer.Get(), ranges, D3D12_HEAP_FLAG_NONE,
          [&](u32 length) { return largest_buffer = (length + 0xFFF) & ~u32{0xFFF}; },
          [&](PhysicalRange range) {
            return range.address == skipped_address ? nullptr : memory.data() + range.address;
          });
    }).join();
    return copied;
  };
  const auto check_memory = [&](u32 seed, const std::vector<PhysicalRange>& ranges) {
    u32 wrong = 0;
    for (u32 i = 0; i < kSourceSize; ++i) {
      bool copied = false;
      for (const PhysicalRange& range : ranges) {
        copied |= i - range.address < range.length;
      }
      wrong += memory[i] != (copied ? GetPattern(i, seed) : 0xEE);
    }
    CHECK(wrong == 0);
  };

  memory.assign(kSourceSize, 0xEE);
  source.Write(0x11);
  REQUIRE(copy({{0x1000, 0x1000}, {0x3010, 0x7F4}}, UINT32_MAX));
  check_memory(0x11, {{0x1000, 0x1000}, {0x3010, 0x7F4}});
  CHECK(largest_buffer == 0x2000);

  // A later write, and more bytes than the readback buffer holds.
  memory.assign(kSourceSize, 0xEE);
  source.Write(0x22);
  REQUIRE(copy({{0, 0x8000}, {0xF000, 0x1000}}, UINT32_MAX));
  check_memory(0x22, {{0, 0x8000}, {0xF000, 0x1000}});
  CHECK(largest_buffer == 0x9000);

  // A range without a destination is skipped, and the buffer is kept.
  largest_buffer = 0;
  memory.assign(kSourceSize, 0xEE);
  REQUIRE(copy({{0x2000, 0x1000}, {0x5000, 0x1000}, {0x7000, 0x1000}}, 0x5000));
  check_memory(0x22, {{0x2000, 0x1000}, {0x7000, 0x1000}});
  CHECK(largest_buffer == 0);

  CHECK_FALSE(copy({}, UINT32_MAX));
  readback.Shutdown();
  // It can be used again after a shutdown.
  memory.assign(kSourceSize, 0xEE);
  source.Write(0x33);
  REQUIRE(copy({{0x100, 4}}, UINT32_MAX));
  check_memory(0x33, {{0x100, 4}});
  readback.Shutdown();
}

REX_TEST_CASE("Awaiting the queue waits for the work it got", "[gpu][dxbc][warp]") {
  WARPDevice warp;
  if (!warp.IsAvailable()) {
    SKIP("No software Direct3D 12 device");
  }
  SourceBuffer source(warp);
  ComPtr<ID3D12Fence> fence;
  REQUIRE(SUCCEEDED(warp.GetDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
  BufferRangeReadback readback;
  for (u32 i = 1; i <= 3; ++i) {
    source.Write(i);
    REQUIRE(SUCCEEDED(warp.GetQueue()->Signal(fence.Get(), i)));
    REQUIRE(readback.AwaitQueue(warp.GetDevice(), warp.GetQueue()));
    CHECK(fence->GetCompletedValue() == i);
  }
  readback.Shutdown();
}
