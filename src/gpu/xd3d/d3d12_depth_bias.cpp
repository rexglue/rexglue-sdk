/**
 * @file        gpu/xd3d/d3d12_depth_bias.cpp
 * @brief       Pipelines with a depth bias on drivers without dynamic depth bias
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/d3d12_depth_bias.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

#include <d3d12.h>

namespace rex::gpu::xd3d {

namespace {

// The place of ID3D12Device2::CreatePipelineState in the function table, after the functions of
// IUnknown, ID3D12Object, ID3D12Device and ID3D12Device1.
constexpr size_t kCreatePipelineState = 47;

using CreatePipelineStateFunction = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

constinit void** g_entry = nullptr;  // null without a filter
constinit std::atomic<CreatePipelineStateFunction> g_create_pipeline_state{nullptr};

template <typename T>
struct alignas(void*) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
  T value;
};

// 0 for an unknown type.
size_t GetSubobjectSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type) {
  switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
      return sizeof(Subobject<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
      return sizeof(Subobject<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
      return sizeof(Subobject<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
      return sizeof(Subobject<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
      return sizeof(Subobject<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
      return sizeof(Subobject<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:
      return sizeof(Subobject<D3D12_RASTERIZER_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:
      return sizeof(Subobject<D3D12_RASTERIZER_DESC2>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
      return sizeof(Subobject<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
      return sizeof(Subobject<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
      return sizeof(Subobject<D3D12_DEPTH_STENCIL_DESC2>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
      return sizeof(Subobject<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
      return sizeof(Subobject<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
      return sizeof(Subobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
      return sizeof(Subobject<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
      return sizeof(Subobject<DXGI_FORMAT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
      return sizeof(Subobject<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
      return sizeof(Subobject<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
      return sizeof(Subobject<D3D12_PIPELINE_STATE_FLAGS>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
      return sizeof(Subobject<D3D12_VIEW_INSTANCING_DESC>);
    default:
      return 0;
  }
}

void RemoveDynamicDepthBias(std::vector<std::byte>& stream) {
  for (size_t offset = 0;
       offset + sizeof(Subobject<D3D12_PIPELINE_STATE_FLAGS>) <= stream.size();) {
    Subobject<D3D12_PIPELINE_STATE_FLAGS> flags{};
    std::memcpy(&flags, &stream[offset], sizeof(flags));
    if (flags.type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
      flags.value &= ~D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
      std::memcpy(&stream[offset], &flags, sizeof(flags));
      return;
    }
    const size_t size = GetSubobjectSize(flags.type);
    if (size == 0) {
      return;
    }
    offset += size;
  }
}

HRESULT STDMETHODCALLTYPE CreateFilteredPipelineState(ID3D12Device2* device,
                                                      const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                      REFIID iid, void** pipeline) {
  const CreatePipelineStateFunction create =
      g_create_pipeline_state.load(std::memory_order_acquire);
  if (desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr) {
    return create(device, desc, iid, pipeline);
  }
  const auto* const first = static_cast<const std::byte*>(desc->pPipelineStateSubobjectStream);
  std::vector<std::byte> stream(first, first + desc->SizeInBytes);
  RemoveDynamicDepthBias(stream);
  const D3D12_PIPELINE_STATE_STREAM_DESC filtered{.SizeInBytes = stream.size(),
                                                  .pPipelineStateSubobjectStream = stream.data()};
  return create(device, &filtered, iid, pipeline);
}

// The table is in read only memory of the Direct3D runtime.
bool WriteEntry(void** entry, void* function) {
  void* const memory = static_cast<void*>(entry);
  DWORD protection = 0;
  if (VirtualProtect(memory, sizeof(function), PAGE_READWRITE, &protection) == FALSE) {
    return false;
  }
  InterlockedExchangePointer(entry, function);
  VirtualProtect(memory, sizeof(function), protection, &protection);
  return true;
}

}  // namespace

bool InstallDepthBiasFilter(ID3D12Device& device) {
  RemoveDepthBiasFilter();
  ID3D12Device2* pipeline_device = nullptr;
  if (FAILED(device.QueryInterface(IID_PPV_ARGS(&pipeline_device)))) {
    return false;
  }
  void** const entry = *reinterpret_cast<void***>(pipeline_device) + kCreatePipelineState;
  pipeline_device->Release();
  g_create_pipeline_state.store(reinterpret_cast<CreatePipelineStateFunction>(*entry),
                                std::memory_order_release);
  if (!WriteEntry(entry, reinterpret_cast<void*>(&CreateFilteredPipelineState))) {
    return false;
  }
  g_entry = entry;
  return true;
}

void RemoveDepthBiasFilter() {
  if (g_entry != nullptr) {
    WriteEntry(g_entry, reinterpret_cast<void*>(g_create_pipeline_state.load()));
    g_entry = nullptr;
  }
}

}  // namespace rex::gpu::xd3d
