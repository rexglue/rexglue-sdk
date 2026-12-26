/**
 * @file        tests/unit/gpu/d3d12_warp_draw.h
 * @brief       Draws with translated DXBC shaders on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
// clang-format on

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/pipeline/shader/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/texture_fixed_conversion.h"

namespace rex::test {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/fullscreen_cw_vs.h"
}  // namespace shaders

using Float4 = std::array<rex::f32, 4>;

/** The guest state of one draw. */
struct WARPDraw {
  std::array<Float4, 8> constants = {};
  rex::xenos::TextureFetch fetch = {};
  /** GetTextureConversionBits of the texture of every fetch, added to the WARPTexture's. */
  rex::u32 texture_conversion_bits = 0;
  /** The signs of the texture of every fetch, 2 bits per component. */
  rex::u8 texture_swizzled_signs = 0;
  /** SystemConstants::texture_layer_border_colors of every fetch constant. */
  Float4 layer_border_color = {};
  /** SystemConstants::alpha_to_mask. */
  rex::u32 alpha_to_mask = 0;
  rex::xenos::CompareFunction alpha_function = rex::xenos::CompareFunction::kAlways;
  rex::f32 alpha_reference = 0.0f;
  /** VGT_INDX_OFFSET for a translated vertex shader. */
  rex::u32 vertex_index_offset = 0;
  /** User clip plane 0 for one. */
  Float4 user_clip_plane = {};
};

/** A float4 texture bound to every texture fetch of the shader, as a 2D array, or as 3D. */
struct WARPTexture {
  rex::u32 width = 1;
  rex::u32 height = 1;
  rex::u32 mip_count = 1;
  /** Whether the filters are linear, between mips too. */
  bool linear = false;
  /** Whether the filter between mips is linear, when it differs from linear. */
  std::optional<bool> linear_mips;
  /** The minification filter, when it differs from linear. */
  std::optional<bool> linear_min;
  rex::f32 min_lod = 0.0f;
  rex::f32 max_lod = D3D12_FLOAT32_MAX;
  /** Whether the translated shader takes the texture as a scaled resolve. */
  bool resolution_scaled = false;
  /** Whether it takes the fetch constant as point sampled. */
  bool point_sampled = false;
  Float4 border_color = {};
  /** The Shader4ComponentMapping of the view. */
  rex::u32 component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  D3D12_TEXTURE_ADDRESS_MODE address_u = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  D3D12_TEXTURE_ADDRESS_MODE address_v = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  D3D12_TEXTURE_ADDRESS_MODE address_w = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  std::function<Float4(rex::u32 mip, rex::u32 x, rex::u32 y)> texel;
  /** The layers of the array, or the depth of the 3D texture, which take slice_texel above 1. */
  rex::u32 depth_or_array_size = 1;
  bool is_3d = false;
  std::function<Float4(rex::u32 mip, rex::u32 x, rex::u32 y, rex::u32 z)> slice_texel;
};

/** The EDRAM of ROV draws, a dword for the one pixel of each draw. */
struct WARPEDRAM {
  /** The contents before the draws, and after them. */
  std::vector<rex::u32> dwords;
  /** Sets the render target constants of a draw. */
  std::function<void(rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw)> set;
};

/** The multisampled target of draws without ROV, resolved to the average of the samples. */
struct WARPMultisample {
  rex::u32 samples = 4;
  /** The samples the pipeline draws. */
  rex::u32 mask = UINT32_MAX;
};

/** The render target of draws without ROV that blend over a color, in place of the float one. */
struct WARPBlendTarget {
  /** A format of at most 128 bits per pixel. */
  DXGI_FORMAT format = DXGI_FORMAT_R10G10B10A2_UNORM;
  D3D12_RENDER_TARGET_BLEND_DESC blend = {
      .BlendEnable = FALSE,
      .LogicOpEnable = FALSE,
      .SrcBlend = D3D12_BLEND_ONE,
      .DestBlend = D3D12_BLEND_ZERO,
      .BlendOp = D3D12_BLEND_OP_ADD,
      .SrcBlendAlpha = D3D12_BLEND_ONE,
      .DestBlendAlpha = D3D12_BLEND_ZERO,
      .BlendOpAlpha = D3D12_BLEND_OP_ADD,
      .LogicOp = D3D12_LOGIC_OP_NOOP,
      .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL,
  };
  /** The color before each draw. */
  std::vector<Float4> dest;
};

/** A compute dispatch with a buffer written and optionally a texture or a buffer read. */
struct WARPDispatch {
  std::array<rex::u32, 3> groups = {1, 1, 1};
  /** The root constants b0 and b1. */
  std::array<rex::u32, 2> constants = {};
  /** All of b0 in place of its one constant if not empty. */
  std::vector<rex::u32> b0_constants;
  /** The buffer t0 if not empty. */
  std::vector<rex::u32> source;
  /** The format of t0 as a buffer, which is raw without one. */
  DXGI_FORMAT source_format = DXGI_FORMAT_UNKNOWN;
  rex::u32 source_format_dwords = 1;
  /**
   * The 2D texture with tightly packed rows of texels, none without a format. It is t0, or t1 next
   * to a buffer.
   */
  DXGI_FORMAT texture_format = DXGI_FORMAT_UNKNOWN;
  rex::u32 texture_width = 0;
  rex::u32 texture_height = 0;
  std::vector<rex::u8> texels;
  /** The contents of u0 before the dispatch, and after it. */
  std::vector<rex::u32> buffer;
  /** The format of u0, a raw buffer without one. */
  DXGI_FORMAT buffer_format = DXGI_FORMAT_UNKNOWN;
  rex::u32 buffer_format_dwords = 1;
  /** With a format, u0 is a 2D texture with the size of the other one and the buffer its texels. */
  DXGI_FORMAT dest_texture_format = DXGI_FORMAT_UNKNOWN;
};

/** A tessellated draw of a translated domain shader, or a draw with a geometry shader. */
struct WARPPatchDraw {
  D3D12_SHADER_BYTECODE vertex_shader = {};
  D3D12_SHADER_BYTECODE hull_shader = {};
  /** For a draw without a hull shader and a domain shader. */
  D3D12_SHADER_BYTECODE geometry_shader = {};
  D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  std::vector<rex::u32> indices;
  std::array<Float4, 8> constants = {};
  std::function<void(rex::gpu::DXBCShaderTranslator::SystemConstants& system)> set;
};

/** A draw of three vertices to a 32-bit float depth target cleared to 1, with no index buffer. */
struct WARPDepthDraw {
  std::vector<rex::u8> vertex_shader;
  /** Takes the vertices as a triangle, none if empty. */
  std::vector<rex::u32> geometry_shader;
  /** Draws depth alone if empty. */
  std::vector<rex::u8> pixel_shader;
  /** The float constants of the pixel shader. */
  std::array<Float4, 8> constants = {};
  rex::f32 min_depth = 0.0f;
  rex::f32 max_depth = 1.0f;
  bool depth_clip = true;
  rex::i32 depth_bias = 0;
};

