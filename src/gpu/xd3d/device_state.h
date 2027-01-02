/**
 * @file        gpu/xd3d/device_state.h
 * @brief       The private state of the device and its managers, and the resources they hold
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <rex/gpu/xd3d.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/memory_view.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/shader_cache.h>
#include <rex/xenos/state.h>

#include "gpu/xd3d/buffer_pool.h"
#include "gpu/xd3d/command_list.h"
#include "gpu/xd3d/format.h"
#include "gpu/xd3d/frame_ring.h"
#include "gpu/xd3d/host_device.h"
#include "gpu/xd3d/nri.h"
#include "gpu/xenos/gpu_timestamp_ring.h"
#include "gpu/xenos/host/gpu_profile_zones.h"

struct ImDrawData;

namespace rex::gpu::xd3d {

inline constexpr u32 kVertexInputCount = 16;

inline constexpr u32 kLockNoGPUCacheInvalidation = 0x2;
inline constexpr u32 kLockReadOnly = 0x10;

// The view of a texture for the signs, the number format and the swizzle of one title format.
struct SampledView {
  u32 title_format = 0;
  NRIPtr<nri::Descriptor> view;
  NRIPtr<nri::Descriptor> linear_view;  // the values after the gamma curve, null without one
  u32 slot = 0;
  u32 linear_slot = 0;
};

inline constexpr u64 kNoWriteSerial = ~u64{0};

struct HostTextureBase : NonCopyable {
  HostTextureInfo info;
  u32 title_address = 0;  // 0 for a texture of the project or a scratch texture
  u32 title_width = 0;
  u32 title_height = 0;
  u32 title_format = 0;
  bool bgra = false;  // the first component of the title is in the blue channel
  u32 title_sample_count = 1;
  std::optional<u32> edram_base;  // the first tile, from the parameters of the title
  i32 exponent_bias = 0;
  bool released = false;  // by the title
  bool surface = false;
  bool volume = false;
  bool packed_mips = false;  // the levels of 16 texels or less share tiles
  bool from_title_header = false;
  // The words of the header of a surface that the title built without CreateSurface.
  std::optional<std::array<u32, 4>> title_surface;
  NRIPtr<nri::Texture> texture;
  NRIPtr<nri::Descriptor> view;
  NRIPtr<nri::Descriptor> linear_view;  // the values after the gamma curve, null without one
  NRIPtr<nri::Descriptor> attachment;
  nri::Format format = nri::Format::UNKNOWN;
  u32 slot = 0;
  u32 linear_slot = 0;
  std::vector<SampledView> other_views;  // for other title formats, and 0 for the stored channels
  // The texels after the gamma curve, for a format without an sRGB view. Null for none.
  NRIPtr<nri::Texture> linear_copy;
  nri::AccessLayoutStage linear_copy_state = kStateUndefined;
  // The write_serial at the last upload of every texel of the title, or kNoWriteSerial. The copy
  // has the texels of that upload.
  u64 linear_copy_serial = 0;
  bool linear_copy_refused = false;  // until the next load of the title memory
  nri::AccessLayoutStage state = kStateUndefined;
  f32 scale_x = 1.0f;
  f32 scale_y = 1.0f;
  bool content_undefined = true;
  bool takes_content = false;             // CopyStartContent runs before the first use
  HostTexture* content_source = nullptr;  // the surface that CopyStartContent reads
  u64 content_serial = 0;                 // the write_serial of the source at the creation
  // Of the last write of the renderer, 0 for none. A load of the title memory sets it to 0.
  u64 write_serial = 0;
  // Of the title memory before the first of these writes or a pending resolve, none without one.
  std::optional<u64> memory_hash;
  bool cpu_written = false;
  bool linear_content = false;  // copied from a gamma surface, which holds linear values here
  bool scale_decided = false;
  bool follows_source = false;     // a whole resolve gave the texture the scale of its source
  bool keeps_base_format = false;  // a resolve needed the signed or linear view of the base format
  u32 scale_source_address = 0;    // the source that gave the first scale, 0 for none
  u32 scale_changes = 0;
  HostTexture* resolve_source = nullptr;
  std::vector<HostTexture*> resolve_destinations;
  f32 resolve_exponent_scale = 1.0f;
  u32 resolve_level = 0;
  u32 resolve_layer = 0;
  u32 resolve_sample_mask = 0;
  bool resolve_swaps_red_blue = false;
  // Both are set while CopyResolve copies a resolve to the texture.
  std::optional<bool> copy_swaps_red_blue;
  const HostTexture* copy_source = nullptr;
  HostTexture* dimension_textures[4] = {};
  u32 locked_address = 0;  // the guest memory that LockRect returned
  u32 lock_count = 0;
  bool locked_for_write = false;  // by one of the open locks
  std::array<u32, 6> fetch{};     // the fetch constant in the header of the title
  u32 first_level = 0;            // the first level that was read from the memory of the title
  u64 last_use = 0;         // the submit value when a texture or surface of the title was last used
  u64 header_last_use = 0;  // the submit value when this header of the title was last looked up
  // The headers of the title for the same texels share one texture. One header holds it in the
  // registry, and each other header has an entry without host objects.
  HostTexture* shared = nullptr;
  std::vector<HostTexture*> sharing_headers;
};

class HostTexture : public HostTextureBase {
 public:
  std::unique_ptr<HostTexture> first_slice;  // the first slice of a volume, for a 2D fetch
};

// True when the title owns the header.
inline bool IsTitleHeader(const HostTexture& texture) {
  return texture.from_title_header || texture.title_surface.has_value();
}

// How the bytes of a guest buffer become host data.
struct BufferEncoding {
  xenos::Endian endian = xenos::Endian::k8in32;
  bool index_32bit = false;
  bool operator==(const BufferEncoding&) const = default;
};

inline constexpr u32 kIndexMask = 0xFFFFFF;

// Writes the data in host byte order, 32 bit indices with the 24 bits that a draw uses.
void CopyBufferData(const BufferEncoding& encoding, void* output, std::span<const std::byte> data);

// The bytes of a buffer from begin to the one before end.
struct DataRange {
  u32 begin = 0;
  u32 end = 0;

  bool IsEmpty() const { return begin >= end; }
  // Covers the other range too, with the bytes between them.
  void Add(const DataRange& other) {
    if (IsEmpty()) {
      *this = other;
    } else if (!other.IsEmpty()) {
      begin = std::min(begin, other.begin);
      end = std::max(end, other.end);
    }
  }
};

struct BufferUse {
  u64 last_use = 0;  // the last submit that reads the data, 0 for none
  u32 version = 0;   // raised when the data moves to other host memory
};

// The wait of uploaded data for its copy to video memory.
struct StaticWait {
  static constexpr u32 kMinSubmits = 8;
  static constexpr u32 kMaxSubmits = 1024;

  u64 upload_serial = 0;      // of the last upload, which ends the wait of an earlier one
  u64 upload_submit = 0;      // the submit value at the last upload
  u32 submits = kMinSubmits;  // the submits without an upload before the copy

  // The title changed data that was in video memory, and the next copy waits longer.
  void Extend() { submits = std::min(submits * 8, kMaxSubmits); }
};

struct BufferResource : NonCopyable {
  struct SpareSlice {
    BufferSlice slice;
    u64 last_use = 0;
    DataRange outdated;  // the title changed these bytes after the last upload to the slice
  };
  // The bytes that a draw read, in the memory of one frame.
  struct DrawUpload {
    DataRange range;
    UploadAllocation memory;
    u64 frame = 0;  // FrameRing::GetFrameNumber
    u64 change_count = 0;
  };
  u32 title_address = 0;
  u32 data_address = 0;
  u32 size = 0;
  bool is_index_buffer = false;
  BufferEncoding encoding;
  bool preloaded = false;  // no draw used the data since the title set its address
  u64 preloaded_hash = 0;  // of the data at that time, 0 when it is not known
  BufferSlice slice;       // the data on the host, empty before the first upload
  DataRange changed;       // the title changed these bytes after the last upload to the slice
  BufferUse use;
  StaticWait wait;
  bool in_block = false;  // BufferManagerData::UploadedRange::separate
  // The title changed the data while the GPU read it. The next changes wait for a draw, which
  // uploads only the bytes that it reads.
  bool rewritten = false;
  u64 change_count = 0;
  u64 draw_upload_size = 0;  // of all draws since the last change
  u64 draw_upload_submit = 0;
  DrawUpload draw_upload;
  // Earlier slices of data that the title wrote again while the GPU read it.
  std::vector<SpareSlice> spares;
};

struct ShaderResource {
  // A bool or loop constant that the shader sets, as (old value & mask) | value.
  struct Literal {
    u32 word = 0;  // from DeviceConstants::vertex_bools
    u32 mask = 0;
    u32 value = 0;
  };
  u64 hash = 0;
  const std::vector<Literal>* literals = nullptr;  // in ShaderManagerData, null for none
};

struct VertexInputLocation {
  bool declared = false;
  u8 stream = 0;
  u16 offset = 0;
};

struct VertexDeclarationResource {
  u64 hash = 0;
  std::vector<nri::VertexAttributeDesc> attributes;
  std::array<u32, kVertexInputCount> types{};
  std::array<VertexInputLocation, kVertexInputCount> sources{};
  u32 stream_mask = 0;  // bit n for an attribute that reads stream n
  // Of the element bytes in the memory of the title, for a declaration that the title built.
  u64 title_elements_hash = 0;
};

inline constexpr u32 kPipelineKeyVersion = 9;

struct BlendKey {
  bool enable = false;
  nri::BlendFactor source = nri::BlendFactor::ONE;
  nri::BlendFactor destination = nri::BlendFactor::ZERO;
  nri::BlendOp op = nri::BlendOp::ADD;
  nri::BlendFactor source_alpha = nri::BlendFactor::ONE;
  nri::BlendFactor destination_alpha = nri::BlendFactor::ZERO;
  nri::BlendOp op_alpha = nri::BlendOp::ADD;
  u8 write_mask = 0xF;
};

// Hashed and written by its bytes, without padding. A layout change raises kPipelineKeyVersion.
REX_PACKED_STRUCT(PipelineKey, {
  u64 vertex_shader_hash = 0;
  u64 pixel_shader_hash = 0;
  u64 declaration = 0;
  bool rectangle_list = false;
  bool primitive_restart = false;
  bool clip_planes = false;
  bool alpha_test = false;
  bool alpha_to_coverage = false;
  bool depth_clamp = false;
  bool depth_test = true;
  bool depth_write = true;
  bool stencil_test = false;
  bool stencil_two_sided = false;
  bool front_counter_clockwise = false;
  nri::CullMode cull_mode = nri::CullMode::NONE;
  nri::FillMode fill_mode = nri::FillMode::SOLID;
  nri::CompareOp depth_function = nri::CompareOp::LESS;
  nri::CompareOp stencil_function = nri::CompareOp::ALWAYS;
  nri::StencilOp stencil_fail = nri::StencilOp::KEEP;
  nri::StencilOp stencil_depth_fail = nri::StencilOp::KEEP;
  nri::StencilOp stencil_pass = nri::StencilOp::KEEP;
  nri::CompareOp back_stencil_function = nri::CompareOp::ALWAYS;
  nri::StencilOp back_stencil_fail = nri::StencilOp::KEEP;
  nri::StencilOp back_stencil_depth_fail = nri::StencilOp::KEEP;
  nri::StencilOp back_stencil_pass = nri::StencilOp::KEEP;
  u8 stencil_read_mask = 0xFF;
  u8 stencil_write_mask = 0xFF;
  u8 stencil_reference = 0;
  f32 depth_bias_slope = 0.0f;
  i32 depth_bias = 0;
  BlendKey blend[kernel::xd3d::kRenderTargetCount];
  nri::Topology topology = nri::Topology::TRIANGLE_LIST;
  u16 vertex_strides[kernel::xd3d::kStreamCount] = {};
  nri::Format color_formats[kernel::xd3d::kRenderTargetCount] = {};
  nri::Format depth_format = nri::Format::UNKNOWN;
  u8 sample_count = 1;
  u8 sample_mask = 0;  // 0 for every sample
});
static_assert(std::is_trivially_copyable_v<PipelineKey>);

inline bool operator==(const PipelineKey& a, const PipelineKey& b) {
  return std::memcmp(std::as_bytes(std::span(&a, 1)).data(), std::as_bytes(std::span(&b, 1)).data(),
                     sizeof(PipelineKey)) == 0;
}

// Returns the hash of the geometry shader of a draw, 0 for none.
u64 GetGeometryShaderHash(nri::Topology topology, bool rectangle_list, bool clip_planes);

struct PipelineDrawInfo {
  nri::Topology topology = nri::Topology::TRIANGLE_LIST;
  bool rectangle_list = false;
  bool primitive_restart = false;
  bool clip_planes = false;
  std::array<u32, kernel::xd3d::kStreamCount> strides{};
  std::array<nri::Format, kernel::xd3d::kRenderTargetCount> colors{};
  nri::Format depth = nri::Format::UNKNOWN;
  u8 sample_count = 1;
  u8 sample_mask = 0;
};

struct TitleLoad;
struct TextureManagerData;
struct BufferManagerData;
struct DrawManagerData;
struct ConstantBufferData;
struct FullscreenData;
struct ShaderManagerData;
struct PipelineData;
struct QueryManagerData;
struct PresentManagerData;
struct OverlayData;

struct DataDeleter {
  void operator()(TextureManagerData* data) const;
  void operator()(BufferManagerData* data) const;
  void operator()(DrawManagerData* data) const;
  void operator()(ConstantBufferData* data) const;
  void operator()(FullscreenData* data) const;
  void operator()(ShaderManagerData* data) const;
  void operator()(PipelineData* data) const;
  void operator()(QueryManagerData* data) const;
  void operator()(PresentManagerData* data) const;
  void operator()(OverlayData* data) const;
};
template <typename T>
using DataPtr = std::unique_ptr<T, DataDeleter>;

DataPtr<TextureManagerData> CreateTextureManagerData();
DataPtr<BufferManagerData> CreateBufferManagerData();
DataPtr<DrawManagerData> CreateDrawManagerData();
DataPtr<ConstantBufferData> CreateConstantBufferData();
DataPtr<FullscreenData> CreateFullscreenData();
DataPtr<ShaderManagerData> CreateShaderManagerData();
DataPtr<PipelineData> CreatePipelineData();
DataPtr<QueryManagerData> CreateQueryManagerData();
DataPtr<PresentManagerData> CreatePresentManagerData();
DataPtr<OverlayData> CreateOverlayData();

struct PassTarget {
  Attachment attachment;
  u32 width = 0;
  u32 height = 0;
  bool depth = false;
  NRIPtr<nri::Descriptor> view;
};

// No attachment for a level or layer that cannot be drawn to.
PassTarget GetPassTarget(HostDevice& host, HostTexture& texture, u32 level, u32 layer);
// No attachment for a texture that cannot be drawn to.
Attachment GetExistingAttachment(HostTexture& texture);

// Selects the view for the signs, the number format and the swizzle of a title format.
void SetViewFields(HostDevice& host, HostTexture& texture, u32 title_format,
                   std::atomic<u64>& texture_generation);
void SetLinearContent(HostTexture& texture, bool linear_content,
                      std::atomic<u64>& texture_generation);

// Keeps the byte order of the title.
inline std::array<u32, 6> CopyFetchWords(std::span<const be_u32, 6> fetch) {
  std::array<u32, 6> words{};
  std::memcpy(words.data(), fetch.data(), sizeof(words));
  return words;
}

// True when a header of the title at the address has the texture.
bool HasTitleAddress(const HostTexture& texture, u32 address);
// Returns the title format in the words of a header when the texture has the view of that format,
// none when ReadHeaderFormat has to select the view.
std::optional<u32> GetCurrentViewFormat(const HostTexture& texture,
                                        const xenos::TextureFetch& fetch);

/** True for a surface that holds linear values, which the title stores with the gamma curve. */
bool IsGammaSurface(const HostTexture& texture);
// True for a gamma surface and for a texture with a copy of one.
bool HasLinearValues(const HostTexture& texture);
// The host format of a title texture that no project replaced.
HostFormat GetDefaultHostFormat(const HostTexture& texture);
// True when a resolve of the surface to the texture stores the values of 2_10_10_10_FLOAT.
bool ClampsResolvedColor(const HostTexture& surface, const HostTexture& texture);
// True when red and blue are exchanged in the channels of the texture, after the title changed the
// component order of its header.
bool HasExchangedColors(const HostTexture& texture);

