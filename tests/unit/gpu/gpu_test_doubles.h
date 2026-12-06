/**
 * @file        tests/unit/gpu/gpu_test_doubles.h
 * @brief       Device-free shared memory and primitive processor doubles for GPU tests.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::test {

class TestSharedMemory final : public rex::gpu::SharedMemory {
 public:
  explicit TestSharedMemory(FakeTitleContext& title) : SharedMemory(title, title) {
    InitializeCommon();
  }

  rex::u32 PageSizeLog2() const { return GetPageSizeLog2(); }

  rex::u32 uploads = 0;
  rex::u64 pages = 0;
  bool record = false;
  /** False leaves the uploaded pages invalid, so the next request uploads them again. */
  bool mark_valid = true;
  std::vector<std::pair<rex::u32, rex::u32>> recorded;

 protected:
  bool UploadRanges(const std::vector<std::pair<rex::u32, rex::u32>>& ranges) override {
    ++uploads;
    for (const auto& [start, count] : ranges) {
      pages += count;
      if (mark_valid) {
        MarkRangeValid(start << GetPageSizeLog2(), count << GetPageSizeLog2(), false);
      }
    }
    if (record) {
      recorded.insert(recorded.end(), ranges.begin(), ranges.end());
    }
    return true;
  }
};

class UnusedSharedMemory final : public rex::gpu::SharedMemory {
 public:
  explicit UnusedSharedMemory(rex::test::FakeTitleContext& title) : SharedMemory(title, title) {}

 protected:
  bool UploadRanges(const std::vector<std::pair<rex::u32, rex::u32>>&) override { return false; }
};

class RecordingPrimitiveProcessor final : public rex::gpu::PrimitiveProcessor {
 public:
  RecordingPrimitiveProcessor(const rex::xenos::RegisterFile& registers,
                              const rex::gpu::XenosSettings& settings,
                              rex::test::FakeTitleContext& title, rex::gpu::SharedMemory& shared)
      : PrimitiveProcessor(registers, settings, title, title, shared) {}

  bool Init(bool triangle_fans_supported) {
    return InitializeCommon(true, triangle_fans_supported, true, true, true, true);
  }

  std::vector<rex::u16> ReadIndices(const ProcessingResult& result) const {
    const std::vector<rex::u8>* bytes = &builtin_;
    size_t offset = result.host_index_buffer_handle;
    if (result.index_buffer_type == kHostConverted) {
      bytes = &converted_[result.host_index_buffer_handle];
      offset = 0;
    }
    std::vector<rex::u16> indices(result.host_draw_vertex_count);
    std::memcpy(indices.data(), bytes->data() + offset, indices.size() * sizeof(rex::u16));
    return indices;
  }

 protected:
  bool InitializeBuiltinIndexBuffer(size_t size_bytes,
                                    std::function<void(void*)> fill_callback) override {
    builtin_.assign(size_bytes, 0);
    fill_callback(builtin_.data());
    return true;
  }
  void* RequestHostConvertedIndexBufferForCurrentFrame(rex::xenos::IndexFormat format,
                                                       rex::u32 index_count, bool, rex::u32,
                                                       size_t& driver_handle_out) override {
    REQUIRE(format == rex::xenos::IndexFormat::kInt16);
    converted_.emplace_back(index_count * sizeof(rex::u16) + 16);
    driver_handle_out = converted_.size() - 1;
    return converted_.back().data();
  }

 private:
  std::vector<rex::u8> builtin_;
  std::vector<std::vector<rex::u8>> converted_;
};

}  // namespace rex::test
