/**
 * @file        gpu/xd3d/host_device.h
 * @brief       The NRI device, its pipeline layout and its descriptor heaps
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include <rex/gpu/xd3d.h>
#include <rex/platform.h>
#include <rex/platform/dynlib.h>
#include <rex/platform/native_window.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "gpu/xd3d/nri.h"
#include "gpu/xenos/host/library_name.h"

namespace rex::gpu::xd3d {

class CommandList;

enum class HostAPI : u8 { kD3D12, kVulkan, kMetal };

inline constexpr u32 kTextureSlots = 65536;
inline constexpr u32 kSamplerSlots = 1024;
inline constexpr u32 kVertexBufferSlots = 65536;
inline constexpr u32 kNull2DSlot = 0;
inline constexpr u32 kNull3DSlot = 1;
inline constexpr u32 kNullCubeSlot = 2;
inline constexpr u32 kNullArraySlot = 3;
inline constexpr u32 kNullTextureSlots = 4;
inline constexpr u32 kLinearSamplerSlot = 0;
inline constexpr u32 kPointSamplerSlot = 1;
inline constexpr u32 kFixedSamplerCount = 2;
inline constexpr u32 kHostConstantBytes = 96;

enum ConstantRoot : u8 {
  kVertexConstantsRoot,
  kPixelConstantsRoot,
  kSharedConstantsRoot,
  kConstantRootCount
};

inline constexpr u32 kTextureSetCount = 3;
inline constexpr u32 kSamplerSetIndex = 3;
inline constexpr u32 kArrayTextureSetIndex = 4;
inline constexpr u32 kVertexBufferSetIndex = 5;
inline constexpr u32 kVertexBufferSpace = 9;
inline constexpr u32 kRootSpaceD3D12 = 10;
inline constexpr u32 kRootSpaceVulkan = 4;
inline constexpr u32 kArrayTextureRangeVulkan = 1;
inline constexpr u32 kHostConstantsRegisterD3D12 = 3;
inline constexpr u32 kHostConstantsOffsetVulkan = 24;
inline constexpr u32 kTextureSetCountMetal = 4;
inline constexpr u32 kSamplerSetIndexMetal = 4;

/** The bytecode of a shader for a host API. */
inline std::span<const u8> SelectBytecode(const ShaderBytecode& shader, HostAPI api) {
  switch (api) {
    case HostAPI::kD3D12:
      return shader.d3d12;
    case HostAPI::kMetal:
      return shader.metal;
    default:
      return shader.vulkan;
  }
}

/** The name of the function of a shader for a host API. */
inline const char* SelectEntry(const ShaderBytecode& shader, HostAPI api) {
  return api == HostAPI::kMetal ? shader.metal_entry : "main";
}

/** The Metal library of the shaders of the renderer, empty in a build without Metal. */
std::span<const u8> GetMetalShaderLibrary();

class HostDevice : public NonCopyable {
 public:
  HostDevice() = default;
  ~HostDevice();

  [[nodiscard]] Result<void> Create(HostAPI api, i32 adapter, bool validation,
                                    const NativeWindow* window);
  void Destroy();
  bool IsCreated() const { return device_ != nullptr; }

  HostAPI GetAPI() const { return api_; }
  bool IsVulkan() const { return api_ == HostAPI::kVulkan; }
  bool IsD3D12() const { return api_ == HostAPI::kD3D12; }
  bool IsMetal() const { return api_ == HostAPI::kMetal; }
  /** True when a shader gets its constants and vertex buffers as addresses in the root constants.
   */
  bool PassesAddresses() const { return api_ != HostAPI::kD3D12; }
  u32 GetSamplerSlotCount() const { return sampler_slot_count_; }
  bool HasGeometryShader() const { return geometry_shader_; }
  u32 GetSupportedSampleCounts() const { return supported_sample_counts_; }
  u32 GetMaxTextureSize() const { return max_texture_size_; }
  bool HasComparisonSampler() const { return comparison_sampler_; }
  u32 GetMaxAnisotropy() const { return max_anisotropy_; }
  // True when an anisotropic sampler can have a point mip filter.
  bool HasAnisotropicPointMip() const { return anisotropic_point_mip_; }
  /** The least size of a buffer that shares a heap, 0 when buffers of all sizes share heaps. */
  u32 GetSharedBufferSize() const { return shared_buffer_size_; }
  nri::Device& Get() const { return *device_; }
  nri::Queue& GetQueue() const { return *queue_; }
  const nri::PipelineLayout& GetPipelineLayout() const { return *layout_; }
  const nri::DescriptorPool& GetDescriptorPool() const { return *pool_; }