/** The software device, created once for a test. Missing on hosts without its optional module. */
class WARPDevice {
 public:
  template <typename T>
  using ComPtr = Microsoft::WRL::ComPtr<T>;

  WARPDevice() {
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d12 || !dxgi) {
      return;
    }
    const auto create_factory =
        reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    const auto create_device =
        reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    serialize_ = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (!create_factory || !create_device || !serialize_ ||
        FAILED(create_factory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(create_device(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)))) {
      device_.Reset();
      return;
    }
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {};
    REQUIRE(SUCCEEDED(device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue_))));
    REQUIRE(SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))));
    CreateRootSignature();
  }

  /** Compiles a vertex shader with the system's compiler, empty if it is missing. */
  static std::vector<rex::u8> CompileVertexShader(std::string_view hlsl) {
    const HMODULE compiler =
        LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compiler) {
      return {};
    }
    const auto compile =
        reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile"));
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errors;
    REQUIRE(compile);
    REQUIRE(SUCCEEDED(compile(hlsl.data(), hlsl.size(), nullptr, nullptr, nullptr, "main", "vs_5_1",
                              0, 0, &blob, &errors)));
    const auto* bytes = static_cast<const rex::u8*>(blob->GetBufferPointer());
    return {bytes, bytes + blob->GetBufferSize()};
  }

  bool IsAvailable() const { return device_ != nullptr; }

  ID3D12Device* GetDevice() const { return device_.Get(); }
  ID3D12CommandQueue* GetQueue() const { return queue_.Get(); }

  /** Runs the commands that record writes to a command list, and waits for them. */
  void RunCommands(const std::function<void(ID3D12GraphicsCommandList* list)>& record) {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 nullptr, IID_PPV_ARGS(&list))));
    record(list.Get());
    Execute(list.Get());
  }

  /**
   * Sets the loop constants of the draws from loop constant 0. A constant holds the count in bits
   * 0 to 7, the start address in bits 8 to 15 and the step in bits 16 to 23. The others are 0.
   */
  void SetLoopConstants(std::span<const rex::u32> constants) {
    REQUIRE(constants.size() <= 32);
    loop_constants_.assign(constants.begin(), constants.end());
  }

  /**
   * Sets the shared memory of the draws from address 0. Reads outside of it are 0.
   *
   * @param unordered Whether it is bound for memory export.
   */
  void SetSharedMemory(std::span<const rex::u32> dwords, bool unordered = false) {
    const auto size = static_cast<rex::u32>(dwords.size_bytes());
    shared_memory_ = CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(shared_memory_->Map(0, nullptr, &mapped)));
    std::memcpy(mapped, dwords.data(), size);
    shared_memory_->Unmap(0, nullptr);
    shared_memory_dwords_ = static_cast<rex::u32>(dwords.size());
    shared_memory_unordered_ = unordered;
    if (unordered) {
      ComPtr<ID3D12Resource> buffer =
          CreateBuffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, true);
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      REQUIRE(SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        IID_PPV_ARGS(&allocator))));
      REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
      list->CopyBufferRegion(buffer.Get(), 0, shared_memory_.Get(), 0, size);
      Transition(list.Get(), buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Execute(list.Get());
      shared_memory_ = std::move(buffer);
    }
  }

  /** Returns the shared memory that SetSharedMemory bound for memory export. */
  std::vector<rex::u32> ReadSharedMemory() {
    REQUIRE(shared_memory_unordered_);
    std::vector<rex::u32> dwords(shared_memory_dwords_);
    const size_t size = sizeof(rex::u32) * dwords.size();
    ComPtr<ID3D12Resource> readback =
        CreateBuffer(size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 nullptr, IID_PPV_ARGS(&list))));
    Transition(list.Get(), shared_memory_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, shared_memory_.Get(), 0, size);
    Transition(list.Get(), shared_memory_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Execute(list.Get());
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    std::memcpy(dwords.data(), mapped, size);
    readback->Unmap(0, nullptr);
    return dwords;
  }

  /**
   * Draws a full screen triangle for every draw, each to its own width by height target.
   *
   * @param pixel_shader A translation. Its memory exports write to SetSharedMemory's buffer.
   * @param width At most 16.
   * @param vertex_shader Of a triangle covering the target, if the pixel shader has interpolators.
   * @param edram For a translation with ROV, drawing 1 by 1 pixels without depth and MSAA.
   * @param multisample Of a translation without ROV.
   * @param blend_target Of a translation without ROV and multisample, drawing 1 by 1 pixels.
   * @return oC0 of the pixels of every draw, by draw, then Y, then X. With blend_target, the bits
   * of the pixel in the first components.
   */
  std::vector<std::vector<Float4>> Run(std::span<const rex::u8> pixel_shader,
                                       const rex::gpu::DXBCShader& shader,
                                       std::span<const WARPDraw> draws, rex::u32 width,
                                       rex::u32 height, const WARPTexture* texture = nullptr,
                                       std::span<const rex::u8> vertex_shader = {},
                                       WARPEDRAM* edram = nullptr,
                                       const WARPMultisample* multisample = nullptr,
                                       const WARPBlendTarget* blend_target = nullptr) {
    using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;
    using rex::u32;
    REQUIRE(width <= 16);
    REQUIRE((!edram || (width == 1 && height == 1 && edram->dwords.size() == draws.size())));
    REQUIRE((!edram || !multisample));
    REQUIRE((!blend_target || (!edram && !multisample && width == 1 && height == 1 &&
                               blend_target->dest.size() == draws.size())));

    ComPtr<ID3D12PipelineState> pipeline =
        CreatePipeline(pixel_shader, vertex_shader, edram != nullptr, multisample, blend_target);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 pipeline.Get(), IID_PPV_ARGS(&list))));

    // The constants common to the draws, then the float, fetch and system constants of each.
    constexpr u32 kBoolLoopOffset = 4096;
    constexpr u32 kDescriptorIndicesOffset = 8192;
    constexpr u32 kDrawsOffset = 12288;
    constexpr u32 kFetchOffset = 4096;
    constexpr u32 kSystemOffset = 8192;
    constexpr u32 kDrawStride = 12288;
    static_assert(sizeof(SystemConstants) <= kDrawStride - kSystemOffset);
    ComPtr<ID3D12Resource> constants =
        CreateBuffer(kDrawsOffset + kDrawStride * static_cast<u32>(draws.size()),
                     D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, kDrawsOffset + kDrawStride * draws.size());
    // The loop constants follow the 8 words of the bool constants.
    std::memcpy(mapped + kBoolLoopOffset + 8 * sizeof(u32), loop_constants_.data(),
                sizeof(u32) * loop_constants_.size());
    SystemConstants system = GetDefaultSystemConstants();
    if (texture) {
      system.textures_resolution_scaled = texture->resolution_scaled ? UINT32_MAX : 0;
    }
    const auto set_descriptor_index = [&](u32 index, u32 value) {
      std::memcpy(mapped + kDescriptorIndicesOffset + sizeof(u32) * index, &value, sizeof(value));
    };
    for (const auto& binding : shader.GetTextureBindingsAfterTranslation()) {
      set_descriptor_index(binding.bindless_descriptor_index, kTextureDescriptor);
    }
    for (const auto& binding : shader.GetSamplerBindingsAfterTranslation()) {
      set_descriptor_index(binding.bindless_descriptor_index, 0);
    }
    for (size_t i = 0; i < draws.size(); ++i) {
      rex::u8* draw = mapped + kDrawsOffset + kDrawStride * i;
      std::memcpy(draw, &draws[i].constants, sizeof(draws[i].constants));
      std::memcpy(draw + kFetchOffset, &draws[i].fetch, sizeof(draws[i].fetch));
      std::ranges::fill(
          system.texture_conversion_bits,
          draws[i].texture_conversion_bits |
              (texture && texture->point_sampled ? rex::gpu::kTextureConversionPointSampledBit
                                                 : 0));
      std::ranges::fill(system.texture_swizzled_signs,
                        u32{draws[i].texture_swizzled_signs} * 0x01010101);
      for (auto& color : system.texture_layer_border_colors) {
        std::ranges::copy(draws[i].layer_border_color, color);
      }
      system.alpha_to_mask = draws[i].alpha_to_mask;
      system.flags &= ~(std::to_underlying(rex::xenos::CompareFunction::kAlways)
                        << rex::gpu::DXBCShaderTranslator::kSysFlagAlphaPassIfLessShift);
      system.flags |= std::to_underlying(draws[i].alpha_function)
                      << rex::gpu::DXBCShaderTranslator::kSysFlagAlphaPassIfLessShift;
      if (shared_memory_unordered_) {
        system.flags |= rex::gpu::DXBCShaderTranslator::kSysFlagSharedMemoryIsUAV;
      }
      system.alpha_test_reference = draws[i].alpha_reference;
      if (multisample) {
        system.sample_count_log2[0] = multisample->samples >= 4;
        system.sample_count_log2[1] = multisample->samples >= 2;
      }
      system.vertex_index_offset = draws[i].vertex_index_offset;
      std::ranges::copy(draws[i].user_clip_plane, system.user_clip_planes[0]);
      if (edram) {
        system.edram_rt_base_dwords_scaled[0] = static_cast<u32>(i);
        edram->set(system, i);
      }
      std::memcpy(draw + kSystemOffset, &system, sizeof(system));
    }
    constants->Unmap(0, nullptr);

    ComPtr<ID3D12DescriptorHeap> views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextureDescriptor + 1, true);
    ComPtr<ID3D12DescriptorHeap> samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, true);
    ComPtr<ID3D12Resource> host_texture;
    ComPtr<ID3D12Resource> texture_upload;
    WriteSharedMemoryViews(views.Get());
    if (texture) {
      CreateTexture(*texture, list.Get(), views.Get(), samplers.Get(), host_texture,
                    texture_upload);
    }

    ComPtr<ID3D12Resource> edram_upload;
    ComPtr<ID3D12Resource> edram_buffer;
    ComPtr<ID3D12Resource> edram_readback;
    const u32 edram_size = edram ? static_cast<u32>(sizeof(u32) * edram->dwords.size()) : 0;
    if (edram) {
      edram_upload =
          CreateBuffer(edram_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      edram_readback =
          CreateBuffer(edram_size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
      edram_buffer =
          CreateBuffer(edram_size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, true);
      void* edram_mapped = nullptr;
      REQUIRE(SUCCEEDED(edram_upload->Map(0, nullptr, &edram_mapped)));
      std::memcpy(edram_mapped, edram->dwords.data(), edram_size);
      edram_upload->Unmap(0, nullptr);
      list->CopyBufferRegion(edram_buffer.Get(), 0, edram_upload.Get(), 0, edram_size);
      Transition(list.Get(), edram_buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    WriteEDRAMView(views.Get(), edram_buffer.Get(), edram_size);

    D3D12_RESOURCE_DESC target_desc = {};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = width;
    target_desc.Height = height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = blend_target ? blend_target->format : DXGI_FORMAT_R32G32B32A32_FLOAT;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target =
        CreateResource(target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12DescriptorHeap> target_views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const D3D12_CPU_DESCRIPTOR_HANDLE target_view =
        target_views->GetCPUDescriptorHandleForHeapStart();
    ComPtr<ID3D12Resource> multisample_target;
    if (multisample) {
      target_desc.SampleDesc.Count = multisample->samples;
      multisample_target =
          CreateResource(target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET);
      target_desc.SampleDesc.Count = 1;
    }
    device_->CreateRenderTargetView(multisample ? multisample_target.Get() : target.Get(), nullptr,
                                    target_view);
    const u32 slice_size = std::max(u32{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT},
                                    AlignUp(u32{D3D12_TEXTURE_DATA_PITCH_ALIGNMENT} * height,
                                            D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT));
    ComPtr<ID3D12Resource> readback =
        CreateBuffer(rex::u64{slice_size} * draws.size(), D3D12_HEAP_TYPE_READBACK,
                     D3D12_RESOURCE_STATE_COPY_DEST);

    ID3D12DescriptorHeap* const heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(root_signature_.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS address = constants->GetGPUVirtualAddress();
    list->SetGraphicsRootConstantBufferView(2, address + kBoolLoopOffset);
    list->SetGraphicsRootConstantBufferView(4, address + kDescriptorIndicesOffset);
    list->SetGraphicsRootDescriptorTable(5, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(6, samplers->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport = {
        0.0f, 0.0f, static_cast<rex::f32>(width), static_cast<rex::f32>(height), 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    if (!edram) {
      list->OMSetRenderTargets(1, &target_view, TRUE, nullptr);
    }
    for (size_t i = 0; i < draws.size(); ++i) {
      const D3D12_GPU_VIRTUAL_ADDRESS draw = address + kDrawsOffset + kDrawStride * i;
      list->SetGraphicsRootConstantBufferView(0, draw + kSystemOffset);
      list->SetGraphicsRootConstantBufferView(1, draw);
      list->SetGraphicsRootConstantBufferView(3, draw + kFetchOffset);
      // The sentinel of a pixel the shader discards.
      constexpr rex::f32 kClear[] = {-12345.0f, -12345.0f, -12345.0f, -12345.0f};
      list->ClearRenderTargetView(target_view, blend_target ? blend_target->dest[i].data() : kClear,
                                  0, nullptr);
      list->DrawInstanced(3, 1, 0, 0);
      D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
      if (multisample) {
        Transition(list.Get(), multisample_target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        Transition(list.Get(), target.Get(), target_state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        target_state = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        list->ResolveSubresource(target.Get(), 0, multisample_target.Get(), 0, target_desc.Format);
        Transition(list.Get(), multisample_target.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
      }
      Transition(list.Get(), target.Get(), target_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from = {};
      from.pResource = target.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      D3D12_TEXTURE_COPY_LOCATION to = {};
      to.pResource = readback.Get();
      to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      to.PlacedFootprint.Offset = rex::u64{slice_size} * i;
      to.PlacedFootprint.Footprint = {target_desc.Format, width, height, 1,
                                      D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (edram) {
      Transition(list.Get(), edram_buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyBufferRegion(edram_readback.Get(), 0, edram_buffer.Get(), 0, edram_size);
    }
    Execute(list.Get());

    std::vector<std::vector<Float4>> results(draws.size());
    const rex::u8* read = nullptr;
    REQUIRE(SUCCEEDED(
        readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<rex::u8**>(&read)))));
    for (size_t i = 0; i < draws.size(); ++i) {
      results[i].resize(size_t{width} * height);
      for (u32 y = 0; y < height; ++y) {
        std::memcpy(&results[i][size_t{width} * y],
                    read + size_t{slice_size} * i + size_t{D3D12_TEXTURE_DATA_PITCH_ALIGNMENT} * y,
                    sizeof(Float4) * width);
      }
    }
    const D3D12_RANGE written = {};
    readback->Unmap(0, &written);
    if (edram) {
      void* edram_mapped = nullptr;
      REQUIRE(SUCCEEDED(edram_readback->Map(0, nullptr, &edram_mapped)));
      std::memcpy(edram->dwords.data(), edram_mapped, edram_size);
      edram_readback->Unmap(0, &written);
    }
    return results;
  }

  /**
   * Draws patches with a translated domain shader, or primitives with a geometry shader, and
   * captures the vertices of the resulting primitives.
   *
   * @param domain_shader Empty with a geometry shader.
   * @param interpolator_count Of the domain shader or the geometry shader.
   * @return The position and the interpolators of every vertex, by primitive.
   */
  std::vector<std::vector<Float4>> RunPatches(std::span<const rex::u8> domain_shader,
                                              rex::u32 interpolator_count,
                                              const WARPPatchDraw& draw) {
    using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;
    using rex::u32;
    ComPtr<ID3D12PipelineState> pipeline =
        CreatePatchPipeline(domain_shader, interpolator_count, draw);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 pipeline.Get(), IID_PPV_ARGS(&list))));

    // The system, float and zeroed bool, loop and fetch constants, then the indices.
    constexpr u32 kFloatOffset = 4096;
    constexpr u32 kZeroOffset = 8192;
    constexpr u32 kIndexOffset = 12288;
    static_assert(sizeof(SystemConstants) <= kFloatOffset);
    const u32 index_size = static_cast<u32>(sizeof(u32) * draw.indices.size());
    ComPtr<ID3D12Resource> constants = CreateBuffer(
        kIndexOffset + index_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, kIndexOffset);
    SystemConstants system = GetDefaultSystemConstants();
    if (draw.set) {
      draw.set(system);
    }
    std::memcpy(mapped, &system, sizeof(system));
    std::memcpy(mapped + kFloatOffset, &draw.constants, sizeof(draw.constants));
    std::memcpy(mapped + kIndexOffset, draw.indices.data(), index_size);
    constants->Unmap(0, nullptr);

    // The size of the output comes before it.
    constexpr u32 kOutputOffset = 256;
    constexpr u32 kOutputSize = 1 << 20;
    ComPtr<ID3D12Resource> zeros =
        CreateBuffer(kOutputOffset, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    REQUIRE(SUCCEEDED(zeros->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, kOutputOffset);
    zeros->Unmap(0, nullptr);
    ComPtr<ID3D12Resource> output = CreateBuffer(
        kOutputOffset + kOutputSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> readback = CreateBuffer(
        kOutputOffset + kOutputSize, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(output.Get(), 0, zeros.Get(), 0, kOutputOffset);
    Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_STREAM_OUT);

    ComPtr<ID3D12DescriptorHeap> views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextureDescriptor + 1, true);
    ComPtr<ID3D12DescriptorHeap> samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, true);
    WriteSharedMemoryViews(views.Get());
    WriteEDRAMView(views.Get(), nullptr, 0);
    ID3D12DescriptorHeap* const heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(root_signature_.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS address = constants->GetGPUVirtualAddress();
    for (u32 i = 0; i < 5; ++i) {
      list->SetGraphicsRootConstantBufferView(
          i, address + (i == 0 ? 0 : (i == 1 ? kFloatOffset : kZeroOffset)));
    }
    list->SetGraphicsRootDescriptorTable(5, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(6, samplers->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(draw.topology);
    const D3D12_INDEX_BUFFER_VIEW index_view = {address + kIndexOffset, index_size,
                                                DXGI_FORMAT_R32_UINT};
    list->IASetIndexBuffer(&index_view);
    const D3D12_GPU_VIRTUAL_ADDRESS output_address = output->GetGPUVirtualAddress();
    const D3D12_STREAM_OUTPUT_BUFFER_VIEW output_view = {output_address + kOutputOffset,
                                                         kOutputSize, output_address};
    list->SOSetTargets(0, 1, &output_view);
    list->DrawIndexedInstanced(static_cast<u32>(draw.indices.size()), 1, 0, 0, 0);
    Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_STREAM_OUT,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), output.Get());
    Execute(list.Get());

    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    rex::u64 written_size = 0;
    std::memcpy(&written_size, mapped, sizeof(written_size));
    REQUIRE(written_size < kOutputSize);
    const size_t vertex_size = sizeof(Float4) * (1 + interpolator_count);
    std::vector<std::vector<Float4>> vertices(written_size / vertex_size);
    for (size_t i = 0; i < vertices.size(); ++i) {
      vertices[i].resize(1 + interpolator_count);
      std::memcpy(vertices[i].data(), mapped + kOutputOffset + vertex_size * i, vertex_size);
    }
    const D3D12_RANGE written = {};
    readback->Unmap(0, &written);
    return vertices;
  }

  /** Returns the depth of the pixels of the draw, by Y, then X. */
  std::vector<rex::f32> RunDepth(const WARPDepthDraw& draw, rex::u32 width, rex::u32 height) {
    using SystemConstants = rex::gpu::DXBCShaderTranslator::SystemConstants;
    using rex::u32;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc = GraphicsPipelineDesc();
    pipeline_desc.pRootSignature = root_signature_.Get();
    pipeline_desc.VS = {draw.vertex_shader.data(), draw.vertex_shader.size()};
    pipeline_desc.GS = {draw.geometry_shader.data(), sizeof(u32) * draw.geometry_shader.size()};
    pipeline_desc.PS = {draw.pixel_shader.data(), draw.pixel_shader.size()};
    pipeline_desc.SampleMask = UINT_MAX;
    pipeline_desc.RasterizerState.DepthBias = draw.depth_bias;
    pipeline_desc.RasterizerState.DepthClipEnable = draw.depth_clip;
    pipeline_desc.DepthStencilState.DepthEnable = TRUE;
    pipeline_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pipeline_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pipeline_desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    REQUIRE(
        SUCCEEDED(device_->CreateGraphicsPipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline))));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 pipeline.Get(), IID_PPV_ARGS(&list))));

    // The system, float and zeroed bool, loop and fetch constants.
    constexpr u32 kFloatOffset = 4096;
    constexpr u32 kZeroOffset = 8192;
    constexpr u32 kConstantsSize = 12288;
    static_assert(sizeof(SystemConstants) <= kFloatOffset);
    ComPtr<ID3D12Resource> constants =
        CreateBuffer(kConstantsSize, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, kConstantsSize);
    const SystemConstants system = GetDefaultSystemConstants();
    std::memcpy(mapped, &system, sizeof(system));
    std::memcpy(mapped + kFloatOffset, &draw.constants, sizeof(draw.constants));
    constants->Unmap(0, nullptr);

    D3D12_RESOURCE_DESC target_desc = {};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = width;
    target_desc.Height = height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R32_TYPELESS;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    ComPtr<ID3D12Resource> target =
        CreateResource(target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ComPtr<ID3D12DescriptorHeap> target_views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const D3D12_CPU_DESCRIPTOR_HANDLE target_view =
        target_views->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC view_desc = {};
    view_desc.Format = DXGI_FORMAT_D32_FLOAT;
    view_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(target.Get(), &view_desc, target_view);
    D3D12_TEXTURE_COPY_LOCATION to = {};
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    rex::u64 size = 0;
    device_->GetCopyableFootprints(&target_desc, 0, 1, 0, &to.PlacedFootprint, nullptr, nullptr,
                                   &size);
    ComPtr<ID3D12Resource> readback =
        CreateBuffer(size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    to.pResource = readback.Get();

    ComPtr<ID3D12DescriptorHeap> views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextureDescriptor + 1, true);
    ComPtr<ID3D12DescriptorHeap> samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, true);
    WriteSharedMemoryViews(views.Get());
    WriteEDRAMView(views.Get(), nullptr, 0);
    ID3D12DescriptorHeap* const heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(root_signature_.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS address = constants->GetGPUVirtualAddress();
    for (u32 i = 0; i < 5; ++i) {
      list->SetGraphicsRootConstantBufferView(
          i, address + (i == 0 ? 0 : (i == 1 ? kFloatOffset : kZeroOffset)));
    }
    list->SetGraphicsRootDescriptorTable(5, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(6, samplers->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport = {
        0.0f,           0.0f,          static_cast<rex::f32>(width), static_cast<rex::f32>(height),
        draw.min_depth, draw.max_depth};
    const D3D12_RECT scissor = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(0, nullptr, FALSE, &target_view);
    list->ClearDepthStencilView(target_view, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    Transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = target.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Execute(list.Get());

    std::vector<rex::f32> depths(size_t{width} * height);
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    for (u32 y = 0; y < height; ++y) {
      std::memcpy(&depths[size_t{width} * y],
                  mapped + size_t{to.PlacedFootprint.Footprint.RowPitch} * y,
                  sizeof(rex::f32) * width);
    }
    const D3D12_RANGE written = {};
    readback->Unmap(0, &written);
    return depths;
  }

  /** Runs a compute shader and reads back its buffer. */
  void Dispatch(std::span<const rex::u8> compute_shader, WARPDispatch& dispatch) {
    using rex::u32;
    const bool has_texture = dispatch.texture_format != DXGI_FORMAT_UNKNOWN;
    const bool has_source = !dispatch.source.empty();
    const bool has_dest_texture = dispatch.dest_texture_format != DXGI_FORMAT_UNKNOWN;
    const u32 source_count = u32{has_texture} + u32{has_source};
    const u32 b0_constant_count = static_cast<u32>(dispatch.b0_constants.size());
    CreateComputePipeline(compute_shader, b0_constant_count, source_count);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(
        device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                 compute_pipeline_.Get(), IID_PPV_ARGS(&list))));
    ComPtr<ID3D12DescriptorHeap> views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
    D3D12_CPU_DESCRIPTOR_HANDLE view = views->GetCPUDescriptorHandleForHeapStart();

    const u32 buffer_size = static_cast<u32>(sizeof(u32) * dispatch.buffer.size());
    ComPtr<ID3D12Resource> buffer_upload =
        CreateBuffer(buffer_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    ComPtr<ID3D12Resource> buffer =
        CreateBuffer(buffer_size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, true);
    ComPtr<ID3D12Resource> buffer_readback =
        CreateBuffer(buffer_size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(buffer_upload->Map(0, nullptr, &mapped)));
    std::memcpy(mapped, dispatch.buffer.data(), buffer_size);
    buffer_upload->Unmap(0, nullptr);
    list->CopyBufferRegion(buffer.Get(), 0, buffer_upload.Get(), 0, buffer_size);
    Transition(list.Get(), buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_UNORDERED_ACCESS_VIEW_DESC buffer_view = {};
    buffer_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    if (dispatch.buffer_format == DXGI_FORMAT_UNKNOWN) {
      buffer_view.Format = DXGI_FORMAT_R32_TYPELESS;
      buffer_view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
      buffer_view.Buffer.NumElements = static_cast<UINT>(dispatch.buffer.size());
    } else {
      buffer_view.Format = dispatch.buffer_format;
      buffer_view.Buffer.NumElements =
          static_cast<UINT>(dispatch.buffer.size() / dispatch.buffer_format_dwords);
    }
    ComPtr<ID3D12Resource> dest_texture;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT dest_footprint = {};
    rex::u64 dest_row_size = 0;
    ComPtr<ID3D12Resource> dest_texture_readback;
    if (has_dest_texture) {
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      desc.Width = dispatch.texture_width;
      desc.Height = dispatch.texture_height;
      desc.DepthOrArraySize = 1;
      desc.MipLevels = 1;
      desc.Format = dispatch.dest_texture_format;
      desc.SampleDesc.Count = 1;
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      dest_texture =
          CreateResource(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      rex::u64 size = 0;
      device_->GetCopyableFootprints(&desc, 0, 1, 0, &dest_footprint, nullptr, &dest_row_size,
                                     &size);
      REQUIRE(buffer_size == dest_row_size * dispatch.texture_height);
      dest_texture_readback =
          CreateBuffer(size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
      device_->CreateUnorderedAccessView(dest_texture.Get(), nullptr, nullptr, view);
    } else {
      device_->CreateUnorderedAccessView(buffer.Get(), nullptr, &buffer_view, view);
    }

    ComPtr<ID3D12Resource> source;
    if (has_source) {
      const u32 source_size = static_cast<u32>(sizeof(u32) * dispatch.source.size());
      source = CreateBuffer(source_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      REQUIRE(SUCCEEDED(source->Map(0, nullptr, &mapped)));
      std::memcpy(mapped, dispatch.source.data(), source_size);
      source->Unmap(0, nullptr);
      D3D12_SHADER_RESOURCE_VIEW_DESC source_view = {};
      source_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      source_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      if (dispatch.source_format == DXGI_FORMAT_UNKNOWN) {
        source_view.Format = DXGI_FORMAT_R32_TYPELESS;
        source_view.Buffer.NumElements = static_cast<UINT>(dispatch.source.size());
        source_view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
      } else {
        source_view.Format = dispatch.source_format;
        source_view.Buffer.NumElements =
            static_cast<UINT>(dispatch.source.size() / dispatch.source_format_dwords);
      }
      view.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      device_->CreateShaderResourceView(source.Get(), &source_view, view);
    }

    ComPtr<ID3D12Resource> texture;
    ComPtr<ID3D12Resource> texture_upload;
    if (has_texture) {
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      desc.Width = dispatch.texture_width;
      desc.Height = dispatch.texture_height;
      desc.DepthOrArraySize = 1;
      desc.MipLevels = 1;
      desc.Format = dispatch.texture_format;
      desc.SampleDesc.Count = 1;
      texture = CreateResource(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
      rex::u64 row_size = 0;
      rex::u64 size = 0;
      device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, &row_size, &size);
      REQUIRE(dispatch.texels.size() == row_size * dispatch.texture_height);
      texture_upload =
          CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      REQUIRE(SUCCEEDED(texture_upload->Map(0, nullptr, &mapped)));
      for (u32 y = 0; y < dispatch.texture_height; ++y) {
        std::memcpy(static_cast<rex::u8*>(mapped) + size_t{footprint.Footprint.RowPitch} * y,
                    dispatch.texels.data() + row_size * y, row_size);
      }
      texture_upload->Unmap(0, nullptr);
      D3D12_TEXTURE_COPY_LOCATION from = {};
      from.pResource = texture_upload.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      from.PlacedFootprint = footprint;
      D3D12_TEXTURE_COPY_LOCATION to = {};
      to.pResource = texture.Get();
      to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      view.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      device_->CreateShaderResourceView(texture.Get(), nullptr, view);
    }

    ID3D12DescriptorHeap* const heap = views.Get();
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootSignature(compute_root_signature_.Get());
    for (u32 i = 0; i < 2; ++i) {
      list->SetComputeRoot32BitConstant(i, dispatch.constants[i], 0);
    }
    if (!dispatch.b0_constants.empty()) {
      list->SetComputeRoot32BitConstants(0, static_cast<UINT>(dispatch.b0_constants.size()),
                                         dispatch.b0_constants.data(), 0);
    }
    list->SetComputeRootDescriptorTable(2, views->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(dispatch.groups[0], dispatch.groups[1], dispatch.groups[2]);
    if (has_dest_texture) {
      Transition(list.Get(), dest_texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from = {};
      from.pResource = dest_texture.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      D3D12_TEXTURE_COPY_LOCATION to = {};
      to.pResource = dest_texture_readback.Get();
      to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      to.PlacedFootprint = dest_footprint;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Execute(list.Get());
      REQUIRE(SUCCEEDED(dest_texture_readback->Map(0, nullptr, &mapped)));
      for (u32 y = 0; y < dispatch.texture_height; ++y) {
        std::memcpy(
            reinterpret_cast<rex::u8*>(dispatch.buffer.data()) + dest_row_size * y,
            static_cast<const rex::u8*>(mapped) + size_t{dest_footprint.Footprint.RowPitch} * y,
            dest_row_size);
      }
      const D3D12_RANGE unwritten = {};
      dest_texture_readback->Unmap(0, &unwritten);
      return;
    }
    Transition(list.Get(), buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(buffer_readback.Get(), 0, buffer.Get(), 0, buffer_size);
    Execute(list.Get());

    REQUIRE(SUCCEEDED(buffer_readback->Map(0, nullptr, &mapped)));
    std::memcpy(dispatch.buffer.data(), mapped, buffer_size);
    const D3D12_RANGE written = {};
    buffer_readback->Unmap(0, &written);
  }

 protected:
  static constexpr rex::u32 kEDRAMDescriptor = 2;
  static constexpr rex::u32 kTextureDescriptor = 3;

  static rex::u32 AlignUp(rex::u32 value, rex::u32 alignment) {
    return (value + alignment - 1) / alignment * alignment;
  }

  static rex::gpu::DXBCShaderTranslator::SystemConstants GetDefaultSystemConstants() {
    using Translator = rex::gpu::DXBCShaderTranslator;
    Translator::SystemConstants system;
    std::memset(&system, 0, sizeof(system));
    system.flags = Translator::kSysFlagAlphaPassIfLess | Translator::kSysFlagAlphaPassIfEqual |
                   Translator::kSysFlagAlphaPassIfGreater | Translator::kSysFlagWNotReciprocal;
    system.line_loop_closing_index = UINT32_MAX;
    system.vertex_index_max = UINT32_MAX;
    std::fill_n(system.ndc_scale, 3, 1.0f);
    std::fill_n(system.color_exp_bias, 4, 1.0f);
    return system;
  }

  /** Closes and runs the list, and waits for it. */
  void Execute(ID3D12GraphicsCommandList* list) {
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList* const lists[] = {list};
    queue_->ExecuteCommandLists(1, lists);
    REQUIRE(SUCCEEDED(queue_->Signal(fence_.Get(), ++fence_value_)));
    // Waits until the fence has the value.
    REQUIRE(SUCCEEDED(fence_->SetEventOnCompletion(fence_value_, nullptr)));
    REQUIRE(SUCCEEDED(device_->GetDeviceRemovedReason()));
  }

  static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                         D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
  }

  ComPtr<ID3D12Resource> CreateResource(const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap_type,
                                        D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES heap = {heap_type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    ComPtr<ID3D12Resource> resource;
    REQUIRE(SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                       nullptr, IID_PPV_ARGS(&resource))));
    return resource;
  }

  ComPtr<ID3D12Resource> CreateBuffer(rex::u64 size, D3D12_HEAP_TYPE heap_type,
                                      D3D12_RESOURCE_STATES state, bool unordered = false) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Flags = unordered ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return CreateResource(desc, heap_type, state);
  }

  /** Creates the pipeline of a compute shader. The last one is kept. */
  void CreateComputePipeline(std::span<const rex::u8> compute_shader, rex::u32 b0_constant_count,
                             rex::u32 source_count) {
    using rex::u32;
    if (compute_pipeline_ && b0_constant_count == compute_b0_constant_count_ &&
        source_count == compute_source_count_ &&
        std::ranges::equal(compute_shader, compute_shader_)) {
      return;
    }
    compute_pipeline_.Reset();
    compute_root_signature_.Reset();
    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, source_count, 0, 0, 1}};
    D3D12_ROOT_PARAMETER parameters[3] = {};
    for (u32 i = 0; i < 2; ++i) {
      parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      parameters[i].Constants = {i, 0, 1};
    }
    if (b0_constant_count) {
      parameters[0].Constants.Num32BitValues = b0_constant_count;
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].DescriptorTable = {source_count ? 2u : 1u, ranges};
    D3D12_ROOT_SIGNATURE_DESC root_signature_desc = {};
    root_signature_desc.NumParameters = static_cast<UINT>(std::size(parameters));
    root_signature_desc.pParameters = parameters;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    REQUIRE(
        SUCCEEDED(serialize_(&root_signature_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)));
    REQUIRE(
        SUCCEEDED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&compute_root_signature_))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {};
    pipeline_desc.pRootSignature = compute_root_signature_.Get();
    pipeline_desc.CS = {compute_shader.data(), compute_shader.size()};
    REQUIRE(SUCCEEDED(
        device_->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&compute_pipeline_))));
    compute_shader_.assign(compute_shader.begin(), compute_shader.end());
    compute_b0_constant_count_ = b0_constant_count;
    compute_source_count_ = source_count;
  }

  ComPtr<ID3D12DescriptorHeap> CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE type, rex::u32 count,
                                          bool shader_visible) {
    D3D12_DESCRIPTOR_HEAP_DESC desc = {};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = shader_visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                                : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    REQUIRE(SUCCEEDED(device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))));
    return heap;
  }

  /** The bindless layout of the command processor, with one table for all the views. */
  void CreateRootSignature() {
    using SRVSpace = rex::gpu::DXBCShaderTranslator::SRVSpace;
    const auto range = [](D3D12_DESCRIPTOR_RANGE_TYPE type, rex::u32 count, SRVSpace space,
                          rex::u32 offset) {
      return D3D12_DESCRIPTOR_RANGE{type, count, 0, static_cast<UINT>(space), offset};
    };
    const D3D12_DESCRIPTOR_RANGE view_ranges[] = {
        range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, SRVSpace::kMain, 0),
        range(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, SRVSpace::kMain, 1),
        range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, SRVSpace::kBindlessTextures2DArray, 0),
        range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, SRVSpace::kBindlessTextures3D, 0),
    };
    const D3D12_DESCRIPTOR_RANGE sampler_range =
        range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT_MAX, SRVSpace::kMain, 0);
    D3D12_ROOT_PARAMETER parameters[7] = {};
    for (rex::u32 i = 0; i < 5; ++i) {
      parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[i].Descriptor.ShaderRegister = i;
    }
    parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[5].DescriptorTable = {static_cast<UINT>(std::size(view_ranges)), view_ranges};
    parameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[6].DescriptorTable = {1, &sampler_range};
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = static_cast<UINT>(std::size(parameters));
    desc.pParameters = parameters;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    REQUIRE(SUCCEEDED(serialize_(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)));
    REQUIRE(SUCCEEDED(device_->CreateRootSignature(
        0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_signature_))));
  }

  ComPtr<ID3D12PipelineState> CreatePipeline(std::span<const rex::u8> pixel_shader,
                                             std::span<const rex::u8> vertex_shader, bool rov,
                                             const WARPMultisample* multisample,
                                             const WARPBlendTarget* blend_target) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = GraphicsPipelineDesc();
    desc.pRootSignature = root_signature_.Get();
    desc.VS = {shaders::kFullscreenCWVS, sizeof(shaders::kFullscreenCWVS)};
    if (!vertex_shader.empty()) {
      desc.VS = {vertex_shader.data(), vertex_shader.size()};
    }
    desc.PS = {pixel_shader.data(), pixel_shader.size()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (!rov) {
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    if (blend_target) {
      desc.BlendState.RenderTarget[0] = blend_target->blend;
      desc.RTVFormats[0] = blend_target->format;
    }
    desc.SampleDesc.Count = 1;
    if (multisample) {
      desc.SampleMask = multisample->mask;
      desc.SampleDesc.Count = multisample->samples;
    }
    ComPtr<ID3D12PipelineState> pipeline;
    REQUIRE(SUCCEEDED(device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))));
    return pipeline;
  }

  /** A graphics pipeline description with every enum field set, culling off and no blending. */
  static D3D12_GRAPHICS_PIPELINE_STATE_DESC GraphicsPipelineDesc() {
    constexpr D3D12_RENDER_TARGET_BLEND_DESC kBlend = {.BlendEnable = FALSE,
                                                       .LogicOpEnable = FALSE,
                                                       .SrcBlend = D3D12_BLEND_ONE,
                                                       .DestBlend = D3D12_BLEND_ZERO,
                                                       .BlendOp = D3D12_BLEND_OP_ADD,
                                                       .SrcBlendAlpha = D3D12_BLEND_ONE,
                                                       .DestBlendAlpha = D3D12_BLEND_ZERO,
                                                       .BlendOpAlpha = D3D12_BLEND_OP_ADD,
                                                       .LogicOp = D3D12_LOGIC_OP_CLEAR,
                                                       .RenderTargetWriteMask = 0};
    constexpr D3D12_DEPTH_STENCILOP_DESC kStencil = {.StencilFailOp = D3D12_STENCIL_OP_KEEP,
                                                     .StencilDepthFailOp = D3D12_STENCIL_OP_KEEP,
                                                     .StencilPassOp = D3D12_STENCIL_OP_KEEP,
                                                     .StencilFunc = D3D12_COMPARISON_FUNC_NONE};
    return D3D12_GRAPHICS_PIPELINE_STATE_DESC{
        .pRootSignature = nullptr,
        .VS = {},
        .PS = {},
        .DS = {},
        .HS = {},
        .GS = {},
        .StreamOutput = {},
        .BlendState = {.AlphaToCoverageEnable = FALSE,
                       .IndependentBlendEnable = FALSE,
                       .RenderTarget = {kBlend, kBlend, kBlend, kBlend, kBlend, kBlend, kBlend,
                                        kBlend}},
        .SampleMask = 0,
        .RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID,
                            .CullMode = D3D12_CULL_MODE_NONE,
                            .FrontCounterClockwise = FALSE,
                            .DepthBias = 0,
                            .DepthBiasClamp = 0.0f,
                            .SlopeScaledDepthBias = 0.0f,
                            .DepthClipEnable = FALSE,
                            .MultisampleEnable = FALSE,
                            .AntialiasedLineEnable = FALSE,
                            .ForcedSampleCount = 0,
                            .ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF},
        .DepthStencilState = {.DepthEnable = FALSE,
                              .DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO,
                              .DepthFunc = D3D12_COMPARISON_FUNC_NONE,
                              .StencilEnable = FALSE,
                              .StencilReadMask = 0,
                              .StencilWriteMask = 0,
                              .FrontFace = kStencil,
                              .BackFace = kStencil},
        .InputLayout = {},
        .IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED,
        .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED,
        .NumRenderTargets = 0,
        .RTVFormats = {},
        .DSVFormat = DXGI_FORMAT_UNKNOWN,
        .SampleDesc = {.Count = 0, .Quality = 0},
        .NodeMask = 0,
        .CachedPSO = {},
        .Flags = D3D12_PIPELINE_STATE_FLAG_NONE};
  }

  /** A pipeline that writes the vertices of the last shader to stream output 0. */
  ComPtr<ID3D12PipelineState> CreatePatchPipeline(std::span<const rex::u8> domain_shader,
                                                  rex::u32 interpolator_count,
                                                  const WARPPatchDraw& draw) {
    std::vector<D3D12_SO_DECLARATION_ENTRY> entries = {{0, "SV_Position", 0, 0, 4, 0}};
    for (rex::u32 i = 0; i < interpolator_count; ++i) {
      entries.push_back({0, "TEXCOORD", i, 0, 4, 0});
    }
    const UINT stride = static_cast<UINT>(sizeof(Float4) * entries.size());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = GraphicsPipelineDesc();
    desc.pRootSignature = root_signature_.Get();
    desc.VS = draw.vertex_shader;
    desc.HS = draw.hull_shader;
    desc.GS = draw.geometry_shader;
    desc.DS = {domain_shader.data(), domain_shader.size()};
    desc.StreamOutput = {entries.data(), static_cast<UINT>(entries.size()), &stride, 1,
                         D3D12_SO_NO_RASTERIZED_STREAM};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.PrimitiveTopologyType = draw.topology_type;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    REQUIRE(SUCCEEDED(device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))));
    return pipeline;
  }

  /** Only the view that SetSharedMemory was for is not null. */
  void WriteSharedMemoryViews(ID3D12DescriptorHeap* heap) const {
    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap->GetCPUDescriptorHandleForHeapStart();
    const rex::u32 increment =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    srv.Buffer.NumElements = shared_memory_dwords_;
    device_->CreateShaderResourceView(shared_memory_unordered_ ? nullptr : shared_memory_.Get(),
                                      &srv, start);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    uav.Buffer.NumElements = shared_memory_unordered_ ? shared_memory_dwords_ : 0;
    device_->CreateUnorderedAccessView(shared_memory_unordered_ ? shared_memory_.Get() : nullptr,
                                       nullptr, &uav, {start.ptr + increment});
  }

  void WriteEDRAMView(ID3D12DescriptorHeap* heap, ID3D12Resource* edram, rex::u32 size) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = edram ? static_cast<UINT>(size / sizeof(rex::u32)) : 1;
    const SIZE_T offset = SIZE_T{kEDRAMDescriptor} * device_->GetDescriptorHandleIncrementSize(
                                                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device_->CreateUnorderedAccessView(edram, nullptr, &uav,
                                       {heap->GetCPUDescriptorHandleForHeapStart().ptr + offset});
  }

  void CreateTexture(const WARPTexture& texture, ID3D12GraphicsCommandList* list,
                     ID3D12DescriptorHeap* views, ID3D12DescriptorHeap* samplers,
                     ComPtr<ID3D12Resource>& resource, ComPtr<ID3D12Resource>& upload) {
    using rex::u32;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension =
        texture.is_3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = texture.width;
    desc.Height = texture.height;
    desc.DepthOrArraySize = static_cast<UINT16>(texture.depth_or_array_size);
    desc.MipLevels = static_cast<UINT16>(texture.mip_count);
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.SampleDesc.Count = 1;
    resource = CreateResource(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    const u32 layer_count = texture.is_3d ? 1 : texture.depth_or_array_size;
    const u32 subresource_count = texture.mip_count * layer_count;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subresource_count);
    rex::u64 size = 0;
    device_->GetCopyableFootprints(&desc, 0, subresource_count, 0, footprints.data(), nullptr,
                                   nullptr, &size);
    upload = CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    for (u32 subresource = 0; subresource < subresource_count; ++subresource) {
      const u32 mip = subresource % texture.mip_count;
      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint = footprints[subresource];
      for (u32 z = 0; z < footprint.Footprint.Depth; ++z) {
        for (u32 y = 0; y < footprint.Footprint.Height; ++y) {
          for (u32 x = 0; x < footprint.Footprint.Width; ++x) {
            const Float4 texel =
                texture.slice_texel
                    ? texture.slice_texel(mip, x, y, z + subresource / texture.mip_count)
                    : texture.texel(mip, x, y);
            std::memcpy(mapped + footprint.Offset +
                            size_t{footprint.Footprint.RowPitch} *
                                (size_t{footprint.Footprint.Height} * z + y) +
                            sizeof(texel) * x,
                        &texel, sizeof(texel));
          }
        }
      }
      D3D12_TEXTURE_COPY_LOCATION from = {};
      from.pResource = upload.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      from.PlacedFootprint = footprint;
      D3D12_TEXTURE_COPY_LOCATION to = {};
      to.pResource = resource.Get();
      to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      to.SubresourceIndex = subresource;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    upload->Unmap(0, nullptr);
    Transition(list, resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = desc.Format;
    view.Shader4ComponentMapping = texture.component_mapping;
    if (texture.is_3d) {
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      view.Texture3D.MipLevels = texture.mip_count;
    } else {
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      view.Texture2DArray.MipLevels = texture.mip_count;
      view.Texture2DArray.ArraySize = layer_count;
    }
    const SIZE_T offset = SIZE_T{kTextureDescriptor} * device_->GetDescriptorHandleIncrementSize(
                                                           D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device_->CreateShaderResourceView(resource.Get(), &view,
                                      {views->GetCPUDescriptorHandleForHeapStart().ptr + offset});
    const auto filter_type = [](bool linear) {
      return linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    };
    const D3D12_SAMPLER_DESC sampler = {
        .Filter = D3D12_ENCODE_BASIC_FILTER(
            filter_type(texture.linear_min.value_or(texture.linear)), filter_type(texture.linear),
            filter_type(texture.linear_mips.value_or(texture.linear)),
            D3D12_FILTER_REDUCTION_TYPE_STANDARD),
        .AddressU = texture.address_u,
        .AddressV = texture.address_v,
        .AddressW = texture.address_w,
        .MipLODBias = 0.0f,
        .MaxAnisotropy = 1,
        .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
        .BorderColor = {texture.border_color[0], texture.border_color[1], texture.border_color[2],
                        texture.border_color[3]},
        .MinLOD = texture.min_lod,
        .MaxLOD = texture.max_lod};
    device_->CreateSampler(&sampler, samplers->GetCPUDescriptorHandleForHeapStart());
  }

  PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize_ = nullptr;
  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12Resource> shared_memory_;
  rex::u32 shared_memory_dwords_ = 0;
  bool shared_memory_unordered_ = false;
  std::vector<rex::u32> loop_constants_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12Fence> fence_;
  rex::u64 fence_value_ = 0;
  ComPtr<ID3D12RootSignature> root_signature_;
  ComPtr<ID3D12RootSignature> compute_root_signature_;
  ComPtr<ID3D12PipelineState> compute_pipeline_;
  std::vector<rex::u8> compute_shader_;
  rex::u32 compute_b0_constant_count_ = 0;
  rex::u32 compute_source_count_ = 0;
};

}  // namespace rex::test

/** Declares a WARPDevice, skipping the test on hosts without one. */
#define REQUIRE_WARP(device)                \
  rex::test::WARPDevice(device);            \
  if (!(device).IsAvailable()) {            \
    SKIP("no software Direct3D 12 device"); \
  }