// What a copy changes in a color.
struct ColorConversion {
  bool swap_red_blue = false;
  bool clamp = false;  // to the values that 2_10_10_10_FLOAT stores
};

// The host samples in the area of each sample of the title, at the standard sample positions. Both
// counts are above 1.
u32 GetHostSamples(u32 title_count, u32 title_sample, u32 host_count);

// The functions below require the renderer mutex, unless stated otherwise.

class TimestampQueries {
 public:
  [[nodiscard]] bool Init(HostDevice& host, u32 query_count, const char* name);
  // Only when the GPU has completed every list that uses the queries, or the device is lost.
  void Shutdown();
  bool IsCreated() const { return mapped_ != nullptr; }
  f64 GetNsPerTick() const { return ns_per_tick_; }
  // Outside a render pass.
  void Reset(CommandList& list, u32 first, u32 count) const;
  void Write(CommandList& list, u32 query) const;
  // Outside a render pass, only for queries that were written.
  void Copy(CommandList& list, u32 first, u32 count) const;
  // After the list of Copy completed. False on a lost device.
  bool Read(u32 first, std::span<u64> ticks) const;

 private:
  HostDevice* host_ = nullptr;
  NRIPtr<nri::QueryPool> pool_;
  NRIPtr<nri::Buffer> readback_;
  const u8* mapped_ = nullptr;
  f64 ns_per_tick_ = 1.0;
};

