/**
 * @file        tests/unit/gpu/gpu_test_double.h
 * @brief       Shared memory, primitive processor and texture cache doubles with no device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::test {

/** A tiled 2D 8_8_8_8 texture with one level. */
inline rex::xenos::TextureFetch MakeTextureFetch2D(rex::u32 address, rex::u32 width,
                                                   rex::u32 height) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.endianness = rex::xenos::Endian::k8in32;
  fetch.tiled = 1;
  fetch.pitch = width >> 5;
  fetch.base_address = address >> 12;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  return fetch;
}

inline void SetTextureFetch(rex::xenos::RegisterFile& registers, rex::u32 index,
                            const rex::xenos::TextureFetch& fetch) {
  std::memcpy(
      &registers.values[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) +
                        (sizeof(fetch) / sizeof(rex::u32)) * index],
      &fetch, sizeof(fetch));
}

class TestSharedMemory final : public rex::gpu::SharedMemory {
 public:
  /** A sparse_granularity_log2 other than UINT32_MAX makes the host memory sparse. */
  explicit TestSharedMemory(FakeTitleContext& title, rex::u32 sparse_granularity_log2 = UINT32_MAX)
      : SharedMemory(title, title) {
    InitializeCommon();
    if (sparse_granularity_log2 != UINT32_MAX) {
      InitializeSparseHostGPUMemory(sparse_granularity_log2);
    }
  }
  /** Shared memory on another title context, such as the kernel one with real write watches. */
  TestSharedMemory(rex::IPhysicalMemory& memory, rex::IPhysicalWriteWatch& watch)
      : SharedMemory(memory, watch) {
    InitializeCommon();
  }

  rex::u32 PageSizeLog2() const { return GetPageSizeLog2(); }

  /** Tracks the pages used until the next call, so uploads tell whether they are early. */
  void BeginSubmission() {
    if (!IsTrackingSubmissionPages()) {
      TrackSubmissionPages();
    }
    ClearSubmissionPages();
  }
  /** Whether each upload came before any use of its pages in the submission. */
  std::vector<bool> early;

  rex::u32 uploads = 0;
  rex::u64 pages = 0;
  bool record = false;
  /** False leaves the uploaded pages invalid, so the next request uploads them again. */
  bool mark_valid = true;
  std::vector<std::pair<rex::u32, rex::u32>> recorded;
  /** The sparse allocations made, in allocations. */
  rex::u64 sparse_allocations = 0;

 protected:
  bool AllocateSparseHostGPUMemoryRange(rex::u32, rex::u32 length_allocations) override {
    sparse_allocations += length_allocations;
    return true;
  }
  bool UploadRanges(const std::vector<std::pair<rex::u32, rex::u32>>& ranges) override {
    ++uploads;
    early.push_back(IsUploadBeforeUse());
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

  bool Init(bool triangle_fans_supported, bool full_32bit_vertex_indices_supported = true,
            bool line_tessellation_supported = false) {
    return InitializeCommon(full_32bit_vertex_indices_supported, triangle_fans_supported, true,
                            true, true, true, line_tessellation_supported);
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

  /** The 32 bit indices of a converted index buffer. */
  std::vector<rex::u32> ReadConvertedIndices32(const ProcessingResult& result) const {
    std::vector<rex::u32> indices(result.host_draw_vertex_count);
    std::memcpy(indices.data(), converted_[result.host_index_buffer_handle].data(),
                indices.size() * sizeof(rex::u32));
    return indices;
  }

  /** Index buffers converted so far. */
  size_t Conversions() const { return converted_.size(); }

  /** Called when a converted index buffer is requested, before the conversion writes it. */
  std::function<void()> on_convert;
  /** Accepts 32 bit converted index buffers, read with ReadConvertedIndices32. */
  bool allow_32bit_conversions = false;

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
    REQUIRE((format == rex::xenos::IndexFormat::kInt16 || allow_32bit_conversions));
    if (on_convert) {
      on_convert();
    }
    converted_.emplace_back(index_count * (format == rex::xenos::IndexFormat::kInt32
                                               ? sizeof(rex::u32)
                                               : sizeof(rex::u16)) +
                            16);
    driver_handle_out = converted_.size() - 1;
    return converted_.back().data();
  }

 private:
  std::vector<rex::u8> builtin_;
  std::vector<std::vector<rex::u8>> converted_;
};

/** Counts texture loads and logs binding updates without any host textures. */
class TestTextureCache final : public rex::gpu::TextureCache {
 public:
  TestTextureCache(const rex::xenos::RegisterFile& register_file,
                   const rex::gpu::XenosSettings& settings, rex::gpu::SharedMemory& shared_memory,
                   rex::u32 draw_resolution_scale_x = 1, rex::u32 draw_resolution_scale_y = 1)
      : TextureCache(register_file, settings, shared_memory, draw_resolution_scale_x,
                     draw_resolution_scale_y) {}

