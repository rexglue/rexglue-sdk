/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#include <rex/assert.h>
#include "gpu/xenos/d3d12/command_processor.h"
#include "gpu/xenos/d3d12/deferred_command_list.h"
#include "gpu/xenos/d3d12/primitive_processor.h"
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include "gpu/xenos/host/d3d12/d3d12_provider.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"

namespace rex::gpu::d3d12 {

D3D12PrimitiveProcessor::~D3D12PrimitiveProcessor() {
  Shutdown(true);
}

bool D3D12PrimitiveProcessor::Initialize() {
  if (!InitializeCommon(true, false, false, true, true, true,
                        command_processor_.GetXenosSettings().tessellate_lines.Get())) {
    Shutdown();
    return false;
  }
  frame_index_buffer_pool_ = std::make_unique<gpu::d3d12::D3D12UploadBufferPool>(
      command_processor_.GetD3D12Provider(),
      std::max(static_cast<size_t>(kMinRequiredConvertedIndexBufferSize),
               gpu::GraphicsUploadBufferPool::kDefaultPageSize));
  return true;
}

void D3D12PrimitiveProcessor::Shutdown(bool from_destructor) {
  frame_index_buffers_.clear();
  frame_index_buffer_pool_.reset();
  builtin_index_buffer_upload_.Reset();
  builtin_index_buffer_gpu_address_ = 0;
  builtin_index_buffer_.Reset();
  if (!from_destructor) {
    ShutdownCommon();
  }
}

void D3D12PrimitiveProcessor::CompletedSubmissionUpdated() {
  if (builtin_index_buffer_upload_ &&
      command_processor_.GetCompletedSubmission() >= builtin_index_buffer_upload_submission_) {
    builtin_index_buffer_upload_.Reset();
  }
}

void D3D12PrimitiveProcessor::BeginSubmission() {
  REX_PROFILE_SCOPE("gpu");
  if (builtin_index_buffer_upload_ && builtin_index_buffer_upload_submission_ == UINT64_MAX) {
    command_processor_.GetDeferredCommandList().D3DCopyResource(builtin_index_buffer_.Get(),
                                                                builtin_index_buffer_upload_.Get());
    command_processor_.PushTransitionBarrier(builtin_index_buffer_.Get(),
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             D3D12_RESOURCE_STATE_INDEX_BUFFER);
    builtin_index_buffer_upload_submission_ = command_processor_.GetCurrentSubmission();
  }
}

void D3D12PrimitiveProcessor::BeginFrame() {
  REX_PROFILE_SCOPE("gpu");
  frame_index_buffer_pool_->Reclaim(command_processor_.GetCompletedFrame());
}

void D3D12PrimitiveProcessor::EndFrame() {
  REX_PROFILE_SCOPE("gpu");
  ClearPerFrameCache();
  frame_index_buffers_.clear();
}

bool D3D12PrimitiveProcessor::InitializeBuiltinIndexBuffer(
    size_t size_bytes, std::function<void(void*)> fill_callback) {
  REX_ASSERT(size_bytes != 0);
  REX_ASSERT(builtin_index_buffer_ == nullptr);
  REX_ASSERT(builtin_index_buffer_upload_ == nullptr);

  const gpu::d3d12::D3D12Provider& provider = command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  D3D12_RESOURCE_DESC resource_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(resource_desc, static_cast<UINT64>(size_bytes),
                                              D3D12_RESOURCE_FLAG_NONE);
  Microsoft::WRL::ComPtr<ID3D12Resource> draw_resource;
  if (FAILED(device->CreateCommittedResource(
          &gpu::d3d12::objects::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
          &resource_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&draw_resource)))) {
    REXGPU_FAIL(false,
                "D3D12 primitive processor: Failed to create the built-in index "
                "buffer GPU resource with {} bytes",
                size_bytes);
  }
  Microsoft::WRL::ComPtr<ID3D12Resource> upload_resource;
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesUpload,
                                             provider.GetHeapFlagCreateNotZeroed(), &resource_desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&upload_resource)))) {
    REXGPU_FAIL(false,
                "D3D12 primitive processor: Failed to create the built-in index "
                "buffer upload resource with {} bytes",
                size_bytes);
  }

  D3D12_RANGE upload_read_range = {};
  void* mapping;
  if (FAILED(upload_resource->Map(0, &upload_read_range, &mapping))) {
    REXGPU_FAIL(false,
                "D3D12 primitive processor: Failed to map the built-in index buffer "
                "upload resource with {} bytes",
                size_bytes);
  }
  fill_callback(reinterpret_cast<u16*>(mapping));
  upload_resource->Unmap(0, nullptr);

  builtin_index_buffer_ = std::move(draw_resource);
  builtin_index_buffer_gpu_address_ = builtin_index_buffer_->GetGPUVirtualAddress();
  builtin_index_buffer_upload_ = std::move(upload_resource);
  builtin_index_buffer_upload_submission_ = UINT64_MAX;
  return true;
}

void* D3D12PrimitiveProcessor::RequestHostConvertedIndexBufferForCurrentFrame(
    xenos::IndexFormat format, u32 index_count, bool coalign_for_simd,
    u32 coalignment_original_address, size_t& driver_handle_out) {
  REX_PROFILE_SCOPE("gpu");
  size_t index_size = format == xenos::IndexFormat::kInt16 ? sizeof(u16) : sizeof(u32);
  D3D12_GPU_VIRTUAL_ADDRESS gpu_address;
  u8* mapping = frame_index_buffer_pool_->Request(
      command_processor_.GetCurrentFrame(),
      index_size * index_count + (coalign_for_simd ? REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE : 0),
      index_size, nullptr, nullptr, &gpu_address);
  if (!mapping) {
    return nullptr;
  }
  if (coalign_for_simd) {
    ptrdiff_t coalignment_offset = GetSIMDCoalignmentOffset(mapping, coalignment_original_address);
    mapping += coalignment_offset;
    gpu_address = static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(gpu_address + coalignment_offset);
  }
  driver_handle_out = frame_index_buffers_.size();
  frame_index_buffers_.push_back(gpu_address);
  return mapping;
}

}  // namespace rex::gpu::d3d12