class GPUFrameTimer {
 public:
  // Any thread, no lock.
  f64 GetMilliseconds();
  void BeginList(HostDevice& host, CommandList& list, u64 list_number);
  void EndList(CommandList& list, u64 list_number);
  // For a list that was not submitted.
  void Drop(u64 list_number);
  // After FrameRing::AdvanceFrame.
  void AdvanceFrame();
  void Reset();

 private:
  struct Frame {
    std::vector<u64> lists;
    bool incomplete = false;
  };

  TimestampQueries queries_;
  GPUTimestampRing ring_;
  std::array<Frame, kFrameCount> frames_;
  u32 frame_index_ = 0;
  bool unavailable_ = false;
  std::atomic<bool> requested_{false};
  std::atomic<f64> milliseconds_{0.0};
};

#ifdef REXGLUE_ENABLE_PROFILING
class ProfileTimestamps {
 public:
  using CommandList = rex::gpu::xd3d::CommandList*;

  bool Initialize(u32 query_count, HostDevice& host);
  void Shutdown() { queries_.Shutdown(); }
  static constexpr u32 GetValidBits() { return 64; }
  f64 GetNsPerTick() const { return queries_.GetNsPerTick(); }
  tracy::GpuContextType GetContextType() const;
  std::optional<u64> ReadClock() const;
  void Reset(CommandList list, u32 first, u32 count) const { queries_.Reset(*list, first, count); }
  void Write(CommandList list, u32 query) const { queries_.Write(*list, query); }
  void Resolve(CommandList list, u32 first, u32 count) const { queries_.Copy(*list, first, count); }
  bool Read(u32 first, std::span<u64> ticks) const { return queries_.Read(first, ticks); }

 private:
  HostDevice* host_ = nullptr;
  TimestampQueries queries_;
};
#endif