  using TextureCache::GetHostExtent;
  using TextureCache::GetScaledResolveMipGenerationMask;
  using TextureCache::GetScaledResolveRuns;
  using TextureCache::GetScaledResolveSkip;
  using TextureCache::GetTextureKeyFromFetchConstant;
  using TextureCache::IsRangeScaledResolved;
  using TextureCache::LoadTextureData;
  using TextureCache::ScaledResolveRun;
  using TextureCache::ScaledResolveSkip;
  using TextureCache::SetFixedGuestValues;
  using TextureCache::SetGammaBeforeFilter;
  using TextureCache::SetPointSnap;
  using TextureCache::Texture;
  using TextureCache::TextureKey;

  rex::u32 loads = 0;
  rex::u64 load_bytes = 0;
  std::vector<rex::u32> binding_masks;
  /** Fetch constant slots passed to UpdateHostTextureBindings, summed over all calls. */
  rex::u64 binding_slots = 0;
  /** False stops binding_masks from growing, for benchmarks. */
  bool record_binding_masks = true;
  bool scaled_resolve_supported = false;
  /** True reports loading textures over scaled resolve data at 1x as a backend that can does. */
  bool scaled_resolves_at_1x = false;
  /** True keeps 1D textures wider than 8192 texels as rows of 8192 texels. */
  bool wide_1d_texture_supported = false;
  /** The swizzle from the host format's components to the guest format's. */
  rex::u32 host_format_swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  /** Calls of CreateTexture, failed ones included. */
  rex::u32 creates = 0;
  /** True makes CreateTexture fail. */
  bool fail_creation = false;
  /** True gives created textures a signed view of the same resource in another format. */
  bool shared_signed_view = false;
  /** True makes loads generate mips as a backend that can does. */
  bool generates_scaled_mips = false;
  /** The mips the latest load generated, and the loads of mips that loaded at least one level. */
  rex::u32 generated_mips = 0;
  rex::u32 mip_loads = 0;

  /** The texture bound to the fetch constant by the latest request, or null. */
  const Texture* BoundTexture(rex::u32 index) const {
    const TextureBinding* binding = GetValidTextureBinding(index);
    return binding ? binding->texture : nullptr;
  }

  /** The signed version bound to the fetch constant by the latest request, or null. */
  const Texture* BoundSignedTexture(rex::u32 index) const {
    const TextureBinding* binding = GetValidTextureBinding(index);
    return binding ? binding->texture_signed : nullptr;
  }

  bool CommitScaledResolveMemory(rex::u32, rex::u32, rex::u32) override { return true; }

 protected:
  class TestTexture final : public Texture {
   public:
    TestTexture(TextureCache& texture_cache, const TextureKey& key, bool track_usage = true)
        : Texture(texture_cache, key, track_usage) {
      SetHostMemoryUsage(0);
    }
  };

 public:
  /** A texture the cache does not own, like a backend's 3D as 2D wrapper. */
  std::unique_ptr<Texture> CreateUntrackedTexture(const TextureKey& key) {
    return std::make_unique<TestTexture>(*this, key, false);
  }

 protected:
  bool IsScaledResolveSupportedForFormat(TextureKey) const override {
    return scaled_resolve_supported;
  }
  bool IsSignedVersionSeparateForFormat(TextureKey key) const override {
    return key.linear_components != 0;
  }
  bool CanLoadScaledResolvesAt1x() const override { return scaled_resolves_at_1x; }
  bool IsWide1DTextureSupported() const override { return wide_1d_texture_supported; }
  rex::u32 GetHostFormatSwizzle(TextureKey) const override { return host_format_swizzle; }
  /** The largest guest limits, so no guest texture is reduced. */
  rex::u32 GetMaxHostTextureWidthHeight(rex::xenos::DataDimension) const override {
    return rex::xenos::kTexture2DCubeMaxWidthHeight;
  }
  rex::u32 GetMaxHostTextureDepthOrArraySize(rex::xenos::DataDimension) const override {
    return rex::xenos::kTexture3DMaxDepth;
  }
  std::unique_ptr<Texture> CreateTexture(TextureKey key) override {
    ++creates;
    if (fail_creation) {
      return nullptr;
    }
    auto texture = std::make_unique<TestTexture>(*this, key);
    if (shared_signed_view) {
      texture->SetHasSharedSignedView();
    }
    return texture;
  }
  bool LoadHostTextureDataFromResidentMemory(Texture& texture, bool load_base,
                                             bool load_mips) override {
    ++loads;
    if (load_base) {
      load_bytes += texture.GetGuestBaseSize();
    }
    if (load_mips) {
      load_bytes += texture.GetGuestMipsSize();
    }
    if (generates_scaled_mips) {
      generated_mips = GetScaledResolveMipGenerationMask(texture);
      texture.SetScaledMipsGenerated(generated_mips != 0);
      rex::u32 max_level = texture.GetKey().mip_max_level;
      if (load_mips && (rex::gpu::GetLevelRangeMask(1, max_level) & ~generated_mips)) {
        ++mip_loads;
      }
    }
    return true;
  }
  void UpdateHostTextureBindings(rex::u32 fetch_constant_mask) override {
    binding_slots += static_cast<rex::u64>(std::popcount(fetch_constant_mask));
    if (record_binding_masks) {
      binding_masks.push_back(fetch_constant_mask);
    }
  }
};

}  // namespace rex::test