  // Any thread. Null on failure.
  NRIPtr<nri::Buffer> CreateBuffer(const nri::BufferDesc& desc, nri::MemoryLocation location,
                                   const char* name);
  NRIPtr<nri::Texture> CreateTexture(const nri::TextureDesc& desc, std::string_view name);
  NRIPtr<nri::Descriptor> CreateTextureView(const nri::TextureViewDesc& desc, const char* name);
  NRIPtr<nri::Descriptor> CreateBufferView(const nri::BufferViewDesc& desc, const char* name);
  NRIPtr<nri::Descriptor> CreateSampler(const nri::SamplerDesc& desc);
  NRIPtr<nri::Fence> CreateFence(u64 initial, const char* name);
  NRIPtr<nri::Pipeline> CreatePipeline(const nri::GraphicsPipelineDesc& desc,
                                       std::string_view name);
  NRIPtr<nri::QueryPool> CreateQueryPool(const nri::QueryPoolDesc& desc, const char* name);

  void BindPipelineLayout(CommandList& list) const;

  // 0 when the heap is full. Slot 0 is the null 2D texture. Any thread.
  u32 AllocateTextureSlot(const nri::Descriptor& view, bool array);
  void FreeTextureSlot(u32 slot);
  u32 AllocateSamplerSlot(const nri::Descriptor& sampler);
  u32 AllocateVertexBufferSlot(const nri::Descriptor& view);
  void FreeVertexBufferSlot(u32 slot);

  bool CheckDeviceLost(nri::Result result, const char* context);
  bool IsLost() const { return lost_.load(std::memory_order_acquire); }

 private:
  [[nodiscard]] Result<u32> FindAdapter(HostAPI api, i32 adapter,
                                        std::span<const nri::AdapterDesc> adapters);
  [[nodiscard]] Result<void> CreateDevice(i32 adapter, bool validation);
  [[nodiscard]] Result<void> CheckVulkanVersion() const;
  [[nodiscard]] Result<void> CreateLayout();
  [[nodiscard]] Result<void> CreateMetalLayout();
  [[nodiscard]] Result<void> CreateDescriptorPool();
  [[nodiscard]] Result<void> CreateNullDescriptors();
  [[nodiscard]] Result<void> TransitionNullTextures();

#if REX_PLATFORM_MAC
  [[nodiscard]] Result<void> LoadVulkanLoader();
  platform::DynamicLibrary vulkan_loader_;
#endif
  std::filesystem::path vulkan_loader_path_{kVulkanLoader};
  // The device is first, to be destroyed after every object.
  NRIPtr<nri::Device> device_;
  nri::Queue* queue_ = nullptr;
  NRIPtr<nri::PipelineLayout> layout_;
  NRIPtr<nri::DescriptorPool> pool_;
  nri::DescriptorSet* texture_set_ = nullptr;
  nri::DescriptorSet* sampler_set_ = nullptr;
  nri::DescriptorSet* vertex_buffer_set_ = nullptr;
  std::array<NRIPtr<nri::Texture>, kNullTextureSlots> null_textures_;
  std::array<NRIPtr<nri::Descriptor>, kNullTextureSlots> null_views_;
  std::array<NRIPtr<nri::Descriptor>, kFixedSamplerCount> fixed_samplers_;
  std::mutex slot_mutex_;
  std::vector<bool> texture_slots_;
  std::vector<bool> sampler_slots_;
  std::vector<bool> vertex_buffer_slots_;
  HostAPI api_ = HostAPI::kVulkan;
  bool geometry_shader_ = false;
  bool comparison_sampler_ = false;
  bool anisotropic_point_mip_ = false;
  u32 shared_buffer_size_ = 0;
  u32 max_anisotropy_ = 1;
  u32 supported_sample_counts_ = 1;
  u32 max_texture_size_ = 0;
  u32 sampler_slot_count_ = kSamplerSlots;
  std::atomic<bool> lost_{false};
};

}  // namespace rex::gpu::xd3d