// A recursive mutex that counts the locks of its holder.
class RendererMutex : public NonCopyable {
 public:
  void lock() {
    if (IsHeldByCurrentThread()) {
      ++depth_;
      return;
    }
    u32 expected = kFree;
    if (!state_.compare_exchange_strong(expected, kHeld, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      while (state_.exchange(kHeldWithWaiters, std::memory_order_acquire) != kFree) {
        state_.wait(kHeldWithWaiters, std::memory_order_relaxed);
      }
    }
    SetHolder();
  }
  bool try_lock() {
    if (IsHeldByCurrentThread()) {
      ++depth_;
      return true;
    }
    u32 expected = kFree;
    if (!state_.compare_exchange_strong(expected, kHeld, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      return false;
    }
    SetHolder();
    return true;
  }
  void unlock() {
    if (--depth_ != 0) {
      return;
    }
    holder_.store(nullptr, std::memory_order_relaxed);
    // One woken thread can be suspended before it takes the mutex, so every waiting thread wakes.
    if (state_.exchange(kFree) == kHeldWithWaiters) {
      state_.notify_all();
    }
  }
  // Only for the thread that holds the mutex.
  u32 GetDepth() const { return depth_; }
  // Any thread.
  bool IsHeldByCurrentThread() const {
    return holder_.load(std::memory_order_relaxed) == &thread_tag;
  }

 private:
  static constexpr u32 kFree = 0;
  static constexpr u32 kHeld = 1;
  static constexpr u32 kHeldWithWaiters = 2;

  void SetHolder() {
    holder_.store(&thread_tag, std::memory_order_relaxed);
    depth_ = 1;
  }

  // Its address identifies the thread.
  static constinit inline thread_local char thread_tag = 0;

  std::atomic<u32> state_{kFree};
  u32 depth_ = 0;
  std::atomic<const char*> holder_{nullptr};
};

struct TextureEntry {
  u32 address = 0;                 // 0 for an unused entry
  HostTexture* texture = nullptr;  // null after the texture was removed
};

inline constexpr size_t kMinTextureEntries = 1024;
// Of the cleanups of the caches of title headers.
inline constexpr u64 kMaxIdleSubmits = 256;

struct RenderDevice::Impl {
  explicit Impl(RenderDevice& owner);

  RenderDevice& owner;
  HostDevice host;
  FrameRing frames;
  RendererMutex mutex;
  std::mutex heap_mutex;
  std::unordered_map<u32, u32> aligned_allocations;
  const GraphicsSettings* graphics = nullptr;
  const XD3DSettings* settings = nullptr;
  // Of the managers that the getters of the owner return, null while no title is attached. An
  // abandoned device keeps them for the thread that still runs.
  StateManager::Impl* state_manager = nullptr;
  TextureManager::Impl* texture_manager = nullptr;
  BufferManager::Impl* buffer_manager = nullptr;
  ShaderManager::Impl* shader_manager = nullptr;
  QueryManager::Impl* query_manager = nullptr;
  const kernel::GuestMemory* title_memory = nullptr;
  std::optional<kernel::MemoryView> attached_view;
  const kernel::MemoryView* title_view = nullptr;  // attached_view, null without a title
  std::atomic<bool> stopped{true};
  std::atomic<u32> references{0};
  bool abandoned = false;  // a stopped thread held the mutex, nothing is destroyed
  std::unique_ptr<kernel::GuestAllocator> heap;
  std::shared_mutex registry_mutex;  // for declarations, which PreparePipeline reads
  // Only AddTexture, RemoveTexture and ClearTextures change the textures and their entries.
  std::unordered_map<u32, std::unique_ptr<HostTexture>> textures;
  // A hash table with linear probing, at most half full. The size is a power of two.
  std::vector<TextureEntry> texture_entries = std::vector<TextureEntry>(kMinTextureEntries);
  size_t texture_entry_count = 0;  // with the entries of removed textures
  // Raised when an address gets or loses a texture and when HostTexture::fetch changes.
  u64 title_header_serial = 1;
  std::unordered_map<u32, std::unique_ptr<BufferResource>> buffers;
  std::unordered_map<u32, std::unique_ptr<ShaderResource>> shaders;
  std::unordered_map<u32, std::unique_ptr<VertexDeclarationResource>> declarations;
  // Declarations in memory of the title that the renderer did not create, by address.
  std::unordered_map<u32, std::unique_ptr<VertexDeclarationResource>> title_declarations;
  std::mutex destroy_mutex;
  std::vector<u32> destroy_queue;
  std::atomic<u64> texture_generation{1};
  std::atomic<u32> fence_count{0};
  struct OpenEvent {
    std::string name;
    u32 zone = 0;
  };
  std::vector<OpenEvent> open_events;
  u64 open_list_number = 0;
  GPUFrameTimer frame_timer;
  std::chrono::nanoseconds pipeline_wait{};  // since the last swap
  u32 pipeline_waits = 0;
  u64 frame_count = 0;
  mutable std::mutex statistics_mutex;  // a leaf lock
  std::optional<FrameStatistics> statistics;
#ifdef REXGLUE_ENABLE_PROFILING
  GPUProfileZones<ProfileTimestamps> profile_zones;
  // The last list of each frame slot.
  std::array<u64, kFrameCount> frame_last_lists{};
  u32 frame_index = 0;
#endif

  HostTexture* FindTexture(u32 address) const;
  // Destroys the texture that the address had.
  void AddTexture(u32 address, std::unique_ptr<HostTexture> texture);
  // Null for an address without a texture.
  std::unique_ptr<HostTexture> RemoveTexture(u32 address);
  void ClearTextures();
  BufferResource* FindBuffer(u32 address) const;
  ShaderResource* FindShader(u32 address) const;
  VertexDeclarationResource* FindDeclaration(u32 address) const;
  u32 AllocateGuestMemory(u32 size, u32 alignment);  // 0 when the heap is full
  // The size of the last allocation that found no room, 0 for none.
  u32 full_heap_request = 0;
  // Runs `allocate`, and runs it again after it destroyed the released resources when the heap had
  // no room. Only at the start of a public function, with the renderer mutex.
  template <typename Function>
  void AllocateOrReclaim(const Function& allocate) {
    full_heap_request = 0;
    allocate();
    // A caller that holds the mutex can hold a released resource.
    if (full_heap_request != 0 && mutex.GetDepth() == 1 && IsRunning()) {
      DestroyReleasedResources();
      full_heap_request = 0;
      allocate();
    }
    if (full_heap_request != 0) {
      ReportFullHeap();
    }
  }
  void DestroyReleasedResources();
  void ReportFullHeap() const;
  void FreeGuestMemory(u32 address);
  u32 CreateResourceHeader(u32 size, u32 type);
  void ResetResourceHeader(u32 address, u32 size, u32 type) const;
  // Releases the reference of the device on an automatic surface and clears its address.
  void ReleaseAutomaticSurface(u32& automatic);
  void QueueDestroy(u32 address);   // any thread
  void CancelDestroy(u32 address);  // any thread
  void DrainDestroyQueue();
  bool IsRunning() const { return !stopped.load(std::memory_order_acquire) && !host.IsLost(); }
  bool IsAttached() const { return !stopped.load(std::memory_order_acquire); }
  CommandList* GetCommandList() {
    CommandList* const list = frames.GetOpenList();
    if (list != nullptr && frames.GetListNumber() == open_list_number && !host.IsLost()) {
      return list;
    }
    return BeginCommandList();
  }
  // Also does the work of the first call for a list.
  CommandList* BeginCommandList();
  u64 SubmitList();
  void AdvanceFrame();
  void UpdateStatistics();
  void ResetStatistics();
};

// A texture that GetHostTexture returns again for the same header while both serials are equal.
struct RepeatedTexture {
  u32 address = 0;
  const kernel::xd3d::TextureHeader* header = nullptr;
  std::array<u32, 6> fetch{};  // of the header, in the byte order of the title
  HostTexture* texture = nullptr;
  u64 texture_generation = 0;
  u64 title_header_serial = 0;
};

struct TextureManager::Impl {
  explicit Impl(TextureManager& owner);
  TextureManager& owner;
  DataPtr<TextureManagerData> textures;
  HostTexture* CreateTexture(std::string_view name, const HostTextureInfo& info,
                             nri::Format format) const;
  void Destroy(HostTexture& texture);
  void ReleaseSurface(HostTexture& surface) const;
  bool IsReleased(const HostTexture& surface) const;
  // The last written of the released surfaces that can become the wanted one, null for none.
  HostTexture* FindReleasedSurface(const HostTexture& wanted) const;
  // The color surface with the picture that the target starts with, null when the target has the
  // newest one. With a base of the title, it is a surface at the base, else a released surface.
  HostTexture* FindContentSource(const HostTexture& target) const;
  // Lets a render target that the title sets start with a later picture at its EDRAM base. Only
  // for surfaces with a header of the title, which it makes to share the base.
  void ShareTitleContent(u32 address) const;
  void CancelSurfaceDestroy(u32 address) const;
  void CopyPendingResolvesFrom(HostTexture& source);
  // The caller removed the surface from the registry and from the pool.
  void DestroyReleasedSurface(HostTexture& surface);
  void Unlock(HostTexture& texture, u32 base_address, u32 mips);
  // Uploads all levels from the memory that LockRect returned, when there is one. Creates the
  // linear copy before that for a texture whose title format requires one.
  void UploadLockedTexels(HostTexture& texture);
  // After the title wrote texels through a header that does not have their texture yet. Reads the
  // memory again for each texture of these texels with a resolve, a draw or a host write.
  void ReloadSharedTextures(u32 address);
  // Gives a texture the size and the format of the title, and cancels its pending resolve.
  void PrepareForCPUWrite(HostTexture& texture);
  // Returns the source of a pending resolve that a draw can sample in place of the texture, else
  // the texture after the copy. Without `title_format`, the draw reads the format of the texture.
  HostTexture* GetSampleSource(HostTexture& texture,
                               std::optional<u32> title_format = std::nullopt);
  // `linear` selects the values after the gamma curve of a texture with the gamma sign mode. The
  // signs, the number format and the swizzle are those of `title_format`, or without it those of
  // the texture. `sampled` receives the prepared texture.
  u32 GetTextureSlot(HostTexture& texture, TextureDimension dimension, bool linear = false,
                     std::optional<u32> title_format = std::nullopt,
                     HostTexture** sampled = nullptr);
  // Returns the slot of a view with the stored channels of a color texture, without the swizzle and
  // the signs of its title format.
  u32 GetStoredSlot(HostTexture& texture) const;
  // As GetTextureSlot, for the project. A color surface has its stored channels, as in a resolve.
  u32 GetPassTextureSlot(HostTexture& texture, TextureDimension dimension,
                         HostTexture** sampled = nullptr);
  u32 GetSamplerSlot(const SamplerState& sampler) const;
  // The source is the render target of the resolve that decides the scale, null for a draw.
  Attachment GetAttachment(HostTexture& texture, const HostTexture* source = nullptr);
  // False when the resolve of the whole source does not cover the whole destination.
  bool FollowSourceScale(HostTexture& destination, const HostTexture& source) const;
  void RecreateWithContents(HostTexture& texture, f32 scale_x, f32 scale_y, HostFormat format,
                            u32 sample_count, bool swap_red_blue = false) const;
  void RecreateSurfaces();
  void DestroyIdleSurfaces();
  // Destroys textures of the title that no call used for a while, when their headers are gone or,
  // above a count, when they have no host content. Bound textures and targets stay.
  void DestroyIdleTextures();
  void PrepareForSampling(HostTexture& texture);
  // With replaces_content, the caller overwrites every pixel of the target.
  void PrepareForRendering(HostTexture& target, bool replaces_content = false);
  // Copies the picture that a surface starts with. False when nothing is copied.
  bool CopyStartContent(HostTexture& target) const;
  // Before the first resolve, draw or host write after a load of the title memory.
  void HashTitleMemory(HostTexture& texture) const;
  // With by_upload, the write went to the linear copy too.
  void SetLastWritten(HostTexture& target, bool by_upload = false) const;
  // Creates the linear copy of a texture and the views of it, without texels. False when the host
  // cannot create it.
  bool CreateLinearCopy(HostTexture& texture) const;
  // Creates the linear copy of a texture whose title format requires one and that has none from a
  // load or an unlock, and reads the texels of the title again for it. The first slice of a volume,
  // which has the title address of the volume, gets none.
  void EnsureLinearCopy(HostTexture& texture, u32 title_format, u32 title_address, bool is_slice);
  // Returns the title format in the header of a texture, whose sign modes, number format and
  // swizzle the texture takes. None for a format with other texels.
  std::optional<u32> ReadHeaderFormat(HostTexture& texture,
                                      const kernel::xd3d::TextureHeader& header);
  // Of the slot that SetTexture sets, null outside that call.
  const RepeatedTexture* repeated_texture = nullptr;
  bool returned_repeated_texture = false;  // by GetHostTexture
  bool HasEqualSerials(const RepeatedTexture& last) const;
  // The words are those of the header, in host byte order. Without a texture when the next
  // GetHostTexture for the address can change a view.
  RepeatedTexture MakeRepeatedTexture(HostTexture& texture, u32 address,
                                      const kernel::xd3d::TextureHeader& header,
                                      const std::array<u32, 6>& words) const;
  // Applies a changed header that has the same texels. False when the texture must be loaded again.
  bool ChangeTitleHeader(HostTexture& header, const xenos::TextureFetch& fetch);
  // Returns the texture of a title header that has none. The outermost lock is released while the
  // texels are read. A call for a header that another thread loads waits for that load. Null after
  // CancelLoad.
  HostTexture* LoadTexture(u32 address, std::unique_lock<RendererMutex>& lock);
  // Creates a surface with the header at `title_surface`, or with a new header when it is 0.
  HostTexture* CreateSurface(u32 title_surface, u32 width, u32 height, u32 format, u32 multisample,
                             std::optional<u32> edram_base, i32 exponent_bias);
  HostTexture* CreateTitleSurface(u32 address);
  // Gives a surface of the renderer a new size, format and sample count with the same header. A
  // width, height or format of 0 stays as it is. Takes the renderer mutex.
  void ResetSurface(u32 address, u32 width, u32 height, u32 format, u32 multisample);
  // Null for a header whose texture has to be created with the mutex.
  std::shared_ptr<TitleLoad> StartLoad(u32 address, const xenos::TextureFetch& fetch) const;
  // Creates the texture of a ready load, unless another thread did or the header has one.
  void FinishLoad(const std::shared_ptr<TitleLoad>& load);
  // Returns after the load of a header stopped to read the memory of the title.
  void CancelLoad(u32 address) const;
  // Makes the loads of these texels read the memory again.
  void MarkLoadsOutdated(const std::array<u32, 6>& layout) const;
  // After FrameRing::DisableLists, any thread, no lock. No load reads the memory of the title after
  // this.
  void WaitForLoadReads() const;
  // True while a thread is in LoadTexture without the mutex.
  bool HasLoadingThreads() const;
  // Creates the texture of a title header, or shares one with the same texels. `load` has the
  // texels, without it they are read here.
  HostTexture* CreateTitleTexture(u32 address, const xenos::TextureFetch& fetch,
                                  TitleLoad* load = nullptr);
  // The texture of the title headers with the same texels, null for none.
  HostTexture* FindSharedTexture(const std::array<u32, 6>& layout, u32 title_format) const;
  // True for a texture with host content whose title memory a live header reads and has not
  // changed. Such a texture is not loaded again.
  bool KeepsHostContent(const HostTexture& texture) const;
  // Gives a new header the texture of a live header with the same texels. Null for none.
  HostTexture* ShareTitleTexture(u32 address, const xenos::TextureFetch& fetch,
                                 const std::array<u32, 6>& layout, u32 title_format);
  // Removes a header whose texture has other headers. False when the texture has to be destroyed.
  bool RemoveSharingHeader(HostTexture& header) const;
  // Reads all levels that the headers of the texture use.
  void LoadTitleMemory(HostTexture& texture);
  // Reads the levels from `first` to the one before `end`. False without a command list. `complete`
  // gets whether every one of these levels was uploaded.
  bool LoadTitleLevels(HostTexture& texture, u32 first, u32 end, bool* complete = nullptr) const;
  // Gives a texture of a title header the component order and the usage for a copy of the source.
  // `covered` is true when the source covers level 0. True when the copy has to exchange red and
  // blue for the order in title_format.
  bool PrepareResolveDestination(HostTexture& texture, const HostTexture& source, bool covered);
  // Creates the host texture of a title header again as a render target, with its content.
  void MakeRenderTarget(HostTexture& texture, bool bgra);
  void CopyPendingResolve(HostTexture& destination);
  void QueueResolve(HostTexture& destination, u32 flags, u32 level, u32 layer, bool swap_red_blue);
  // Calls TextureManager::CopyResolve for a resolve.
  void CopyResolve(const ResolveCopy& copy, bool swap_red_blue) const;
  void CopyPixels(const ResolveCopy& copy, const ColorConversion& conversion) const;
  // Copies to a slice of a volume through a 2D texture, for a source that needs a copy pass.
  void CopyPixelsToVolume(const ResolveCopy& copy, const ColorConversion& conversion) const;
  // Clears every level of a volume that has no content.
  void ClearUndefinedVolume(HostTexture& volume) const;
};

struct BufferManager::Impl {
  explicit Impl(BufferManager& owner);
  BufferManager& owner;
  DataPtr<BufferManagerData> buffers;
  struct Binding {
    BufferRef buffer;
    u32 size = 0;
    u32 vertex_buffer_slot = 0;
    u64 address = 0;
  };
  // False for a rewritten buffer with changed data, which requires GetReadVertexBinding.
  bool GetVertexBinding(u32 header, u32 offset, Binding& binding) const;
  // Uploads the changed data of a rewritten buffer. `read` has the bytes of the buffer that the
  // draw reads, none when they are not known.
  void GetReadVertexBinding(u32 header, u32 offset, std::optional<DataRange> read,
                            Binding& binding) const;
  // Without a buffer for a rewritten buffer with changed data, of which the draw uploads its
  // indices itself. A count of UINT32_MAX gets the buffer in any case.
  void GetIndexBinding(u32 header, u32 index_count, BufferEncoding& encoding,
                       Binding& binding) const;
  // Returns at least size bytes, which can end past the size in the header, or an empty span.
  std::span<const std::byte> GetIndexMemory(u32 header, u64 size) const;
  // Uploads a buffer again. Returns true when the renderer created the buffer. The unlock function
  // of the title does not run then.
  bool UploadRendererBuffer(u32 buffer) const;
  // After the host buffer of a header was destroyed or replaced.
  void ResetRecentRanges() const;
  // Frees the host memory of a buffer.
  void DestroyHostData(BufferResource& buffer) const;
  // Each swap. Destroys the buffers of title headers that are gone, a while after their last use.
  void DestroyIdleBuffers() const;
  // At the start of a list. Moves data that the title did not change for a while to video memory.
  void CopyStaticData(CommandList& list) const;
  // Loads the table entry that a draw with the buffer reads into the cache.
  void PrefetchBuffer(u32 header) const;
};

bool HasEqualBytes(std::span<const std::byte> first, std::span<const std::byte> second);

// True when a pass can render to the texture without a copy or a clear before it.
inline bool IsReadyForRendering(const HostTexture& target) {
  return target.attachment != nullptr &&
         (target.scale_decided || target.surface || target.from_title_header) &&
         target.resolve_source == nullptr && target.resolve_destinations.empty() &&
         !target.takes_content && target.content_source == nullptr && !target.content_undefined;
}

struct RenderTargets {
  std::array<HostTexture*, kernel::xd3d::kRenderTargetCount> colors{};
  u32 color_count = 0;  // up to the last present color target
  HostTexture* first_color = nullptr;
  HostTexture* depth = nullptr;
  HostTexture* bound_depth = nullptr;  // also a depth target that the color target excludes
  std::array<u32, kernel::xd3d::kRenderTargetCount> color_addresses{};
  u32 depth_address = 0;
  u64 texture_generation = 0;

  bool operator==(const RenderTargets&) const = default;
  // Returns color target 0, else the depth target, else the first other color target.
  HostTexture* GetMainTarget() const {
    return first_color != nullptr && (first_color == colors[0] || depth == nullptr) ? first_color
                                                                                    : depth;
  }
};

// The texture, format and mip limits of a slot, which a draw compares as words.
struct TextureSlotBinding {
  static constexpr u16 kProjectTexture = 1;
  static constexpr u16 kTitleFormat = 2;
  static constexpr u16 kMinMipLevel = 4;
  static constexpr u16 kMaxMipLevel = 8;
  const HostTexture* texture = nullptr;
  u32 format = 0;
  u16 flags = 0;
  u8 min_mip_level = 0;
  u8 max_mip_level = 0;
};
static_assert(std::has_unique_object_representations_v<TextureSlotBinding>);

struct StateManager::Impl {
  explicit Impl(StateManager& owner);
  StateManager& owner;
  // Returns RenderTargets::GetMainTarget of the bound targets.
  HostTexture* FindMainTarget() const;
  std::array<u32, kernel::xd3d::kRenderTargetCount> targets{};
  u32 depth = 0;
  u32 auto_back_buffer = 0;
  u32 auto_depth = 0;
  u32 vertex_shader = 0;
  u32 pixel_shader = 0;
  u32 vertex_declaration = 0;
  // Set by SetVertexDeclaration. A draw with a declaration of the title reads it again.
  bool declaration_unread = false;
  u32 indices = 0;
  std::array<u32, kernel::xd3d::kTextureCount> textures{};
  std::array<HostTexture*, kernel::xd3d::kTextureCount> title_textures{};
  std::array<HostTexture*, kernel::xd3d::kTextureCount> project_textures{};
  // The title format of each project texture when the project set it.
  std::array<u32, kernel::xd3d::kTextureCount> project_formats{};
  // The title format in the header that the title set last, for a texture that has a header.
  std::array<std::optional<u32>, kernel::xd3d::kTextureCount> title_formats{};
  // Of the last SetTexture of each slot, without a texture when the next call can change a view.
  std::array<RepeatedTexture, kernel::xd3d::kTextureCount> repeated_textures{};
  struct Stream {
    u32 buffer = 0;
    u32 offset = 0;
    u32 stride = 0;
  };
  // The values that GetStreamSource returns.
  std::array<Stream, kernel::xd3d::kStreamCount> stream_sources{};
  // The values that a draw uses. A null buffer leaves the last buffer of the stream here.
  std::array<Stream, kernel::xd3d::kStreamCount> streams{};
  kernel::xd3d::Viewport viewport{};
  kernel::xd3d::Rect scissor{};
  std::array<std::array<f32, 4>, kernel::xd3d::kClipPlaneCount> clip_planes{};
  std::array<std::optional<u32>, static_cast<size_t>(kernel::xd3d::RenderStateType::kCount)>
      render_states{};
  bool targets_dirty = true;
  bool viewport_dirty = true;
  bool streams_dirty = true;
  bool scissor_enable = false;
  u64 draw_input_serial = 0;
  // Raises the serial after a change. The only way to write the shaders, the viewport, the scissor
  // rectangle, the clip planes and the render states.
  template <typename T>
  void SetDrawInput(T& member, const std::type_identity_t<T>& value) {
    bool equal = false;
    if constexpr (std::equality_comparable<T>) {
      equal = member == value;
    } else {
      equal =
          HasEqualBytes(std::as_bytes(std::span(&member, 1)), std::as_bytes(std::span(&value, 1)));
    }
    if (!equal) {
      member = value;
      ++draw_input_serial;
    }
  }
  // An override of GetHostTexture can return another texture for an address that is set again.
  void SetTargetAddress(u32& target, u32 surface) {
    target = surface;
    targets_dirty = true;
    ++draw_input_serial;
  }
  // The viewport of the last GetDrawState.
  DrawCallState::HostViewport host_viewport{};
  bool apply_transform = false;
  u64 viewport_list_number = 0;
  std::array<std::optional<u32>, kernel::xd3d::kTextureCount> min_mip_levels{};
  std::array<std::optional<u32>, kernel::xd3d::kTextureCount> max_mip_levels{};
  HostTexture* GetTexture(u32 slot) const {
    return project_textures[slot] != nullptr ? project_textures[slot] : title_textures[slot];
  }
  std::optional<u32> GetTextureFormat(u32 slot) const {
    return project_textures[slot] != nullptr ? project_formats[slot] : title_formats[slot];
  }
  std::array<TextureSlotBinding, kernel::xd3d::kTextureCount> slot_bindings{};
  u64 slot_binding_serial = 0;  // raised by UpdateSlotBinding
  // Call after each change of the texture, the format or the mip limits of a slot.
  void UpdateSlotBinding(u32 slot);
  RenderTargets FindTargets() const;
  // False after the title bound another target or a texture was created or destroyed.
  bool IsCurrent(const RenderTargets& found) const;
  DrawCallState GetDrawState(const RenderTargets& found, xenos::PrimitiveType primitive,
                             const kernel::xd3d::DeviceRegisters* registers);
  void SetDefaultViewport();
  /** The viewport within the enabled scissor rectangle, null when it covers the target. */
  std::optional<kernel::xd3d::Rect> GetClearBounds() const;
  // keep_bindings keeps the addresses the title bound, for a texture that can be created again.
  void UnbindTexture(HostTexture& texture, bool keep_bindings = false);
  void UnbindBuffer(u32 address);
  // False also for a stream whose last buffer changed after the title set a null buffer.
  bool HasStreamData(u32 stream) const;
};

struct DrawArguments;

// False for a primitive type that is drawn as a list of converted indices.
bool GetDirectTopology(xenos::PrimitiveType type, nri::Topology& topology);
nri::Topology GetListTopology(xenos::PrimitiveType type);
i32 ScaleCoordinate(i32 value, f32 scale, u32 limit);

struct DrawManager::Impl {
  explicit Impl(DrawManager& owner);
  DrawManager& owner;
  DataPtr<DrawManagerData> draws;
  DataPtr<ConstantBufferData> constants;
  DataPtr<FullscreenData> fullscreen;
  bool query_slot_open = false;  // QueryManager::Impl::HasOpenSlot, for the check of each draw
  // Returns the bound targets with a texture in each empty slot in front of a color target.
  RenderTargets FindDrawTargets(const StateManager::Impl& states) const;
  // Finds the targets and the state of a draw again when a value they derive from changed.
  void UpdateDerivedDraw(StateManager::Impl& states, xenos::PrimitiveType primitive,
                         const kernel::xd3d::DeviceRegisters& registers) const;
  bool BindTargets(TextureManager::Impl& textures, CommandList& list,
                   const RenderTargets& targets) const;
  void MarkAllDirty();
  // The next draw prepares its textures again.
  void ResetPreparedTextures() const;
  // The next draw fills the shared constants again.
  void RaiseSharedConstantsSerial() const;
  bool Draw(const DrawArguments& call);
  // Draws from the memory of BeginVertices. A draw inside this one gets other memory.
  void DrawStreamedVertices(const DrawArguments& call);
  bool RecordDraw(DrawCall::Impl& draw, const DrawCallState& state);
  // Records the draw a second time in a slot of a query batch, to count the samples that fail. A
  // draw that writes to a target is not recorded again.
  void CountCoveredSamples(DrawCall::Impl& draw, const DrawCallState& state);
  // Returns false when a vertex buffer view would start before its buffer.
  bool FillVertexInput(const DrawCall::Impl& draw, const DrawCallState& state,
                       const StateManager::Impl& states, const BufferManager::Impl& buffers);
  // Gets the vertices of one stream.
  void BindStream(const DrawCall::Impl& draw, const DrawCallState& state,
                  const StateManager::Impl& states, const BufferManager::Impl& buffers, u32 slot);
  // Returns the bytes of a stream that the draw reads, none when they are not known.
  std::optional<DataRange> FindReadVertices(const DrawCall::Impl& draw, const DrawCallState& state,
                                            const BufferManager::Impl& buffers, u32 slot,
                                            u32 offset, u32 stride) const;
  // Records the draw with the bound state and the filled vertex input.
  bool RecordVertices(CommandList& list, const DrawCall::Impl& draw, const DrawCallState& state,
                      const RenderTargets& targets, TextureManager::Impl& textures,
                      const BufferManager::Impl& buffers, bool offset_bindings);
  /**
   * Clears the bound targets that the flags select, the whole of them with no area. With clip, only
   * inside the viewport and the enabled scissor rectangle.
   */
  void ClearTargets(std::span<const kernel::xd3d::Rect> areas, u32 flags,
                    const nri::Color32f& color, f64 z, u32 stencil, bool clip) const;
  void SetFloatConstants(u32 mask_index, u32 first, std::span<const f32> values) const;
  struct VertexInput {
    std::array<BufferManager::Impl::Binding, kernel::xd3d::kStreamCount> streams{};
    std::array<u32, kernel::xd3d::kStreamCount> strides{};
    u32 stream_mask = 0;  // the streams that can have a value above
    const VertexDeclarationResource* declaration = nullptr;
    i32 vertex_index_offset = 0;
  };
  VertexInput input;
  bool constants_dirty = true;
  // kUnchanged is the return for equal inputs, which calls no code of the project.
  enum class ConstantsUpdate : u8 { kFailed, kUnchanged, kUpdated };
  // The selected shaders are those in the state that the title did not bind, 0 for none. An equal
  // state_serial means an equal state, declaration, scale, transform and register values.
  ConstantsUpdate UpdateSharedConstants(const StateManager::Impl& states,
                                        TextureManager::Impl& textures,
                                        ShaderManager::Impl& shaders, const DrawCallState& state,
                                        const kernel::xd3d::DeviceConstants* guest,
                                        const kernel::xd3d::DeviceRegisters* registers, f32 scale_x,
                                        f32 scale_y, bool apply_transform,
                                        const std::array<u64, 2>& selected_shaders,
                                        u64 state_serial);
  bool BindConstants(CommandList& list, const kernel::xd3d::DeviceConstants* guest);
  bool RunFullscreenPass(CommandList& list, const FullscreenPass& pass) const;
  // With pixels_are_samples, the pixels of the source are the samples of the destination.
  bool RunCopyPass(CommandList& list, const ResolveCopy& copy,
                   const ColorConversion& conversion = {}, bool pixels_are_samples = false) const;
};

struct ShaderManager::Impl {
  explicit Impl(ShaderManager& owner);
  ShaderManager& owner;
  DataPtr<ShaderManagerData> shaders;
  DataPtr<PipelineData> pipelines;
  std::atomic<u64> pipeline_generation{0};  // raised when a built pipeline is replaced
  // The total in the high half and the built count in the low half, one load reads both.
  std::atomic<u64> pipeline_progress{0};
  const xenos::ShaderLayout& GetLayout() const;
  // Any thread. Empty for an unknown hash.
  std::span<const u8> GetBytecode(u64 hash, bool alpha_test) const;
  // False for a shader of the project and for one that the project replaced.
  bool IsCachedShader(u64 hash) const;
  u32 CreateShader(xenos::ShaderType type, u32 function) const;  // 0 when the container is not read
  void RegisterShader(xenos::ShaderType type, u32 shader, u32 physical_address) const;
  // Writes the bool and loop literals of a shader to the constants of the title.
  void ApplyLiterals(u32 shader) const;
  // Empty for a shader that the title did not create.
  std::span<const ShaderResource::Literal> FindLiterals(u64 hash) const;
  // Nothing, with a logged error, for bytes that are no shader container.
  std::optional<u64> FindHash(xenos::ShaderType type, u32 address, std::span<const u8> bytes) const;
  std::shared_ptr<const VertexDeclarationResource> GetDeclaration(u64 hash) const;
  // Reads up to the end element or the end of the span. Returns the hash of the declaration.
  u64 AddElementDeclaration(std::span<const kernel::xd3d::VertexElement> elements) const;
  // Reads a declaration that the title built or loaded without CreateVertexDeclaration. Returns
  // nothing when the memory holds none.
  const VertexDeclarationResource* ReadTitleDeclaration(u32 address) const;
  void AddDeclaration(u64 hash, const std::array<u32, kVertexInputCount>& types,
                      const std::array<VertexInputLocation, kVertexInputCount>& sources) const;
  // Any thread. False when no plane clips the draw.
  bool UsesClipPlanes(const DrawCallState& state, xenos::PrimitiveType primitive,
                      nri::Topology topology) const;
  static PipelineKey MakePipelineKey(const DrawCallState& state,
                                     const VertexDeclarationResource& declaration,
                                     const PipelineDrawInfo& draw_info);
  [[nodiscard]] Result<void> StartPipelineThreads();
  const nri::Pipeline* GetPipeline(const PipelineKey& key);
  void RebuildPipelines(u64 shader);
  void SavePipelines() const;
  void StopPipelineThreads();
};

struct QueryManager::Impl {
  explicit Impl(QueryManager& owner);
  QueryManager& owner;
  DataPtr<QueryManagerData> queries;
  std::mutex release_mutex;  // held across a release, locked before the renderer mutex
  void ResumeQueries(CommandList& list) const;
  void SuspendQueries(CommandList& list) const;
  void OnListClosing(CommandList& list) const;
  void OnSubmitted(u64 value) const;
  bool HasRunningQueries() const;
  // True while the draws belong to a slot of a query batch, which also counts the samples that
  // fail.
  bool HasOpenSlot() const;
  // Counts the next draw as all samples of the last one, instead of as passed samples.
  void BeginCoveredDraw(CommandList& list) const;
  void EndCoveredDraw(CommandList& list) const;
  void CloseSlot() const;
};

struct OverlayTarget {
  CommandList* list = nullptr;
  FrameRing* frames = nullptr;
  nri::Format format = nri::Format::UNKNOWN;
  u32 width = 0;
  u32 height = 0;
};

struct PresentManager::Impl {
  explicit Impl(PresentManager& owner);
  PresentManager& owner;
  DataPtr<PresentManagerData> present;
  DataPtr<OverlayData> overlay;

  // Under the renderer mutex.
  bool frame_size_computed = false;
  PixelSize used_window;     // the size that ComputeRenderSize and ComputePresentAspectRatio get
  PixelSize pending_window;  // a window size that is not used yet
  std::chrono::steady_clock::time_point pending_since;
  PixelSize swapped;  // the first swapped texture, for a title without a back buffer size
  std::string reported_render_size;  // the last value of a setting that was logged as invalid
  std::string reported_present_aspect_ratio;

  std::atomic<bool> surfaces_requested{false};
  mutable std::mutex frame_size_mutex;  // a leaf lock, for the two sizes and the aspect ratio
  PixelSize title_size;
  PixelSize render_size;
  std::optional<f32> aspect_ratio;

  std::atomic<u64> vblank_ticks{0};  // the guest ticks of the last vertical blank
  // Returns the part of the picture that the display scanned since the last blank, 1 to 100.
  u32 GetScannedPercent() const;
  // Returns the vertical blanks between two swaps, 0 for no wait.
  u32 GetSwapInterval() const;
  // Returns the target, and for a target that passed the current vertical blank or the next one.
  // Requires the renderer mutex.
  u32 ComputeSwapVBlank(u32 target, bool immediate) const;

  // Both require the renderer mutex.
  void UpdateFrameSize(bool at_swap, std::optional<f32> aspect = std::nullopt);
  // Computes the frame size when nothing computed it yet.
  void EnsureFrameSize();
  void ResetFrameSize();

  [[nodiscard]] Result<void> SetSurface(const NativeWindow& window);
  void ResizeSurface(u32 width, u32 height) const;
  FrameStatus WaitForFrame(u32 timeout_ms) const;
  bool BeginPresent() const;
  void RenderOverlays(ImDrawData& data);
  void RecordOverlay(const OverlayTarget& target,
                     ImDrawData& data);  // overlay.cpp, the present mutex is held
  void EndPresent() const;
  void Shutdown() const;
};

}  // namespace rex::gpu::xd3d
