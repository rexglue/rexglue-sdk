/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <bit>
#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <sstream>
#include <utility>

#include <rex/bit.h>
#include <rex/math.h>
#include <rex/assert.h>
#include <rex/platform/perf.h>
#include "gpu/xenos/d3d12/command_processor.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/zero_copy_policy.h"
#include "gpu/xenos/xenos_counters.h"
#include "gpu/xenos/d3d12/d3d12_xenos_graphics_driver.h"
#include "gpu/xenos/d3d12/shader.h"
#include "gpu/xenos/d3d12/tessellation.h"
#include <rex/title.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/guest_pixel_snap.h"
#include "gpu/xenos/host_render_target_unorm.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/texture/resolve_downscale.h"
#include "gpu/xenos/occlusion_samples.h"
#include "gpu/xenos/texture_fetch_2d_as_3d.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/logging/log_category.h>
#include <rex/memory/endian.h>
#include "gpu/xenos/host/d3d12/d3d12_presenter.h"
#include "gpu/xenos/host/present_policy.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"
#include "gpu/xenos/debug_markers.h"
#include "gpu/xenos/host/renderdoc_api.h"

namespace rex::gpu::d3d12 {

namespace shaders {
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_pwl_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_pwl_fxaa_luma_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_table_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_table_fxaa_luma_cs.h"
#include "../shaders/bytecode/d3d12_5_1/fxaa_cs.h"
#include "../shaders/bytecode/d3d12_5_1/fxaa_extreme_cs.h"
#include "../shaders/bytecode/d3d12_5_1/resolve_downscale_cs.h"
}  // namespace shaders

D3D12CommandProcessor::D3D12CommandProcessor(D3D12XenosGraphicsDriver* graphics_system,
                                             const TitleInfo& info, IPhysicalMemory& memory,
                                             IPhysicalWriteWatch& watch,
                                             IGuestInterrupts& interrupts)
    : CommandProcessor(graphics_system, info, memory, watch, interrupts),
      deferred_command_list_(*this) {
  driver_readback_memexport_ = &GetD3D12Settings().readback_memexport;
}
D3D12CommandProcessor::~D3D12CommandProcessor() = default;

const D3D12Settings& D3D12CommandProcessor::GetD3D12Settings() const {
  return static_cast<const D3D12XenosGraphicsDriver*>(graphics_system_)->GetD3D12Settings();
}

namespace {

bool IsGPUDebugMarkersEnabled(const D3D12Settings& settings) {
  static bool cached = false;
  static bool result = false;
  if (!cached) {
    cached = true;
    if (settings.debug_markers.Get()) {
      result = true;
      REXGPU_INFO("GPU debug markers enabled via CVar");
    } else {
      auto renderdoc_api = rex::gpu::RenderDocAPI::CreateIfConnected();
      if (renderdoc_api) {
        result = true;
        REXGPU_INFO("GPU debug markers auto-enabled (RenderDoc detected)");
      }
    }
  }
  return result;
}

}  // namespace

void D3D12CommandProcessor::UpdateDebugMarkersEnabled() {
  debug_markers_enabled_ = IsGPUDebugMarkersEnabled(GetD3D12Settings());
}

void D3D12CommandProcessor::PushDebugMarker(const char* format, ...) {
  if (!debug_markers_enabled_) {
    return;
  }
  char label[256];
  va_list args;
  va_start(args, format);
  vsnprintf(label, sizeof(label), format, args);
  va_end(args);
  deferred_command_list_.BeginDebugMarker(label);
}

void D3D12CommandProcessor::PopDebugMarker() {
  if (!debug_markers_enabled_) {
    return;
  }
  deferred_command_list_.EndDebugMarker();
}

void D3D12CommandProcessor::InsertDebugMarker(const char* format, ...) {
  if (!debug_markers_enabled_) {
    return;
  }
  char label[256];
  va_list args;
  va_start(args, format);
  vsnprintf(label, sizeof(label), format, args);
  va_end(args);
  deferred_command_list_.InsertDebugMarker(label);
}

void D3D12CommandProcessor::ClearCaches() {
  CommandProcessor::ClearCaches();
  InvalidateAllVertexBufferResidency();
  cache_clear_requested_ = true;
}

void D3D12CommandProcessor::InvalidateGPUMemory() {
  if (shared_memory_) {
    shared_memory_->InvalidateAllPages();
  }
}

void D3D12CommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                    u32 title_id, bool blocking) {
  CommandProcessor::InitializeShaderStorage(cache_root, title_id, blocking);
  pipeline_cache_->InitializeShaderStorage(cache_root, title_id, blocking);
}

class D3D12CommandProcessor::ZpdHost {
 public:
  explicit ZpdHost(D3D12CommandProcessor& command_processor,
                   xenos::DepthSampleCounts* sample_counts = nullptr, u32 address = 0)
      : cp_(command_processor), sample_counts_(sample_counts), address_(address) {}

  bool BeginSubmission() { return cp_.BeginSubmission(true); }

  bool OpenSegment(u32& host_index) {
    if (!cp_.submission_open_) {
      return false;
    }
    if (!cp_.AcquireHostOcclusionQuery(host_index)) {
      return false;
    }
    cp_.BeginZpdHostQuery(host_index);
    return true;
  }

  void EndSegment(u32 host_index, bool keep) { cp_.EndZpdHostQuery(host_index, keep); }

  bool Resolve(std::span<const u32> host_indices, u64& host_samples) {
    if (!cp_.EndSubmission(false)) {
      return false;
    }
    u64 last_submission = cp_.submission_current_ ? cp_.submission_current_ - 1 : 0;
    cp_.CheckSubmissionFence(last_submission);
    if (cp_.submission_completed_ < last_submission || !cp_.occlusion_query_readback_mapping_) {
      return false;
    }
    host_samples = 0;
    for (u32 host_index : host_indices) {
      host_samples += std::min(cp_.GetZpdHostQueryResult(host_index), ~host_samples);
    }
    return true;
  }

  bool RetireLater(std::span<const u32> host_indices) {
    if (!sample_counts_ || !cp_.GetXenosSettings().zpd_async_retire.Get()) {
      return false;
    }
    ZpdRetire retire;
    retire.host_indices.assign(host_indices.begin(), host_indices.end());
    retire.address = address_;
    retire.scale_x = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleX() : 1;
    retire.scale_y = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleY() : 1;
    retire.sequence = cp_.zpd_report_retires_.Add(address_);
    cp_.zpd_query_slots_.MarkPending(host_indices);
    // The END marker stays in the report until the result is written.
    cp_.RunOnGpuCompletion([cp = &cp_, retire = std::move(retire)](bool completed) {
      cp->RetireZpdResult(retire, completed);
    });
    return true;
  }

  bool ResolveLater(std::span<const u32> host_indices, u64 ticket) {
    if (!cp_.GetXenosSettings().zpd_async_retire.Get()) {
      return false;
    }
    ZpdRetire retire;
    retire.host_indices.assign(host_indices.begin(), host_indices.end());
    retire.scale_x = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleX() : 1;
    retire.scale_y = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleY() : 1;
    retire.running_ticket = ticket;
    cp_.zpd_query_slots_.MarkPending(host_indices);
    cp_.RunOnGpuCompletion([cp = &cp_, retire = std::move(retire)](bool completed) {
      cp->RetireZpdResult(retire, completed);
    });
    return true;
  }

  u32 NormalizeSamples(u64 host_samples) const {
    u32 scale_x = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleX() : 1;
    u32 scale_y = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleY() : 1;
    return NormalizeOcclusionSamples(host_samples, scale_x, scale_y);
  }

  u32 FakeSamples() const {
    const i32 fake_sample_count = cp_.GetXenosSettings().query_occlusion_fake_sample_count.Get();
    return fake_sample_count > 0 ? static_cast<u32>(fake_sample_count) : 0;
  }

  void WriteReport(u32 address, u32 samples, bool is_end) {
    cp_.zpd_report_retires_.Supersede(address);
    auto* sample_counts = GetPhysicalForWrite<xenos::DepthSampleCounts>(
        cp_.physical_memory_, address, sizeof(xenos::DepthSampleCounts));
    if (is_end) {
      cp_.WriteGuestOcclusionResult(sample_counts, samples);
    } else if (sample_counts) {
      WriteSampleCounts(*sample_counts, samples);
    }
  }

  void WriteReportFallback(u32 address, bool is_end) {
    cp_.zpd_report_retires_.Supersede(address);
    auto* sample_counts = GetPhysicalForWrite<xenos::DepthSampleCounts>(
        cp_.physical_memory_, address, sizeof(xenos::DepthSampleCounts));
    if (sample_counts) {
      cp_.WriteFakeSampleCounts(*sample_counts, is_end);
    }
  }

  void WriteZero() {
    if (sample_counts_) {
      cp_.zpd_report_retires_.Supersede(address_);
      WriteSampleCounts(*sample_counts_, 0);
    }
  }

  void WriteFake() {
    if (sample_counts_) {
      cp_.zpd_report_retires_.Supersede(address_);
      cp_.WriteFakeSampleCounts(*sample_counts_, true);
    }
  }

  void WriteResult(u64 host_samples) {
    u32 scale_x = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleX() : 1;
    u32 scale_y = cp_.texture_cache_ ? cp_.texture_cache_->GetDrawResolutionScaleY() : 1;
    cp_.zpd_report_retires_.Supersede(address_);
    cp_.WriteGuestOcclusionResult(sample_counts_,
                                  NormalizeOcclusionSamples(host_samples, scale_x, scale_y));
  }

  void OnDisabled(ZpdQueryLifecycle::DisableReason reason) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Host occlusion queries are off for the session after a {} "
        "failure, using fake sample counts",
        ZpdQueryLifecycle::GetDisableReasonName(reason));
  }

 private:
  D3D12CommandProcessor& cp_;
  xenos::DepthSampleCounts* sample_counts_;
  u32 address_;
};

bool D3D12CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                               u32 packet, u32 count) {
  // A survey cannot overlap the occlusion query this event may begin.
  if (GetXenosSettings().occlusion_query_enable.Get() && occlusion_query_resources_available_) {
    InterruptVizSurvey();
  }
  if (GetXenosSettings().zpd_query_lifecycle.Get()) {
    return ExecuteZpdLifecycleEvent(reader, count);
  }
  // The ZPD model switches here, on the command processor thread.
  AbandonZpdLifecycleQuery(true);
  // Results the lifecycle deferred land before this model writes reports directly.
  AwaitGpuCompletionsBeforeGuestWrite();

  if (!GetXenosSettings().occlusion_query_enable.Get() || !occlusion_query_resources_available_) {
    return CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
  }

  REX_ASSERT(count == 1);
  u32 initiator = reader->ReadAndSwap<u32>();
  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);

  u32 sample_count_addr =
      register_file_->values[std::to_underlying(xenos::Register::RB_SAMPLE_COUNT_ADDR)];
  auto* sample_counts = GetPhysicalForWrite<xenos::DepthSampleCounts>(
      physical_memory_, sample_count_addr, sizeof(xenos::DepthSampleCounts));
  if (!sample_counts) {
    DisableHostOcclusionQueries();
    return true;
  }

  auto write_fallback_result = [this, sample_counts]() -> bool {
    auto fake_sample_count = GetXenosSettings().query_occlusion_fake_sample_count.Get();
    if (fake_sample_count < 0) {
      return true;
    }
    bool is_end_via_z_pass =
        sample_counts->ZPass_A == kQueryFinished || sample_counts->ZPass_B == kQueryFinished;
    bool is_end_via_z_fail =
        sample_counts->ZFail_A == kQueryFinished || sample_counts->ZFail_B == kQueryFinished;
    WriteSampleCounts(*sample_counts, is_end_via_z_pass || is_end_via_z_fail
                                          ? static_cast<u32>(fake_sample_count)
                                          : 0);
    return true;
  };

  bool is_end_via_z_pass =
      sample_counts->ZPass_A == kQueryFinished || sample_counts->ZPass_B == kQueryFinished;
  bool is_end_via_z_fail =
      sample_counts->ZFail_A == kQueryFinished || sample_counts->ZFail_B == kQueryFinished;
  bool is_end = is_end_via_z_pass || is_end_via_z_fail;

  if (!is_end) {
    if (active_occlusion_query_.valid &&
        active_occlusion_query_.sample_count_address != sample_count_addr) {
      DisableHostOcclusionQueries();
      return write_fallback_result();
    }
    if (!BeginGuestOcclusionQuery(sample_count_addr)) {
      return write_fallback_result();
    }
    return true;
  }

  if (!active_occlusion_query_.valid ||
      active_occlusion_query_.sample_count_address != sample_count_addr) {
    DisableHostOcclusionQueries();
    return write_fallback_result();
  }

  if (!EndGuestOcclusionQuery(sample_counts)) {
    return write_fallback_result();
  }

  return true;
}

bool D3D12CommandProcessor::PushTransitionBarrier(ID3D12Resource* resource,
                                                  D3D12_RESOURCE_STATES old_state,
                                                  D3D12_RESOURCE_STATES new_state,
                                                  UINT subresource) {
  if (old_state == new_state) {
    return false;
  }
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = subresource;
  barrier.Transition.StateBefore = old_state;
  barrier.Transition.StateAfter = new_state;
  barriers_.push_back(barrier);
  return true;
}

void D3D12CommandProcessor::PushAliasingBarrier(ID3D12Resource* old_resource,
                                                ID3D12Resource* new_resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Aliasing.pResourceBefore = old_resource;
  barrier.Aliasing.pResourceAfter = new_resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::PushUAVBarrier(ID3D12Resource* resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.UAV.pResource = resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::SubmitBarriers() {
  UINT barrier_count = static_cast<UINT>(barriers_.size());
  if (barrier_count != 0) {
    deferred_command_list_.D3DResourceBarrier(barrier_count, barriers_.data());
    barriers_.clear();
  }
}

ID3D12RootSignature* D3D12CommandProcessor::GetRootSignature(const DXBCShader* vertex_shader,
                                                             const DXBCShader* pixel_shader,
                                                             bool tessellated) {
  if (bindless_resources_used_) {
    return tessellated ? root_signature_bindless_ds_ : root_signature_bindless_vs_;
  }

  D3D12_SHADER_VISIBILITY vertex_visibility =
      tessellated ? D3D12_SHADER_VISIBILITY_DOMAIN : D3D12_SHADER_VISIBILITY_VERTEX;

  // A placeholder for an async pipeline may pass shaders another thread is still translating.
  u32 texture_count_vertex = vertex_shader->GetPublishedTextureBindingCount();
  u32 sampler_count_vertex = vertex_shader->GetPublishedSamplerBindingCount();
  u32 texture_count_pixel = pixel_shader ? pixel_shader->GetPublishedTextureBindingCount() : 0;
  u32 sampler_count_pixel = pixel_shader ? pixel_shader->GetPublishedSamplerBindingCount() : 0;

  // Pixel texture and sampler counts go in the lower bits as they change often.
  u32 index = 0;
  u32 index_offset = 0;
  index |= texture_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= texture_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= static_cast<u32>(vertex_visibility == D3D12_SHADER_VISIBILITY_DOMAIN) << index_offset;
  ++index_offset;
  REX_ASSERT(index_offset <= 32);

  // Creation threads of the pipeline cache look up root signatures too.
  std::lock_guard<std::mutex> lock(root_signatures_bindful_mutex_);
  auto it = root_signatures_bindful_.find(index);
  if (it != root_signatures_bindful_.end()) {
    return it->second;
  }

  D3D12_ROOT_SIGNATURE_DESC desc;
  D3D12_ROOT_PARAMETER parameters[kRootParameterBindfulCountMax];
  desc.NumParameters = kRootParameterBindfulCountBase;
  desc.pParameters = parameters;
  desc.NumStaticSamplers = 0;
  desc.pStaticSamplers = nullptr;
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

  {
    auto& parameter = parameters[kRootParameterBindfulFetchConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFetchConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  {
    auto& parameter = parameters[kRootParameterBindfulFloatConstantsVertex];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = vertex_visibility;
  }

  {
    auto& parameter = parameters[kRootParameterBindfulFloatConstantsPixel];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  }

  {
    auto& parameter = parameters[kRootParameterBindfulSystemConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  {
    auto& parameter = parameters[kRootParameterBindfulBoolLoopConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        std::to_underlying(DXBCShaderTranslator::CbufferRegister::kBoolLoopConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  D3D12_DESCRIPTOR_RANGE shared_memory_and_edram_ranges[4];
  {
    auto& parameter = parameters[kRootParameterBindfulSharedMemoryAndEDRAM];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 2;
    parameter.DescriptorTable.pDescriptorRanges = shared_memory_and_edram_ranges;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    shared_memory_and_edram_ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    shared_memory_and_edram_ranges[0].NumDescriptors = 1;
    shared_memory_and_edram_ranges[0].BaseShaderRegister =
        std::to_underlying(DXBCShaderTranslator::SRVMainRegister::kSharedMemory);
    shared_memory_and_edram_ranges[0].RegisterSpace =
        std::to_underlying(DXBCShaderTranslator::SRVSpace::kMain);
    shared_memory_and_edram_ranges[0].OffsetInDescriptorsFromTableStart = 0;
    shared_memory_and_edram_ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    shared_memory_and_edram_ranges[1].NumDescriptors = 1;
    shared_memory_and_edram_ranges[1].BaseShaderRegister =
        static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kSharedMemory);
    shared_memory_and_edram_ranges[1].RegisterSpace = 0;
    shared_memory_and_edram_ranges[1].OffsetInDescriptorsFromTableStart = 1;
    if (render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock) {
      ++parameter.DescriptorTable.NumDescriptorRanges;
      shared_memory_and_edram_ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      shared_memory_and_edram_ranges[2].NumDescriptors = 1;
      shared_memory_and_edram_ranges[2].BaseShaderRegister =
          static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kEDRAM);
      shared_memory_and_edram_ranges[2].RegisterSpace = 0;
      shared_memory_and_edram_ranges[2].OffsetInDescriptorsFromTableStart = 2;
    }
    if (IsZpdInterlockCounterUsed()) {
      ++parameter.DescriptorTable.NumDescriptorRanges;
      shared_memory_and_edram_ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      shared_memory_and_edram_ranges[3].NumDescriptors = 1;
      shared_memory_and_edram_ranges[3].BaseShaderRegister =
          static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kZpdCounter);
      shared_memory_and_edram_ranges[3].RegisterSpace = 0;
      shared_memory_and_edram_ranges[3].OffsetInDescriptorsFromTableStart = 3;
    }
  }

  D3D12_DESCRIPTOR_RANGE range_textures_pixel;
  if (texture_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_textures_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_pixel.NumDescriptors = texture_count_pixel;
    range_textures_pixel.BaseShaderRegister =
        std::to_underlying(DXBCShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_pixel.RegisterSpace = std::to_underlying(DXBCShaderTranslator::SRVSpace::kMain);
    range_textures_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  D3D12_DESCRIPTOR_RANGE range_samplers_pixel;
  if (sampler_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_samplers_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_pixel.NumDescriptors = sampler_count_pixel;
    range_samplers_pixel.BaseShaderRegister = 0;
    range_samplers_pixel.RegisterSpace = 0;
    range_samplers_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  D3D12_DESCRIPTOR_RANGE range_textures_vertex;
  if (texture_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_textures_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_vertex.NumDescriptors = texture_count_vertex;
    range_textures_vertex.BaseShaderRegister =
        std::to_underlying(DXBCShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_vertex.RegisterSpace = std::to_underlying(DXBCShaderTranslator::SRVSpace::kMain);
    range_textures_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  D3D12_DESCRIPTOR_RANGE range_samplers_vertex;
  if (sampler_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_samplers_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_vertex.NumDescriptors = sampler_count_vertex;
    range_samplers_vertex.BaseShaderRegister = 0;
    range_samplers_vertex.RegisterSpace = 0;
    range_samplers_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  ID3D12RootSignature* root_signature =
      gpu::d3d12::objects::CreateRootSignature(GetD3D12Provider(), desc);
  if (root_signature == nullptr) {
    REXGPU_FAIL(nullptr,
                "Failed to create a root signature with {} pixel textures, {} pixel "
                "samplers, {} vertex textures and {} vertex samplers",
                texture_count_pixel, sampler_count_pixel, texture_count_vertex,
                sampler_count_vertex);
  }
  root_signatures_bindful_.emplace(index, root_signature);
  return root_signature;
}

u32 D3D12CommandProcessor::GetRootBindfulExtraParameterIndices(
    const DXBCShader* vertex_shader, const DXBCShader* pixel_shader,
    RootBindfulExtraParameterIndices& indices_out) {
  u32 index = kRootParameterBindfulCountBase;
  if (pixel_shader && !pixel_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_pixel = index++;
  } else {
    indices_out.textures_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (pixel_shader && !pixel_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_pixel = index++;
  } else {
    indices_out.samplers_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_vertex = index++;
  } else {
    indices_out.textures_vertex = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_vertex = index++;
  } else {
    indices_out.samplers_vertex = RootBindfulExtraParameterIndices::kUnavailable;
  }
  return index;
}

u64 D3D12CommandProcessor::RequestViewBindfulDescriptors(
    u64 previous_heap_index, u32 count_for_partial_update, u32 count_for_full_update,
    D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out, D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  REX_ASSERT(!bindless_resources_used_);
  REX_ASSERT(submission_open_);
  u32 descriptor_index;
  u64 current_heap_index = view_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update, count_for_full_update,
      descriptor_index);
  if (current_heap_index == gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    return gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = view_bindful_heap_pool_->GetLastRequestHeap();
  if (view_bindful_heap_current_ != heap) {
    view_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapCPUStart(), descriptor_index);
  gpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapGPUStart(), descriptor_index);
  return current_heap_index;
}

u32 D3D12CommandProcessor::RequestPersistentViewBindlessDescriptor() {
  REX_ASSERT(bindless_resources_used_);
  if (view_bindless_heap_free_count_) {
    return view_bindless_heap_free_[--view_bindless_heap_free_count_];
  }
  if (view_bindless_heap_allocated_ >= kViewBindlessHeapSize) {
    return UINT32_MAX;
  }
  return view_bindless_heap_allocated_++;
}

void D3D12CommandProcessor::ReleaseViewBindlessDescriptorImmediately(
    u32 descriptor_index) noexcept {
  REX_ASSERT(bindless_resources_used_);
  view_bindless_heap_free_[view_bindless_heap_free_count_++] = descriptor_index;
}

bool D3D12CommandProcessor::RequestOneUseSingleViewDescriptors(
    u32 count, gpu::d3d12::objects::DescriptorCPUGPUHandlePair* handles_out) {
  REX_ASSERT(submission_open_);
  if (!count) {
    return true;
  }
  REX_ASSERT(handles_out != nullptr);
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  if (bindless_resources_used_) {
    // Bindless descriptors are freed when the GPU completes this submission.
    if (count >
        kViewBindlessHeapSize - view_bindless_heap_allocated_ + view_bindless_heap_free_count_) {
      return false;
    }
    for (u32 i = 0; i < count; ++i) {
      u32 descriptor_index;
      if (view_bindless_heap_free_count_) {
        descriptor_index = view_bindless_heap_free_[--view_bindless_heap_free_count_];
      } else {
        descriptor_index = view_bindless_heap_allocated_++;
      }
      view_bindless_one_use_descriptors_.push_back(
          std::make_pair(descriptor_index, submission_current_));
      handles_out[i] = std::make_pair(
          provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_, descriptor_index),
          provider.OffsetViewDescriptor(view_bindless_heap_gpu_start_, descriptor_index));
    }
  } else {
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle_start;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_start;
    if (RequestViewBindfulDescriptors(gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid, count,
                                      count, cpu_handle_start, gpu_handle_start) ==
        gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      return false;
    }
    for (u32 i = 0; i < count; ++i) {
      handles_out[i] = std::make_pair(provider.OffsetViewDescriptor(cpu_handle_start, i),
                                      provider.OffsetViewDescriptor(gpu_handle_start, i));
    }
  }
  return true;
}

gpu::d3d12::objects::DescriptorCPUGPUHandlePair
D3D12CommandProcessor::GetSystemBindlessViewHandlePair(SystemBindlessView view) const {
  REX_ASSERT(bindless_resources_used_);
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  return std::make_pair(
      provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_, static_cast<u32>(view)),
      provider.OffsetViewDescriptor(view_bindless_heap_gpu_start_, static_cast<u32>(view)));
}

gpu::d3d12::objects::DescriptorCPUGPUHandlePair
D3D12CommandProcessor::GetSharedMemoryUintPow2BindlessSRVHandlePair(
    u32 element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kSharedMemoryR32UintSRV;
      break;
    case 3:
      view = SystemBindlessView::kSharedMemoryR32G32UintSRV;
      break;
    case 4:
      view = SystemBindlessView::kSharedMemoryR32G32B32A32UintSRV;
      break;
    default:
      REX_UNHANDLED_CASE(element_size_bytes_pow2);
      view = SystemBindlessView::kSharedMemoryR32UintSRV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

gpu::d3d12::objects::DescriptorCPUGPUHandlePair
D3D12CommandProcessor::GetSharedMemoryUintPow2BindlessUAVHandlePair(
    u32 element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kSharedMemoryR32UintUAV;
      break;
    case 3:
      view = SystemBindlessView::kSharedMemoryR32G32UintUAV;
      break;
    case 4:
      view = SystemBindlessView::kSharedMemoryR32G32B32A32UintUAV;
      break;
    default:
      REX_UNHANDLED_CASE(element_size_bytes_pow2);
      view = SystemBindlessView::kSharedMemoryR32UintUAV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

gpu::d3d12::objects::DescriptorCPUGPUHandlePair
D3D12CommandProcessor::GetEDRAMUintPow2BindlessSRVHandlePair(u32 element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEDRAMR32UintSRV;
      break;
    case 3:
      view = SystemBindlessView::kEDRAMR32G32UintSRV;
      break;
    case 4:
      view = SystemBindlessView::kEDRAMR32G32B32A32UintSRV;
      break;
    default:
      REX_UNHANDLED_CASE(element_size_bytes_pow2);
      view = SystemBindlessView::kEDRAMR32UintSRV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

gpu::d3d12::objects::DescriptorCPUGPUHandlePair
D3D12CommandProcessor::GetEDRAMUintPow2BindlessUAVHandlePair(u32 element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEDRAMR32UintUAV;
      break;
    case 3:
      view = SystemBindlessView::kEDRAMR32G32UintUAV;
      break;
    case 4:
      view = SystemBindlessView::kEDRAMR32G32B32A32UintUAV;
      break;
    default:
      REX_UNHANDLED_CASE(element_size_bytes_pow2);
      view = SystemBindlessView::kEDRAMR32UintUAV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

u64 D3D12CommandProcessor::RequestSamplerBindfulDescriptors(
    u64 previous_heap_index, u32 count_for_partial_update, u32 count_for_full_update,
    D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out, D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  REX_ASSERT(!bindless_resources_used_);
  REX_ASSERT(submission_open_);
  u32 descriptor_index;
  u64 current_heap_index = sampler_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update, count_for_full_update,
      descriptor_index);
  if (current_heap_index == gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    return gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = sampler_bindful_heap_pool_->GetLastRequestHeap();
  if (sampler_bindful_heap_current_ != heap) {
    sampler_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapCPUStart(), descriptor_index);
  gpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapGPUStart(), descriptor_index);
  return current_heap_index;
}

ID3D12Resource* D3D12CommandProcessor::RequestScratchGPUBuffer(u32 size,
                                                               D3D12_RESOURCE_STATES state) {
  REX_ASSERT(submission_open_);
  REX_ASSERT(!scratch_buffer_used_);
  if (!submission_open_ || scratch_buffer_used_ || size == 0) {
    return nullptr;
  }

  if (size <= scratch_buffer_size_) {
    PushTransitionBarrier(scratch_buffer_, scratch_buffer_state_, state);
    scratch_buffer_state_ = state;
    scratch_buffer_used_ = true;
    return scratch_buffer_;
  }

  size = rex::RoundUpPow2(size, kScratchBufferSizeIncrement);

  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, size,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource* buffer;
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesDefault,
                                             provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
                                             state, nullptr, IID_PPV_ARGS(&buffer)))) {
    REXGPU_FAIL(nullptr, "Failed to create a {} MB scratch GPU buffer", size >> 20);
  }
  if (scratch_buffer_ != nullptr) {
    resources_for_deletion_.emplace_back(submission_current_, scratch_buffer_);
  }
  scratch_buffer_ = buffer;
  scratch_buffer_size_ = size;
  scratch_buffer_state_ = state;
  scratch_buffer_used_ = true;
  return scratch_buffer_;
}

void D3D12CommandProcessor::ReleaseScratchGPUBuffer(ID3D12Resource* buffer,
                                                    D3D12_RESOURCE_STATES new_state) {
  REX_ASSERT(submission_open_);
  REX_ASSERT(scratch_buffer_used_);
  scratch_buffer_used_ = false;
  if (buffer == scratch_buffer_) {
    scratch_buffer_state_ = new_state;
  }
}

void D3D12CommandProcessor::SetExternalPipeline(ID3D12PipelineState* pipeline) {
  if (current_external_pipeline_ != pipeline) {
    current_external_pipeline_ = pipeline;
    current_guest_pipeline_ = nullptr;
    deferred_command_list_.D3DSetPipelineState(pipeline);
    // The dynamic depth bias may not survive a pipeline without the flag.
    ff_depth_bias_update_needed_ = true;
  }
}

void D3D12CommandProcessor::SetExternalGraphicsRootSignature(ID3D12RootSignature* root_signature) {
  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }
  // Force invalidation, as this is a non guest root signature.
  current_graphics_root_up_to_date_ = 0;
}

void D3D12CommandProcessor::SetViewport(const D3D12_VIEWPORT& viewport) {
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftX != viewport.TopLeftX;
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftY != viewport.TopLeftY;
  ff_viewport_update_needed_ |= ff_viewport_.Width != viewport.Width;
  ff_viewport_update_needed_ |= ff_viewport_.Height != viewport.Height;
  ff_viewport_update_needed_ |= ff_viewport_.MinDepth != viewport.MinDepth;
  ff_viewport_update_needed_ |= ff_viewport_.MaxDepth != viewport.MaxDepth;
  if (ff_viewport_update_needed_) {
    ff_viewport_ = viewport;
    deferred_command_list_.D3DRSSetViewport(ff_viewport_);
    ff_viewport_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetScissorRect(const D3D12_RECT& scissor_rect) {
  ff_scissor_update_needed_ |= ff_scissor_.left != scissor_rect.left;
  ff_scissor_update_needed_ |= ff_scissor_.top != scissor_rect.top;
  ff_scissor_update_needed_ |= ff_scissor_.right != scissor_rect.right;
  ff_scissor_update_needed_ |= ff_scissor_.bottom != scissor_rect.bottom;
  if (ff_scissor_update_needed_) {
    ff_scissor_ = scissor_rect;
    deferred_command_list_.D3DRSSetScissorRect(ff_scissor_);
    ff_scissor_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetStencilReference(u32 stencil_ref) {
  ff_stencil_ref_update_needed_ |=
      ff_stencil_ref_ != stencil_ref || ff_stencil_ref_back_ != stencil_ref;
  if (ff_stencil_ref_update_needed_) {
    ff_stencil_ref_ = stencil_ref;
    ff_stencil_ref_back_ = stencil_ref;
    deferred_command_list_.D3DOMSetStencilRef(stencil_ref);
    ff_stencil_ref_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY primitive_topology) {
  if (primitive_topology_ != primitive_topology) {
    primitive_topology_ = primitive_topology;
    deferred_command_list_.D3DIASetPrimitiveTopology(primitive_topology);
  }
}

void D3D12CommandProcessor::UpdateSamplePositions(xenos::MSAASamples msaa_samples,
                                                  bool at_pixel_center) {
  if (!xenos_sample_positions_used_ && !at_pixel_center) {
    msaa_samples = xenos::MSAASamples::k1X;
  }
  if (current_sample_positions_ == msaa_samples &&
      current_sample_positions_at_pixel_center_ == at_pixel_center) {
    return;
  }
  // Barriers already pushed, such as depth decompression, use the old positions.
  SubmitBarriers();
  current_sample_positions_ = msaa_samples;
  current_sample_positions_at_pixel_center_ = at_pixel_center;
  i8 positions[4][2] = {};
  const u32 host_sample_count = draw_state::GetHostRenderTargetXenosSamplePositions(
      msaa_samples, render_target_cache_->IsMSAA2xSupported(), positions);
  D3D12_SAMPLE_POSITION sample_positions[4] = {};
  if (!host_sample_count) {
    deferred_command_list_.D3DSetSamplePositions(0, 0, sample_positions);
    return;
  }
  if (!at_pixel_center) {
    for (u32 i = 0; i < host_sample_count; ++i) {
      sample_positions[i].X = positions[i][0];
      sample_positions[i].Y = positions[i][1];
    }
  }
  deferred_command_list_.D3DSetSamplePositions(host_sample_count, 1, sample_positions);
}

std::string D3D12CommandProcessor::GetWindowTitleText() const {
  std::ostringstream title;
  title << "Direct3D 12";
  const u32 state = window_title_state_.load(std::memory_order_acquire);
  if (state & kWindowTitleStateValid) {
    switch (static_cast<RenderTargetCache::Path>(state & 0xFF)) {
      case RenderTargetCache::Path::kHostRenderTargets:
        title << " - RTV/DSV";
        break;
      case RenderTargetCache::Path::kPixelShaderInterlock:
        title << " - ROV";
        break;
      default:
        break;
    }
    const u32 draw_resolution_scale_x = (state >> 8) & 0xFF;
    const u32 draw_resolution_scale_y = (state >> 16) & 0xFF;
    if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
      title << ' ' << draw_resolution_scale_x << 'x' << draw_resolution_scale_y;
    }
  }
  return title.str();
}

bool D3D12CommandProcessor::SetupContext() {
  if (!CommandProcessor::SetupContext()) {
    REXGPU_FAIL(false, "Failed to initialize base command processor context");
  }
  InvalidateAllVertexBufferResidency();
  UpdateDebugMarkersEnabled();

  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  fence_completion_event_ = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  if (fence_completion_event_ == nullptr) {
    REXGPU_FAIL(false, "Failed to create the fence completion event");
  }
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&submission_fence_)))) {
    REXGPU_FAIL(false, "Failed to create the submission fence");
  }
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&queue_operations_since_submission_fence_)))) {
    REXGPU_FAIL(false,
                "Failed to create the fence for awaiting queue operations done since "
                "the latest submission");
  }

  ID3D12CommandAllocator* command_allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&command_allocator)))) {
    REXGPU_FAIL(false, "Failed to create a command allocator");
  }
  command_allocator_writable_first_ = new CommandAllocator;
  command_allocator_writable_first_->command_allocator = command_allocator;
  command_allocator_writable_first_->last_usage_submission = 0;
  command_allocator_writable_first_->next = nullptr;
  command_allocator_writable_last_ = command_allocator_writable_first_;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, command_allocator,
                                       nullptr, IID_PPV_ARGS(&command_list_)))) {
    REXGPU_FAIL(false, "Failed to create the graphics command list");
  }
  // Command lists are created open, so close it until a deferred submission.
  command_list_->Close();
  // Optional, added in Creators Update (SDK 10.0.15063.0).
  command_list_->QueryInterface(IID_PPV_ARGS(&command_list_1_));

  bindless_resources_used_ = GetD3D12Settings().bindless.Get() &&
                             provider.GetResourceBindingTier() >= D3D12_RESOURCE_BINDING_TIER_2;

  u32 draw_resolution_scale_x, draw_resolution_scale_y;
  bool draw_resolution_scale_not_clamped = TextureCache::GetConfigDrawResolutionScale(
      GetGraphicsDriver().GetResolutionScaleX(), GetGraphicsDriver().GetResolutionScaleY(),
      draw_resolution_scale_x, draw_resolution_scale_y);
  if (!D3D12TextureCache::ClampDrawResolutionScaleToMaxSupported(
          draw_resolution_scale_x, draw_resolution_scale_y, provider)) {
    draw_resolution_scale_not_clamped = false;
  }
  if (!draw_resolution_scale_not_clamped) {
    REXGPU_WARN(
        "The requested draw resolution scale is not supported by the device or "
        "the emulator, reducing to {}x{}",
        draw_resolution_scale_x, draw_resolution_scale_y);
  }

  shared_memory_ = std::make_unique<D3D12SharedMemory>(*this, physical_memory_, write_watch_);
  if (!shared_memory_->Initialize()) {
    REXGPU_FAIL(false, "Failed to initialize shared memory");
  }

  // The render target cache comes first, as the bindless root signature depends on ROV use.
  render_target_cache_ = std::make_unique<D3D12RenderTargetCache>(
      *register_file_, GetXenosSettings(), physical_memory_, draw_resolution_scale_x,
      draw_resolution_scale_y, *this, bindless_resources_used_);
  if (!render_target_cache_->Initialize()) {
    REXGPU_FAIL(false, "Failed to initialize the render target cache");
  }
  // The ROV draws count occlusion samples in their own counter slots.
  if (render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock &&
      GetXenosSettings().zpd_interlock_counter.Get() &&
      !zpd_counter_buffer_.Create(device, provider.GetHeapFlagCreateNotZeroed(),
                                  kMaxOcclusionQueries)) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to create the interlock occlusion sample counter buffer, "
        "counting with host occlusion queries");
  }
  zpd_counter_slot_ = zpd_interlock_counter::kNoSlot;
  // Rasterizer ordered views compute coverage and depth in the shader instead.
  xenos_sample_positions_used_ = false;
  center_sample_positions_used_ = false;
  if ((GetD3D12Settings().sample_positions.Get() ||
       GetD3D12Settings().center_sample_positions.Get()) &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    if (command_list_1_ != nullptr && provider.GetProgrammableSamplePositionsTier() !=
                                          D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED) {
      xenos_sample_positions_used_ = GetD3D12Settings().sample_positions.Get();
      center_sample_positions_used_ = GetD3D12Settings().center_sample_positions.Get();
    } else {
      REXGPU_WARN("Programmable sample positions are not supported, using the standard ones");
    }
  }
  window_title_state_.store(kWindowTitleStateValid |
                                static_cast<u32>(render_target_cache_->GetPath()) |
                                (draw_resolution_scale_x << 8) | (draw_resolution_scale_y << 16),
                            std::memory_order_release);

  constant_buffer_pool_ = std::make_unique<gpu::d3d12::D3D12UploadBufferPool>(
      provider, std::max(gpu::d3d12::D3D12UploadBufferPool::kDefaultPageSize,
                         sizeof(f32) * 4 * D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT));
  if (bindless_resources_used_) {
    D3D12_DESCRIPTOR_HEAP_DESC view_bindless_heap_desc;
    view_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_bindless_heap_desc.NumDescriptors = kViewBindlessHeapSize;
    view_bindless_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    view_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(&view_bindless_heap_desc,
                                            IID_PPV_ARGS(&view_bindless_heap_)))) {
      REXGPU_FAIL(false, "Failed to create the bindless CBV/SRV/UAV descriptor heap");
    }
    view_bindless_heap_cpu_start_ = view_bindless_heap_->GetCPUDescriptorHandleForHeapStart();
    view_bindless_heap_gpu_start_ = view_bindless_heap_->GetGPUDescriptorHandleForHeapStart();
    view_bindless_heap_allocated_ = std::to_underlying(SystemBindlessView::kCount);
    view_bindless_heap_free_.resize(kViewBindlessHeapSize);
    view_bindless_heap_free_count_ = 0;

    D3D12_DESCRIPTOR_HEAP_DESC sampler_bindless_heap_desc;
    sampler_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_bindless_heap_desc.NumDescriptors = kSamplerHeapSize;
    sampler_bindless_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    sampler_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(&sampler_bindless_heap_desc,
                                            IID_PPV_ARGS(&sampler_bindless_heap_current_)))) {
      REXGPU_FAIL(false, "Failed to create the bindless sampler descriptor heap");
    }
    sampler_bindless_heap_cpu_start_ =
        sampler_bindless_heap_current_->GetCPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_gpu_start_ =
        sampler_bindless_heap_current_->GetGPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_allocated_ = 0;
  } else {
    view_bindful_heap_pool_ = std::make_unique<gpu::d3d12::D3D12DescriptorHeapPool>(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewBindfulHeapSize);
    sampler_bindful_heap_pool_ = std::make_unique<gpu::d3d12::D3D12DescriptorHeapPool>(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize);
  }

  if (bindless_resources_used_) {
    // Dynamic CBV and UAV ranges would overlap the unbounded SRV range, banned on Nvidia Fermi.
    D3D12_ROOT_SIGNATURE_DESC root_signature_bindless_desc;
    D3D12_ROOT_PARAMETER
    root_parameters_bindless[kRootParameterBindlessCount];
    root_signature_bindless_desc.NumParameters = kRootParameterBindlessCount;
    root_signature_bindless_desc.pParameters = root_parameters_bindless;
    root_signature_bindless_desc.NumStaticSamplers = 0;
    root_signature_bindless_desc.pStaticSamplers = nullptr;
    root_signature_bindless_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessFetchConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFetchConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessFloatConstantsVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessFloatConstantsPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessDescriptorIndicesPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessDescriptorIndicesVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessSystemConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessBoolLoopConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kBoolLoopConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_DESCRIPTOR_RANGE root_shared_memory_view_ranges[2];
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessSharedMemory];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameter.DescriptorTable.NumDescriptorRanges =
          static_cast<u32>(rex::CountOf(root_shared_memory_view_ranges));
      parameter.DescriptorTable.pDescriptorRanges = root_shared_memory_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      {
        auto& range = root_shared_memory_view_ranges[0];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            static_cast<UINT>(DXBCShaderTranslator::SRVMainRegister::kSharedMemory);
        range.RegisterSpace = static_cast<UINT>(DXBCShaderTranslator::SRVSpace::kMain);
        range.OffsetInDescriptorsFromTableStart = 0;
      }
      {
        auto& range = root_shared_memory_view_ranges[1];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kSharedMemory);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 1;
      }
    }
    D3D12_DESCRIPTOR_RANGE root_bindless_sampler_range;
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessSamplerHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameter.DescriptorTable.NumDescriptorRanges = 1;
      parameter.DescriptorTable.pDescriptorRanges = &root_bindless_sampler_range;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      root_bindless_sampler_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
      root_bindless_sampler_range.NumDescriptors = UINT_MAX;
      root_bindless_sampler_range.BaseShaderRegister = 0;
      root_bindless_sampler_range.RegisterSpace = 0;
      root_bindless_sampler_range.OffsetInDescriptorsFromTableStart = 0;
    }
    D3D12_DESCRIPTOR_RANGE root_bindless_view_ranges[5];
    {
      auto& parameter = root_parameters_bindless[kRootParameterBindlessViewHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameter.DescriptorTable.NumDescriptorRanges = 0;
      parameter.DescriptorTable.pDescriptorRanges = root_bindless_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      if (render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock) {
        REX_ASSERT(parameter.DescriptorTable.NumDescriptorRanges <
                   rex::CountOf(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kEDRAM);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart =
            static_cast<UINT>(SystemBindlessView::kEDRAMR32UintUAV);
      }
      if (IsZpdInterlockCounterUsed()) {
        REX_ASSERT(parameter.DescriptorTable.NumDescriptorRanges <
                   rex::CountOf(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            static_cast<UINT>(DXBCShaderTranslator::UAVRegister::kZpdCounter);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart =
            static_cast<UINT>(SystemBindlessView::kZpdCounterRawUAV);
      }
      // Nvidia Fermi forbids overlapping UAV and SRV ranges, so textures follow static ones.
      {
        REX_ASSERT(parameter.DescriptorTable.NumDescriptorRanges <
                   rex::CountOf(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            static_cast<UINT>(DXBCShaderTranslator::SRVSpace::kBindlessTextures2DArray);
        range.OffsetInDescriptorsFromTableStart =
            static_cast<UINT>(SystemBindlessView::kUnboundedSRVsStart);
      }
      {
        REX_ASSERT(parameter.DescriptorTable.NumDescriptorRanges <
                   rex::CountOf(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            static_cast<UINT>(DXBCShaderTranslator::SRVSpace::kBindlessTextures3D);
        range.OffsetInDescriptorsFromTableStart =
            static_cast<UINT>(SystemBindlessView::kUnboundedSRVsStart);
      }
      {
        REX_ASSERT(parameter.DescriptorTable.NumDescriptorRanges <
                   rex::CountOf(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            static_cast<UINT>(DXBCShaderTranslator::SRVSpace::kBindlessTexturesCube);
        range.OffsetInDescriptorsFromTableStart =
            static_cast<UINT>(SystemBindlessView::kUnboundedSRVsStart);
      }
    }
    root_signature_bindless_vs_ =
        gpu::d3d12::objects::CreateRootSignature(provider, root_signature_bindless_desc);
    if (!root_signature_bindless_vs_) {
      REXGPU_FAIL(false,
                  "Failed to create the global root signature for bindless resources, "
                  "the version for use without tessellation");
    }
    root_parameters_bindless[kRootParameterBindlessFloatConstantsVertex].ShaderVisibility =
        D3D12_SHADER_VISIBILITY_DOMAIN;
    root_parameters_bindless[kRootParameterBindlessDescriptorIndicesVertex].ShaderVisibility =
        D3D12_SHADER_VISIBILITY_DOMAIN;
    root_signature_bindless_ds_ =
        gpu::d3d12::objects::CreateRootSignature(provider, root_signature_bindless_desc);
    if (!root_signature_bindless_ds_) {
      REXGPU_FAIL(false,
                  "Failed to create the global root signature for bindless resources, "
                  "the version for use with tessellation");
    }
  }

  primitive_processor_ = std::make_unique<D3D12PrimitiveProcessor>(
      *register_file_, GetXenosSettings(), physical_memory_, write_watch_, *shared_memory_, *this);
  if (!primitive_processor_->Initialize()) {
    REXGPU_FAIL(false, "Failed to initialize the geometric primitive processor");
  }

  texture_cache_ = D3D12TextureCache::Create(*register_file_, GetXenosSettings(), *shared_memory_,
                                             draw_resolution_scale_x, draw_resolution_scale_y,
                                             *this, bindless_resources_used_);
  if (!texture_cache_) {
    REXGPU_FAIL(false, "Failed to initialize the texture cache");
  }

  pipeline_cache_ = std::make_unique<PipelineCache>(*this, *register_file_, *render_target_cache_,
                                                    bindless_resources_used_);
  if (!pipeline_cache_->Initialize()) {
    REXGPU_FAIL(false, "Failed to initialize the graphics pipeline cache");
  }

  D3D12_HEAP_FLAGS heap_flag_create_not_zeroed = provider.GetHeapFlagCreateNotZeroed();

  gamma_ramp_256_entry_table_up_to_date_ = false;
  gamma_ramp_pwl_up_to_date_ = false;
  D3D12_RESOURCE_DESC gamma_ramp_buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(gamma_ramp_buffer_desc, u64{256 + 128 * 3} * 4,
                                              D3D12_RESOURCE_FLAG_NONE);
  gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesDefault,
                                             heap_flag_create_not_zeroed, &gamma_ramp_buffer_desc,
                                             gamma_ramp_buffer_state_, nullptr,
                                             IID_PPV_ARGS(&gamma_ramp_buffer_)))) {
    REXGPU_FAIL(false, "Failed to create the gamma ramp buffer");
  }
  gamma_ramp_buffer_desc.Width *= kQueueFrames;
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesUpload,
                                             heap_flag_create_not_zeroed, &gamma_ramp_buffer_desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&gamma_ramp_upload_buffer_)))) {
    REXGPU_FAIL(false, "Failed to create the gamma ramp upload buffer");
  }
  if (FAILED(gamma_ramp_upload_buffer_->Map(
          0, nullptr, reinterpret_cast<void**>(&gamma_ramp_upload_buffer_mapping_)))) {
    REXGPU_ERROR("Failed to map the gamma ramp upload buffer");
    gamma_ramp_upload_buffer_mapping_ = nullptr;
    return false;
  }

  D3D12_ROOT_PARAMETER
  apply_gamma_root_parameters[static_cast<UINT>(ApplyGammaRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_constants =
        apply_gamma_root_parameters[static_cast<UINT>(ApplyGammaRootParameter::kConstants)];
    apply_gamma_root_parameter_constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    apply_gamma_root_parameter_constants.Constants.ShaderRegister = 0;
    apply_gamma_root_parameter_constants.Constants.RegisterSpace = 0;
    apply_gamma_root_parameter_constants.Constants.Num32BitValues =
        sizeof(ApplyGammaConstants) / sizeof(u32);
    apply_gamma_root_parameter_constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_dest;
  apply_gamma_root_descriptor_range_dest.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  apply_gamma_root_descriptor_range_dest.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_dest.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_dest.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_dest =
        apply_gamma_root_parameters[static_cast<UINT>(ApplyGammaRootParameter::kDestination)];
    apply_gamma_root_parameter_dest.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_dest.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_dest;
    apply_gamma_root_parameter_dest.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_source;
  apply_gamma_root_descriptor_range_source.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_source.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_source.BaseShaderRegister = 1;
  apply_gamma_root_descriptor_range_source.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_source.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_source =
        apply_gamma_root_parameters[static_cast<UINT>(ApplyGammaRootParameter::kSource)];
    apply_gamma_root_parameter_source.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_source;
    apply_gamma_root_parameter_source.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_ramp;
  apply_gamma_root_descriptor_range_ramp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_ramp.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_ramp.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_ramp.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_ramp.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_gamma_ramp =
        apply_gamma_root_parameters[static_cast<UINT>(ApplyGammaRootParameter::kRamp)];
    apply_gamma_root_parameter_gamma_ramp.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_ramp;
    apply_gamma_root_parameter_gamma_ramp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC apply_gamma_root_signature_desc;
  apply_gamma_root_signature_desc.NumParameters =
      static_cast<UINT>(ApplyGammaRootParameter::kCount);
  apply_gamma_root_signature_desc.pParameters = apply_gamma_root_parameters;
  apply_gamma_root_signature_desc.NumStaticSamplers = 0;
  apply_gamma_root_signature_desc.pStaticSamplers = nullptr;
  apply_gamma_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(apply_gamma_root_signature_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateRootSignature(provider, apply_gamma_root_signature_desc);
  if (!apply_gamma_root_signature_) {
    REXGPU_FAIL(false, "Failed to create the gamma ramp application root signature");
  }
  *(apply_gamma_table_pipeline_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateComputePipeline(device, shaders::kApplyGammaTableCS,
                                                 sizeof(shaders::kApplyGammaTableCS),
                                                 apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_pipeline_) {
    REXGPU_FAIL(false,
                "Failed to create the 256-entry table gamma ramp application compute "
                "pipeline");
  }
  *(apply_gamma_table_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateComputePipeline(device, shaders::kApplyGammaTableFXAALumaCS,
                                                 sizeof(shaders::kApplyGammaTableFXAALumaCS),
                                                 apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_fxaa_luma_pipeline_) {
    REXGPU_FAIL(false,
                "Failed to create the 256-entry table gamma ramp application compute "
                "pipeline with perceptual luma output");
  }
  *(apply_gamma_pwl_pipeline_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateComputePipeline(device, shaders::kApplyGammaPWLCS,
                                                 sizeof(shaders::kApplyGammaPWLCS),
                                                 apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_pipeline_) {
    REXGPU_FAIL(false, "Failed to create the PWL gamma ramp application compute pipeline");
  }
  *(apply_gamma_pwl_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateComputePipeline(device, shaders::kApplyGammaPWLFXAALumaCS,
                                                 sizeof(shaders::kApplyGammaPWLFXAALumaCS),
                                                 apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_fxaa_luma_pipeline_) {
    REXGPU_FAIL(false,
                "Failed to create the PWL gamma ramp application compute pipeline with "
                "perceptual luma output");
  }

  D3D12_ROOT_PARAMETER fxaa_root_parameters[static_cast<UINT>(FXAARootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_constants =
        fxaa_root_parameters[static_cast<UINT>(FXAARootParameter::kConstants)];
    fxaa_root_parameter_constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    fxaa_root_parameter_constants.Constants.ShaderRegister = 0;
    fxaa_root_parameter_constants.Constants.RegisterSpace = 0;
    fxaa_root_parameter_constants.Constants.Num32BitValues = sizeof(FXAAConstants) / sizeof(u32);
    fxaa_root_parameter_constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_dest;
  fxaa_root_descriptor_range_dest.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  fxaa_root_descriptor_range_dest.NumDescriptors = 1;
  fxaa_root_descriptor_range_dest.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_dest.RegisterSpace = 0;
  fxaa_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_dest =
        fxaa_root_parameters[static_cast<UINT>(FXAARootParameter::kDestination)];
    fxaa_root_parameter_dest.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_dest.DescriptorTable.pDescriptorRanges = &fxaa_root_descriptor_range_dest;
    fxaa_root_parameter_dest.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_source;
  fxaa_root_descriptor_range_source.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  fxaa_root_descriptor_range_source.NumDescriptors = 1;
  fxaa_root_descriptor_range_source.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_source.RegisterSpace = 0;
  fxaa_root_descriptor_range_source.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_source =
        fxaa_root_parameters[static_cast<UINT>(FXAARootParameter::kSource)];
    fxaa_root_parameter_source.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &fxaa_root_descriptor_range_source;
    fxaa_root_parameter_source.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_STATIC_SAMPLER_DESC fxaa_root_sampler;
  fxaa_root_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  fxaa_root_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.MipLODBias = 0.0f;
  fxaa_root_sampler.MaxAnisotropy = 1;
  fxaa_root_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  fxaa_root_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  fxaa_root_sampler.MinLOD = 0.0f;
  fxaa_root_sampler.MaxLOD = 0.0f;
  fxaa_root_sampler.ShaderRegister = 0;
  fxaa_root_sampler.RegisterSpace = 0;
  fxaa_root_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC fxaa_root_signature_desc;
  fxaa_root_signature_desc.NumParameters = static_cast<UINT>(FXAARootParameter::kCount);
  fxaa_root_signature_desc.pParameters = fxaa_root_parameters;
  fxaa_root_signature_desc.NumStaticSamplers = 1;
  fxaa_root_signature_desc.pStaticSamplers = &fxaa_root_sampler;
  fxaa_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(fxaa_root_signature_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateRootSignature(provider, fxaa_root_signature_desc);
  if (!fxaa_root_signature_) {
    REXGPU_FAIL(false, "Failed to create the FXAA root signature");
  }
  *(fxaa_pipeline_.ReleaseAndGetAddressOf()) = gpu::d3d12::objects::CreateComputePipeline(
      device, shaders::kFXAACS, sizeof(shaders::kFXAACS), fxaa_root_signature_.Get());
  if (!fxaa_pipeline_) {
    REXGPU_FAIL(false, "Failed to create the FXAA compute pipeline");
  }
  *(fxaa_extreme_pipeline_.ReleaseAndGetAddressOf()) = gpu::d3d12::objects::CreateComputePipeline(
      device, shaders::kFXAAExtremeCS, sizeof(shaders::kFXAAExtremeCS), fxaa_root_signature_.Get());
  if (!fxaa_extreme_pipeline_) {
    REXGPU_FAIL(false, "Failed to create the extreme quality FXAA compute pipeline");
  }

  D3D12_ROOT_PARAMETER
  resolve_downscale_root_parameters[static_cast<UINT>(ResolveDownscaleRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& constants_parameter = resolve_downscale_root_parameters[static_cast<UINT>(
        ResolveDownscaleRootParameter::kConstants)];
    constants_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants_parameter.Constants.ShaderRegister = 0;
    constants_parameter.Constants.RegisterSpace = 0;
    constants_parameter.Constants.Num32BitValues = sizeof(ResolveDownscaleConstants) / sizeof(u32);
    constants_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE resolve_downscale_source_range;
  resolve_downscale_source_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  resolve_downscale_source_range.NumDescriptors = 1;
  resolve_downscale_source_range.BaseShaderRegister = 0;
  resolve_downscale_source_range.RegisterSpace = 0;
  resolve_downscale_source_range.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& source_parameter = resolve_downscale_root_parameters[static_cast<UINT>(
        ResolveDownscaleRootParameter::kSource)];
    source_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    source_parameter.DescriptorTable.NumDescriptorRanges = 1;
    source_parameter.DescriptorTable.pDescriptorRanges = &resolve_downscale_source_range;
    source_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE resolve_downscale_destination_range;
  resolve_downscale_destination_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  resolve_downscale_destination_range.NumDescriptors = 1;
  resolve_downscale_destination_range.BaseShaderRegister = 0;
  resolve_downscale_destination_range.RegisterSpace = 0;
  resolve_downscale_destination_range.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& destination_parameter =
        resolve_downscale_root_parameters[static_cast<UINT>(
            ResolveDownscaleRootParameter::kDestination)];
    destination_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    destination_parameter.DescriptorTable.NumDescriptorRanges = 1;
    destination_parameter.DescriptorTable.pDescriptorRanges = &resolve_downscale_destination_range;
    destination_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC resolve_downscale_root_signature_desc;
  resolve_downscale_root_signature_desc.NumParameters =
      static_cast<UINT>(ResolveDownscaleRootParameter::kCount);
  resolve_downscale_root_signature_desc.pParameters = resolve_downscale_root_parameters;
  resolve_downscale_root_signature_desc.NumStaticSamplers = 0;
  resolve_downscale_root_signature_desc.pStaticSamplers = nullptr;
  resolve_downscale_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(resolve_downscale_root_signature_.ReleaseAndGetAddressOf()) =
      gpu::d3d12::objects::CreateRootSignature(provider, resolve_downscale_root_signature_desc);
  if (resolve_downscale_root_signature_) {
    *(resolve_downscale_pipeline_.ReleaseAndGetAddressOf()) =
        gpu::d3d12::objects::CreateComputePipeline(device, shaders::kResolveDownscaleCS,
                                                   sizeof(shaders::kResolveDownscaleCS),
                                                   resolve_downscale_root_signature_.Get());
  }
  if (!resolve_downscale_root_signature_ || !resolve_downscale_pipeline_) {
    resolve_downscale_pipeline_.Reset();
    resolve_downscale_root_signature_.Reset();
    REXGPU_WARN("Failed to initialize D3D12 resolve downscale readback pipeline");
  }

  if (bindless_resources_used_) {
    // System bindless descriptors are created once all resources are initialized.
    gpu::d3d12::objects::CreateBufferRawSRV(
        device,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kNullRawSRV)),
        nullptr, 0);
    gpu::d3d12::objects::CreateBufferRawUAV(
        device,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kNullRawUAV)),
        nullptr, 0);
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv_desc;
    null_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null_srv_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    null_srv_desc.Texture2DArray.MostDetailedMip = 0;
    null_srv_desc.Texture2DArray.MipLevels = 1;
    null_srv_desc.Texture2DArray.FirstArraySlice = 0;
    null_srv_desc.Texture2DArray.ArraySize = 1;
    null_srv_desc.Texture2DArray.PlaneSlice = 0;
    null_srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kNullTexture2DArray)));
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    null_srv_desc.Texture3D.MostDetailedMip = 0;
    null_srv_desc.Texture3D.MipLevels = 1;
    null_srv_desc.Texture3D.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kNullTexture3D)));
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    null_srv_desc.TextureCube.MostDetailedMip = 0;
    null_srv_desc.TextureCube.MipLevels = 1;
    null_srv_desc.TextureCube.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kNullTextureCube)));
    shared_memory_->WriteRawSRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kSharedMemoryRawSRV)));
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32UintSRV)),
        2);
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32G32UintSRV)),
        3);
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32G32B32A32UintSRV)),
        4);
    shared_memory_->WriteRawUAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kSharedMemoryRawUAV)));
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32UintUAV)),
        2);
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32G32UintUAV)),
        3);
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kSharedMemoryR32G32B32A32UintUAV)),
        4);
    render_target_cache_->WriteEDRAMRawSRVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, std::to_underlying(SystemBindlessView::kEDRAMRawSRV)));
    render_target_cache_->WriteEDRAMUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kEDRAMR32UintSRV)),
        2);
    render_target_cache_->WriteEDRAMUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kEDRAMR32G32UintSRV)),
        3);
    render_target_cache_->WriteEDRAMUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kEDRAMR32G32B32A32UintSRV)),
        4);
    render_target_cache_->WriteEDRAMRawUAVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, std::to_underlying(SystemBindlessView::kEDRAMRawUAV)));
    render_target_cache_->WriteEDRAMUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kEDRAMR32UintUAV)),
        2);
    render_target_cache_->WriteEDRAMUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kEDRAMR32G32UintUAV)),
        3);
    render_target_cache_->WriteEDRAMUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            std::to_underlying(SystemBindlessView::kEDRAMR32G32B32A32UintUAV)),
        4);
    WriteGammaRampSRV(false, provider.OffsetViewDescriptor(
                                 view_bindless_heap_cpu_start_,
                                 std::to_underlying(SystemBindlessView::kGammaRampTableSRV)));
    WriteGammaRampSRV(true, provider.OffsetViewDescriptor(
                                view_bindless_heap_cpu_start_,
                                std::to_underlying(SystemBindlessView::kGammaRampPWLSRV)));
    gpu::d3d12::objects::CreateBufferRawUAV(
        device,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      std::to_underlying(SystemBindlessView::kZpdCounterRawUAV)),
        zpd_counter_buffer_.Get(), zpd_counter_buffer_.GetSize());
  }

  occlusion_query_resources_available_ = InitializeOcclusionQueryResources();
  InitializeVizQueryResources();
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  InitializeGPUTiming();
#endif

  std::memset(&system_constants_, 0, sizeof(system_constants_));
  system_constants_.zpd_counter_index = zpd_interlock_counter::kNoSlot;

  return true;
}

void D3D12CommandProcessor::ShutdownContext() {
  window_title_state_.store(0, std::memory_order_release);
  AwaitAllQueueOperationsCompletion();
  ShutdownResolveReadWatch();
  resolve_access_readback_.Shutdown();
  InvalidateAllVertexBufferResidency();
  ShutdownVizQueryResources();
  ShutdownOcclusionQueryResources();
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  ShutdownGPUTiming();
#endif

  gpu::d3d12::objects::ReleaseAndNull(readback_buffer_);
  readback_buffer_size_ = 0;
  for (auto& resolve_readback_pair : readback_buffers_) {
    auto& readback = resolve_readback_pair.second;
    for (u32 i = 0; i < 2; ++i) {
      if (readback.buffers[i]) {
        if (readback.mapped_data[i]) {
          readback.buffers[i]->Unmap(0, nullptr);
          readback.mapped_data[i] = nullptr;
        }
        readback.buffers[i]->Release();
        readback.buffers[i] = nullptr;
      }
      readback.sizes[i] = 0;
      readback.submission_written[i] = 0;
      readback.written_size[i] = 0;
    }
  }
  readback_buffers_.clear();
  for (auto& memexport_readback_pair : memexport_readback_buffers_) {
    auto& readback = memexport_readback_pair.second;
    for (u32 i = 0; i < 2; ++i) {
      if (readback.buffers[i]) {
        if (readback.mapped_data[i]) {
          readback.buffers[i]->Unmap(0, nullptr);
          readback.mapped_data[i] = nullptr;
        }
        readback.buffers[i]->Release();
        readback.buffers[i] = nullptr;
      }
      readback.sizes[i] = 0;
      readback.submission_written[i] = 0;
      readback.written_size[i] = 0;
    }
  }
  memexport_readback_buffers_.clear();
  memexport_deferred_.Clear();
  memexport_changed_bytes_pending_.Clear();

  gpu::d3d12::objects::ReleaseAndNull(scratch_buffer_);
  scratch_buffer_size_ = 0;
  resolve_downscale_buffer_size_ = 0;
  resolve_downscale_buffer_.Reset();

  for (const std::pair<u64, ID3D12Resource*>& resource_for_deletion : resources_for_deletion_) {
    resource_for_deletion.second->Release();
  }
  resources_for_deletion_.clear();

  fxaa_source_texture_submission_ = 0;
  fxaa_source_texture_.Reset();

  fxaa_extreme_pipeline_.Reset();
  fxaa_pipeline_.Reset();
  fxaa_root_signature_.Reset();
  resolve_downscale_pipeline_.Reset();
  resolve_downscale_root_signature_.Reset();

  apply_gamma_pwl_fxaa_luma_pipeline_.Reset();
  apply_gamma_pwl_pipeline_.Reset();
  apply_gamma_table_fxaa_luma_pipeline_.Reset();
  apply_gamma_table_pipeline_.Reset();
  apply_gamma_root_signature_.Reset();

  gamma_ramp_upload_buffer_mapping_ = nullptr;
  gamma_ramp_upload_buffer_.Reset();
  gamma_ramp_buffer_.Reset();

  texture_cache_.reset();

  pipeline_cache_.reset();

  zero_copy_pending_writes_.Clear();
  primitive_processor_.reset();

  // Root signatures are used by pipelines, so they are freed after the pipelines.
  gpu::d3d12::objects::ReleaseAndNull(root_signature_bindless_ds_);
  gpu::d3d12::objects::ReleaseAndNull(root_signature_bindless_vs_);
  for (auto it : root_signatures_bindful_) {
    it.second->Release();
  }
  root_signatures_bindful_.clear();

  if (bindless_resources_used_) {
    texture_cache_bindless_sampler_map_.clear();
    for (const auto& sampler_bindless_heap_overflowed : sampler_bindless_heaps_overflowed_) {
      sampler_bindless_heap_overflowed.first->Release();
    }
    sampler_bindless_heaps_overflowed_.clear();
    sampler_bindless_heap_allocated_ = 0;
    gpu::d3d12::objects::ReleaseAndNull(sampler_bindless_heap_current_);
    view_bindless_one_use_descriptors_.clear();
    view_bindless_heap_free_.clear();
    view_bindless_heap_free_count_ = 0;
    gpu::d3d12::objects::ReleaseAndNull(view_bindless_heap_);
  } else {
    sampler_bindful_heap_pool_.reset();
    view_bindful_heap_pool_.reset();
  }
  constant_buffer_pool_.reset();

  zpd_counter_buffer_.Release();
  zpd_counter_slot_ = zpd_interlock_counter::kNoSlot;

  render_target_cache_.reset();

  shared_memory_.reset();

  deferred_command_list_.Reset();
  gpu::d3d12::objects::ReleaseAndNull(command_list_1_);
  gpu::d3d12::objects::ReleaseAndNull(command_list_);
  ClearCommandAllocatorCache();

  frame_open_ = false;
  frame_current_ = 1;
  frame_completed_ = 0;
  std::memset(closed_frame_submissions_, 0, sizeof(closed_frame_submissions_));

  // Release the fences first, as they may reference fence_completion_event_.
  queue_operations_done_since_submission_signal_ = false;
  queue_operations_since_submission_fence_last_ = 0;
  gpu::d3d12::objects::ReleaseAndNull(queue_operations_since_submission_fence_);

  gpu::d3d12::objects::ReleaseAndNull(submission_fence_);
  submission_open_ = false;
  submission_current_ = 1;
  submission_completed_ = 0;

  if (fence_completion_event_) {
    CloseHandle(fence_completion_event_);
    fence_completion_event_ = nullptr;
  }

  device_removed_ = false;

  CommandProcessor::ShutdownContext();
}

void D3D12CommandProcessor::WriteRegister(u32 index, u32 value) {
  CommandProcessor::WriteRegister(index, value);

  if (index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) &&
      index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_511_W)) {
    if (frame_open_) {
      u32 float_constant_index =
          (index - std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X)) >> 2;
      if (float_constant_index >= 256) {
        float_constant_index -= 256;
        if (current_float_constant_map_pixel_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          cbuffer_binding_float_pixel_.up_to_date = false;
        }
      } else {
        if (current_float_constant_map_vertex_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          cbuffer_binding_float_vertex_.up_to_date = false;
        }
      }
    }
  } else if (index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_BOOL_000_031) &&
             index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_LOOP_31)) {
    cbuffer_binding_bool_loop_.up_to_date = false;
  } else if (index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0) &&
             index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_31_5)) {
    cbuffer_binding_fetch_.up_to_date = false;
    if (texture_cache_ != nullptr) {
      texture_cache_->TextureFetchConstantWritten(
          (index - std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0)) / 6);
    }
    InvalidateVertexBufferResidency(
        (index - std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0)) / 2);
  }
}

void D3D12CommandProcessor::WriteRegistersFromMem(u32 start_index, u32* base, u32 num_registers) {
  if (!num_registers) {
    return;
  }
  u32 end_index = start_index + num_registers - 1;

  auto range_has_any_constant_usage = [](const u64* usage_map, u32 first_constant,
                                         u32 last_constant) -> bool {
    if (first_constant > last_constant) {
      return false;
    }
    u32 first_word = first_constant >> 6;
    u32 last_word = last_constant >> 6;
    u32 first_bit = first_constant & 63;
    u32 last_bit = last_constant & 63;
    if (first_word == last_word) {
      u32 bit_count = last_bit - first_bit + 1;
      u64 mask = bit_count == 64 ? UINT64_MAX : ((UINT64_C(1) << bit_count) - 1) << first_bit;
      return (usage_map[first_word] & mask) != 0;
    }
    if (usage_map[first_word] & (UINT64_MAX << first_bit)) {
      return true;
    }
    for (u32 word = first_word + 1; word < last_word; ++word) {
      if (usage_map[word]) {
        return true;
      }
    }
    u64 last_mask = last_bit == 63 ? UINT64_MAX : ((UINT64_C(1) << (last_bit + 1)) - 1);
    return (usage_map[last_word] & last_mask) != 0;
  };

  if (start_index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) &&
      end_index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_511_W)) {
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    if (frame_open_) {
      u32 first_float_constant =
          (start_index - std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X)) >> 2;
      u32 last_float_constant =
          (end_index - std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X)) >> 2;
      if (first_float_constant < 256) {
        u32 last_vertex_constant = std::min(last_float_constant, 255u);
        if (range_has_any_constant_usage(current_float_constant_map_vertex_, first_float_constant,
                                         last_vertex_constant)) {
          cbuffer_binding_float_vertex_.up_to_date = false;
        }
      }
      if (last_float_constant >= 256) {
        u32 first_pixel_constant = first_float_constant >= 256 ? first_float_constant - 256 : 0;
        u32 last_pixel_constant = last_float_constant - 256;
        if (range_has_any_constant_usage(current_float_constant_map_pixel_, first_pixel_constant,
                                         last_pixel_constant)) {
          cbuffer_binding_float_pixel_.up_to_date = false;
        }
      }
    }
    return;
  }

  if (start_index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_BOOL_000_031) &&
      end_index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_LOOP_31)) {
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    cbuffer_binding_bool_loop_.up_to_date = false;
    return;
  }

  if (start_index >= std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0) &&
      end_index <= std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_31_5)) {
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    cbuffer_binding_fetch_.up_to_date = false;
    u32 first_fetch_dword =
        start_index - std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    u32 last_fetch_dword =
        end_index - std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    if (texture_cache_) {
      texture_cache_->TextureFetchConstantsWritten(first_fetch_dword / 6, last_fetch_dword / 6);
    }
    InvalidateVertexBufferResidencyRange(first_fetch_dword / 2, last_fetch_dword / 2);
    return;
  }

  CommandProcessor::WriteRegistersFromMem(start_index, base, num_registers);
}

void D3D12CommandProcessor::OnGammaRamp256EntryTableValueWritten() {
  gamma_ramp_256_entry_table_up_to_date_ = false;
}

void D3D12CommandProcessor::OnGammaRampPWLValueWritten() {
  gamma_ramp_pwl_up_to_date_ = false;
}

void D3D12CommandProcessor::IssueSwap([[maybe_unused]] u32 frontbuffer_ptr, u32 frontbuffer_width,
                                      u32 frontbuffer_height) {
  REX_PROFILE_SCOPE("gpu");
  vertex_buffers_in_sync_[0] = 0;
  vertex_buffers_in_sync_[1] = 0;
  if (resolve_read_watch_) {
    resolve_read_watch_->NoteFrame();
  }

  if (!graphics_system_)
    return;
  gpu::Presenter* presenter = graphics_system_->GetHostPresenter();
  if (!presenter) {
    REXGPU_ERROR("IssueSwap: presenter is null");
    return;
  }

  if (!BeginSubmission(true)) {
    REXGPU_ERROR("IssueSwap: BeginSubmission failed");
    return;
  }

  D3D12_SHADER_RESOURCE_VIEW_DESC swap_texture_srv_desc;
  xenos::TextureFormat frontbuffer_format;
  u32 frontbuffer_width_unscaled = 0, frontbuffer_height_unscaled = 0;
  ID3D12Resource* swap_texture_resource =
      texture_cache_->RequestSwapTexture(swap_texture_srv_desc, frontbuffer_format,
                                         &frontbuffer_width_unscaled, &frontbuffer_height_unscaled);
  if (!swap_texture_resource) {
    const auto& regs = *register_file_;
    auto fetch = regs.GetTextureFetch(0);
    REXGPU_ERROR(
        "IssueSwap: RequestSwapTexture failed, fetch0: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
        fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
    return;
  }
  D3D12_RESOURCE_DESC swap_texture_desc = swap_texture_resource->GetDesc();
  // Swap textures may be allocation padded, so use the swap packet region scaled to the source.
  u32 source_width_scaled = static_cast<u32>(swap_texture_desc.Width);
  u32 source_height_scaled = static_cast<u32>(swap_texture_desc.Height);
  auto get_active_swap_dimension = [](u32 packet_unscaled, u32 source_unscaled,
                                      u32 source_scaled) -> u32 {
    if (!source_scaled) {
      return 0;
    }
    u32 active_unscaled = packet_unscaled ? packet_unscaled : source_unscaled;
    if (!active_unscaled) {
      return source_scaled;
    }
    if (source_unscaled) {
      active_unscaled = std::min(active_unscaled, source_unscaled);
      u64 active_scaled =
          (static_cast<u64>(active_unscaled) * source_scaled + (source_unscaled >> 1)) /
          source_unscaled;
      return static_cast<u32>(std::clamp<u64>(active_scaled, 1, source_scaled));
    }
    return std::min(active_unscaled, source_scaled);
  };
  u32 guest_output_width =
      get_active_swap_dimension(frontbuffer_width, frontbuffer_width_unscaled, source_width_scaled);
  u32 guest_output_height = get_active_swap_dimension(
      frontbuffer_height, frontbuffer_height_unscaled, source_height_scaled);
  if (!guest_output_width) {
    guest_output_width = source_width_scaled
                             ? source_width_scaled
                             : (frontbuffer_width ? frontbuffer_width : frontbuffer_width_unscaled);
  }
  if (!guest_output_height) {
    guest_output_height = source_height_scaled ? source_height_scaled
                                               : (frontbuffer_height ? frontbuffer_height
                                                                     : frontbuffer_height_unscaled);
  }
  bool swap_source_scaled = frontbuffer_width_unscaled && frontbuffer_height_unscaled &&
                            (source_width_scaled != frontbuffer_width_unscaled ||
                             source_height_scaled != frontbuffer_height_unscaled);
  if (texture_cache_->IsDrawResolutionScaled() && !swap_source_scaled) {
    static bool draw_scale_swap_unscaled_logged = false;
    if (!draw_scale_swap_unscaled_logged) {
      draw_scale_swap_unscaled_logged = true;
      REXGPU_WARN(
          "D3D12 draw resolution scaling is enabled, but the swap source is "
          "unscaled ({}x{}). This title may be presenting from an unscaled "
          "resolve path.",
          guest_output_width, guest_output_height);
    }
  }

  const VideoMode video_mode = title_info_.video_mode;
  u32 display_width = std::max(static_cast<u32>(1), video_mode.width);
  u32 display_height = std::max(static_cast<u32>(1), video_mode.height);
  TryParsePresentAspect(GetXenosSettings().present_aspect.Get(), display_width, display_height);

  presenter->RefreshGuestOutput(
      guest_output_width, guest_output_height, display_width, display_height,
      [this, &swap_texture_srv_desc, frontbuffer_format, swap_texture_resource, guest_output_width,
       guest_output_height](gpu::Presenter::GuestOutputRefreshContext& context) -> bool {
        const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
        ID3D12Device* device = provider.GetDevice();

        SwapPostEffect swap_post_effect = GetActualSwapPostEffect();
        bool use_fxaa = swap_post_effect == SwapPostEffect::kFXAA ||
                        swap_post_effect == SwapPostEffect::kFXAAExtreme;
        if (use_fxaa) {
          if (fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc = fxaa_source_texture_->GetDesc();
            if (fxaa_source_texture_desc.Width != guest_output_width ||
                fxaa_source_texture_desc.Height != guest_output_height) {
              if (submission_completed_ < fxaa_source_texture_submission_) {
                fxaa_source_texture_->AddRef();
                resources_for_deletion_.emplace_back(fxaa_source_texture_submission_,
                                                     fxaa_source_texture_.Get());
              }
              fxaa_source_texture_.Reset();
              fxaa_source_texture_submission_ = 0;
            }
          }
          if (!fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc;
            fxaa_source_texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            fxaa_source_texture_desc.Alignment = 0;
            fxaa_source_texture_desc.Width = guest_output_width;
            fxaa_source_texture_desc.Height = guest_output_height;
            fxaa_source_texture_desc.DepthOrArraySize = 1;
            fxaa_source_texture_desc.MipLevels = 1;
            fxaa_source_texture_desc.Format = kFXAASourceTextureFormat;
            fxaa_source_texture_desc.SampleDesc.Count = 1;
            fxaa_source_texture_desc.SampleDesc.Quality = 0;
            fxaa_source_texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            fxaa_source_texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(
                    &gpu::d3d12::objects::kHeapPropertiesDefault,
                    provider.GetHeapFlagCreateNotZeroed(), &fxaa_source_texture_desc,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                    IID_PPV_ARGS(&fxaa_source_texture_)))) {
              REXGPU_ERROR("Failed to create the FXAA input texture");
              swap_post_effect = SwapPostEffect::kNone;
              use_fxaa = false;
            }
          }
        }

        // 8_8_8_8 output uses the 256 entry table gamma ramp, 2_10_10_10 uses the PWL gamma ramp.
        bool use_pwl_gamma_ramp =
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10 ||
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16;

        context.SetIs8bpc(!use_pwl_gamma_ramp && !use_fxaa);

        // The frame closes after this, so the ramp is written at most once per frame.
        if (!(use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                                 : gamma_ramp_256_entry_table_up_to_date_)) {
          u32 gamma_ramp_offset_bytes = use_pwl_gamma_ramp ? 256 * 4 : 0;
          u32 gamma_ramp_upload_offset_bytes =
              static_cast<u32>(frame_current_ % kQueueFrames) * ((256 + 128 * 3) * 4) +
              gamma_ramp_offset_bytes;
          u32 gamma_ramp_size_bytes = (use_pwl_gamma_ramp ? 128 * 3 : 256) * 4;
          if (std::endian::native != std::endian::little && use_pwl_gamma_ramp) {
            // The shader expects base in R16 and delta in G16, so swap the halves of each entry.
            auto gamma_ramp_pwl_upload_buffer = reinterpret_cast<xenos::reg::DC_LUT_PWL_DATA*>(
                gamma_ramp_upload_buffer_mapping_ + gamma_ramp_upload_offset_bytes);
            const xenos::reg::DC_LUT_PWL_DATA* gamma_ramp_pwl = GetGammaRampPWLRGB();
            for (size_t i = 0; i < size_t{128} * 3; ++i) {
              xenos::reg::DC_LUT_PWL_DATA& gamma_ramp_pwl_upload_buffer_entry =
                  gamma_ramp_pwl_upload_buffer[i];
              xenos::reg::DC_LUT_PWL_DATA gamma_ramp_pwl_entry = gamma_ramp_pwl[i];
              gamma_ramp_pwl_upload_buffer_entry.base = gamma_ramp_pwl_entry.delta;
              gamma_ramp_pwl_upload_buffer_entry.delta = gamma_ramp_pwl_entry.base;
            }
          } else {
            std::memcpy(gamma_ramp_upload_buffer_mapping_ + gamma_ramp_upload_offset_bytes,
                        use_pwl_gamma_ramp ? static_cast<const void*>(GetGammaRampPWLRGB())
                                           : static_cast<const void*>(GetGammaRamp256EntryTable()),
                        gamma_ramp_size_bytes);
          }
          PushTransitionBarrier(gamma_ramp_buffer_.Get(), gamma_ramp_buffer_state_,
                                D3D12_RESOURCE_STATE_COPY_DEST);
          gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              gamma_ramp_buffer_.Get(), gamma_ramp_offset_bytes, gamma_ramp_upload_buffer_.Get(),
              gamma_ramp_upload_offset_bytes, gamma_ramp_size_bytes);
          (use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                              : gamma_ramp_256_entry_table_up_to_date_) = true;
        }

        gpu::d3d12::objects::DescriptorCPUGPUHandlePair apply_gamma_descriptors[3];
        gpu::d3d12::objects::DescriptorCPUGPUHandlePair apply_gamma_descriptor_gamma_ramp;
        if (!RequestOneUseSingleViewDescriptors(bindless_resources_used_ ? 2 : 3,
                                                apply_gamma_descriptors)) {
          return false;
        }
        // Must not call anything that can change the descriptor heap from now on.
        if (bindless_resources_used_) {
          apply_gamma_descriptor_gamma_ramp = GetSystemBindlessViewHandlePair(
              use_pwl_gamma_ramp ? SystemBindlessView::kGammaRampPWLSRV
                                 : SystemBindlessView::kGammaRampTableSRV);
        } else {
          apply_gamma_descriptor_gamma_ramp = apply_gamma_descriptors[2];
          WriteGammaRampSRV(use_pwl_gamma_ramp, apply_gamma_descriptor_gamma_ramp.first);
        }

        ID3D12Resource* guest_output_resource =
            static_cast<gpu::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(context)
                .GetResourceUAVCapable();

        if (use_fxaa) {
          fxaa_source_texture_submission_ = submission_current_;
        }

        ID3D12Resource* apply_gamma_dest =
            use_fxaa ? fxaa_source_texture_.Get() : guest_output_resource;
        D3D12_RESOURCE_STATES apply_gamma_dest_initial_state =
            use_fxaa ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                     : gpu::d3d12::D3D12Presenter::kGuestOutputInternalState;
        static_cast<gpu::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(context)
            .GetResourceUAVCapable();
        PushTransitionBarrier(apply_gamma_dest, apply_gamma_dest_initial_state,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // apply_gamma_dest must return to apply_gamma_dest_initial_state on every failure path.
        D3D12_UNORDERED_ACCESS_VIEW_DESC apply_gamma_dest_uav_desc;
        apply_gamma_dest_uav_desc.Format =
            use_fxaa ? kFXAASourceTextureFormat : gpu::d3d12::D3D12Presenter::kGuestOutputFormat;
        apply_gamma_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        apply_gamma_dest_uav_desc.Texture2D.MipSlice = 0;
        apply_gamma_dest_uav_desc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(apply_gamma_dest, nullptr, &apply_gamma_dest_uav_desc,
                                          apply_gamma_descriptors[0].first);

        device->CreateShaderResourceView(swap_texture_resource, &swap_texture_srv_desc,
                                         apply_gamma_descriptors[1].first);

        PushTransitionBarrier(gamma_ramp_buffer_.Get(), gamma_ramp_buffer_state_,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        deferred_command_list_.D3DSetComputeRootSignature(apply_gamma_root_signature_.Get());
        ApplyGammaConstants apply_gamma_constants;
        apply_gamma_constants.size[0] = guest_output_width;
        apply_gamma_constants.size[1] = guest_output_height;
        deferred_command_list_.D3DSetComputeRoot32BitConstants(
            static_cast<UINT>(ApplyGammaRootParameter::kConstants),
            sizeof(apply_gamma_constants) / sizeof(u32), &apply_gamma_constants, 0);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            static_cast<UINT>(ApplyGammaRootParameter::kDestination),
            apply_gamma_descriptors[0].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            static_cast<UINT>(ApplyGammaRootParameter::kSource), apply_gamma_descriptors[1].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            static_cast<UINT>(ApplyGammaRootParameter::kRamp),
            apply_gamma_descriptor_gamma_ramp.second);
        ID3D12PipelineState* apply_gamma_pipeline;
        if (use_pwl_gamma_ramp) {
          apply_gamma_pipeline = use_fxaa ? apply_gamma_pwl_fxaa_luma_pipeline_.Get()
                                          : apply_gamma_pwl_pipeline_.Get();
        } else {
          apply_gamma_pipeline = use_fxaa ? apply_gamma_table_fxaa_luma_pipeline_.Get()
                                          : apply_gamma_table_pipeline_.Get();
        }
        SetExternalPipeline(apply_gamma_pipeline);
        SubmitBarriers();
        u32 group_count_x = (guest_output_width + 15) / 16;
        u32 group_count_y = (guest_output_height + 7) / 8;
        deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);

        if (use_fxaa) {
          gpu::d3d12::objects::DescriptorCPUGPUHandlePair fxaa_descriptors[2];
          if (!RequestOneUseSingleViewDescriptors(static_cast<u32>(rex::CountOf(fxaa_descriptors)),
                                                  fxaa_descriptors)) {
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE);
            PushTransitionBarrier(guest_output_resource,
                                  gpu::d3d12::D3D12Presenter::kGuestOutputInternalState,
                                  D3D12_RESOURCE_STATE_COPY_DEST);
            SubmitBarriers();
            deferred_command_list_.D3DCopyResource(guest_output_resource, apply_gamma_dest);
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(guest_output_resource, D3D12_RESOURCE_STATE_COPY_DEST,
                                  gpu::d3d12::D3D12Presenter::kGuestOutputInternalState);
            return false;
          } else {
            REX_ASSERT(apply_gamma_dest_initial_state ==
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(guest_output_resource,
                                  gpu::d3d12::D3D12Presenter::kGuestOutputInternalState,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // guest_output_resource must return to kGuestOutputInternalState on failure.
            deferred_command_list_.D3DSetComputeRootSignature(fxaa_root_signature_.Get());
            FXAAConstants fxaa_constants;
            fxaa_constants.size[0] = guest_output_width;
            fxaa_constants.size[1] = guest_output_height;
            fxaa_constants.size_inv[0] = 1.0f / static_cast<f32>(fxaa_constants.size[0]);
            fxaa_constants.size_inv[1] = 1.0f / static_cast<f32>(fxaa_constants.size[1]);
            deferred_command_list_.D3DSetComputeRoot32BitConstants(
                static_cast<UINT>(FXAARootParameter::kConstants),
                sizeof(fxaa_constants) / sizeof(u32), &fxaa_constants, 0);
            D3D12_UNORDERED_ACCESS_VIEW_DESC fxaa_dest_uav_desc;
            fxaa_dest_uav_desc.Format = gpu::d3d12::D3D12Presenter::kGuestOutputFormat;
            fxaa_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            fxaa_dest_uav_desc.Texture2D.MipSlice = 0;
            fxaa_dest_uav_desc.Texture2D.PlaneSlice = 0;
            device->CreateUnorderedAccessView(guest_output_resource, nullptr, &fxaa_dest_uav_desc,
                                              fxaa_descriptors[0].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                static_cast<UINT>(FXAARootParameter::kDestination), fxaa_descriptors[0].second);
            D3D12_SHADER_RESOURCE_VIEW_DESC fxaa_source_srv_desc;
            fxaa_source_srv_desc.Format = kFXAASourceTextureFormat;
            fxaa_source_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            fxaa_source_srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            fxaa_source_srv_desc.Texture2D.MostDetailedMip = 0;
            fxaa_source_srv_desc.Texture2D.MipLevels = 1;
            fxaa_source_srv_desc.Texture2D.PlaneSlice = 0;
            fxaa_source_srv_desc.Texture2D.ResourceMinLODClamp = 0.0f;
            device->CreateShaderResourceView(fxaa_source_texture_.Get(), &fxaa_source_srv_desc,
                                             fxaa_descriptors[1].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                static_cast<UINT>(FXAARootParameter::kSource), fxaa_descriptors[1].second);
            SetExternalPipeline(swap_post_effect == SwapPostEffect::kFXAAExtreme
                                    ? fxaa_extreme_pipeline_.Get()
                                    : fxaa_pipeline_.Get());
            SubmitBarriers();
            deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);
            PushTransitionBarrier(guest_output_resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  gpu::d3d12::D3D12Presenter::kGuestOutputInternalState);
          }
        } else {
          REX_ASSERT(apply_gamma_dest_initial_state ==
                     gpu::d3d12::D3D12Presenter::kGuestOutputInternalState);
          PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                apply_gamma_dest_initial_state);
        }

        // Submit all commands before returning the image, as the presenter submits its own after.
        SubmitBarriers();
        EndSubmission(true);
        return true;
      });

  // End the frame even without presenting, to prevent leaking per frame resources.
  EndSubmission(true);
}

void D3D12CommandProcessor::OnPrimaryBufferEnd() {
  if (GetD3D12Settings().submit_on_primary_buffer_end.Get() && submission_open_) {
    EndSubmission(false);
  }
}

Shader* D3D12CommandProcessor::LoadShader(xenos::ShaderType shader_type,
                                          [[maybe_unused]] u32 guest_address,
                                          const u32* host_address, u32 dword_count) {
  return pipeline_cache_->LoadShader(shader_type, host_address, dword_count);
}

bool D3D12CommandProcessor::IssueDraw(xenos::PrimitiveType primitive_type,
                                      [[maybe_unused]] u32 index_count,
                                      IndexBuffer* index_buffer_info,
                                      [[maybe_unused]] bool major_mode_explicit) {
  REX_PROFILE_SCOPE("gpu");

  const xenos::RegisterFile& regs = *register_file_;

  xenos::EDRAMMode edram_mode = regs.Get<xenos::reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EDRAMMode::kCopy) {
    return IssueCopy();
  }

  bool surface_pitch_is_zero = regs.Get<xenos::reg::RB_SURFACE_INFO>().surface_pitch == 0;

  auto vertex_shader = static_cast<D3D12Shader*>(GetActiveVertexShader());
  if (!vertex_shader) {
    return false;
  }
  pipeline_cache_->AnalyzeShaderUCode(*vertex_shader);
  bool memexport_used_vertex = vertex_shader->GetMemExportEMWritten() != 0;

  bool primitive_polygonal = draw_state::IsPrimitivePolygonal(regs);
  bool is_rasterization_done =
      draw_state::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  if (surface_pitch_is_zero && is_rasterization_done) {
    return true;
  }
  D3D12Shader* pixel_shader = nullptr;
  if (is_rasterization_done) {
    // The pixel shader is only used in kColorDepth mode, see xenos::EDRAMMode.
    if (edram_mode == xenos::EDRAMMode::kColorDepth) {
      pixel_shader = static_cast<D3D12Shader*>(GetActivePixelShader());
      if (pixel_shader) {
        pipeline_cache_->AnalyzeShaderUCode(*pixel_shader);
        if (!draw_state::IsPixelShaderNeededWithRasterization(*pixel_shader, regs)) {
          pixel_shader = nullptr;
        }
      }
    }
  } else {
    // The pipeline cache requires the pixel shader to be disabled in this case.
    if (!memexport_used_vertex) {
      return true;
    }
  }
  bool memexport_used_pixel = pixel_shader && (pixel_shader->GetMemExportEMWritten() != 0);
  if (is_rasterization_done &&
      !draw_state::IsRasterizationDone(regs, primitive_polygonal, memexport_used_pixel)) {
    is_rasterization_done = false;
    pixel_shader = nullptr;
    memexport_used_pixel = false;
    if (!memexport_used_vertex) {
      return true;
    }
  }
  bool memexport_used = memexport_used_vertex || memexport_used_pixel;

  FlushDeferredMemexportBeforeGuestRead(index_buffer_info);

  if (!BeginSubmission(true)) {
    return false;
  }

  PrimitiveProcessor::ProcessingResult primitive_processing_result;
  if (!primitive_processor_->Process(primitive_processing_result)) {
    return false;
  }
  if (!primitive_processing_result.host_draw_vertex_count) {
    return true;
  }

  xenos::reg::RB_DEPTHCONTROL normalized_depth_control =
      draw_state::GetNormalizedDepthControl(regs);

  u32 ps_param_gen_pos = UINT32_MAX;
  u32 interpolator_mask = pixel_shader
                              ? (vertex_shader->GetWritesInterpolators() &
                                 pixel_shader->GetInterpolatorInputMask(
                                     regs.Get<xenos::reg::SQ_PROGRAM_CNTL>(),
                                     regs.Get<xenos::reg::SQ_CONTEXT_MISC>(), ps_param_gen_pos))
                              : 0;
  DXBCShaderTranslator::Modification vertex_shader_modification =
      pipeline_cache_->GetCurrentVertexShaderModification(
          *vertex_shader, primitive_processing_result.host_vertex_shader_type, interpolator_mask);
  DXBCShaderTranslator::Modification pixel_shader_modification =
      pixel_shader
          ? pipeline_cache_->GetCurrentPixelShaderModification(
                *pixel_shader, interpolator_mask, ps_param_gen_pos, normalized_depth_control)
          : DXBCShaderTranslator::Modification(0);

  u32 normalized_color_mask =
      pixel_shader ? draw_state::GetNormalizedColorMask(regs, pixel_shader->GetWritesColorTargets())
                   : 0;
  if (render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
      pixel_shader_modification.pixel_rtv.rt0_dual_source_blend) {
    // Dual-source blending allows RT0 alone, not the targets kept bound from earlier draws.
    render_target_cache_->UnbindRenderTargetsAfterRT0();
  }
  const bool depth_float24_converted_before_update =
      render_target_cache_->IsDrawDepthFloat24Converted();
  if (!render_target_cache_->Update(is_rasterization_done, normalized_depth_control,
                                    normalized_color_mask, *vertex_shader)) {
    return false;
  }
  // The update decides whether the depth is converted to float24.
  if (pixel_shader && render_target_cache_->IsDrawDepthFloat24Converted() !=
                          depth_float24_converted_before_update) {
    pixel_shader_modification = pipeline_cache_->GetCurrentPixelShaderModification(
        *pixel_shader, interpolator_mask, ps_param_gen_pos, normalized_depth_control);
  }

  // Translation precedes the pipeline, which needs the used textures and render target formats.
  D3D12Shader::D3D12Translation* vertex_shader_translation =
      static_cast<D3D12Shader::D3D12Translation*>(
          vertex_shader->GetOrCreateTranslation(vertex_shader_modification.value));
  D3D12Shader::D3D12Translation* pixel_shader_translation =
      pixel_shader ? static_cast<D3D12Shader::D3D12Translation*>(
                         pixel_shader->GetOrCreateTranslation(pixel_shader_modification.value))
                   : nullptr;
  u32 bound_depth_and_color_render_target_bits;
  u32 bound_depth_and_color_render_target_formats[1 + xenos::kMaxColorRenderTargets];
  bool host_render_targets_used =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets;
  if (host_render_targets_used) {
    bound_depth_and_color_render_target_bits =
        render_target_cache_->GetLastUpdateBoundRenderTargets(
            bound_depth_and_color_render_target_formats);
  } else {
    bound_depth_and_color_render_target_bits = 0;
  }
  void* pipeline_handle;
  ID3D12RootSignature* root_signature;
  // A skipped draw would add nothing to the occlusion query measuring it.
  const bool skip_allowed =
      MaySkipDrawForPendingPipeline(zpd_lifecycle_, GetXenosSettings().zpd_query_lifecycle.Get(),
                                    GetXenosSettings().zpd_await_pending_pipelines.Get());
  // A skipped draw is drawn again only in a pass drawn every frame.
  const bool draw_skip_allowed = !(GetXenosSettings().async_await_kept_targets.Get() &&
                                   render_target_cache_->TrackLastUpdateDrawTarget(
                                       frame_current_) != PendingPipelineWait::kNone) &&
                                 skip_allowed;
  const u64 pipeline_awaits = pipeline_cache_->GetDrawPipelineAwaitCount();
  if (!pipeline_cache_->ConfigurePipeline(
          vertex_shader_translation, pixel_shader_translation, primitive_processing_result,
          normalized_depth_control, normalized_color_mask, bound_depth_and_color_render_target_bits,
          bound_depth_and_color_render_target_formats, &pipeline_handle, &root_signature,
          draw_skip_allowed)) {
    return false;
  }
  // A memexport draw may also await its pipeline outside a query.
  if (!skip_allowed && pipeline_cache_->GetDrawPipelineAwaitCount() != pipeline_awaits) {
    zpd_lifecycle_.CountPipelineAwait();
  }
  // Without async compilation or during the storage warm-up, a draw waits for a pipeline still
  // being created instead of skipping.
  if (pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) == nullptr &&
      (pipeline_cache_->MayDrawSkipPendingPipeline() ||
       pipeline_cache_->AwaitD3D12PipelineByHandle(pipeline_handle) == nullptr)) {
    return true;
  }
  // The async placeholder root signature may have been replaced since ConfigurePipeline read it.
  root_signature = pipeline_cache_->GetRootSignatureByHandle(pipeline_handle);

  // Updating textures may bind pipelines.
  u32 used_texture_mask =
      vertex_shader->GetUsedTextureMaskAfterTranslation() |
      (pixel_shader != nullptr ? pixel_shader->GetUsedTextureMaskAfterTranslation() : 0);
  u32 textures_3d_as_2d_mask = used_texture_mask;
  if (pipeline_cache_->IsFetch2DAs3DUsed()) {
    textures_3d_as_2d_mask = GetShaderTextures3DAs2DMask(*vertex_shader, true);
    if (pixel_shader != nullptr) {
      textures_3d_as_2d_mask |= GetShaderTextures3DAs2DMask(*pixel_shader, true);
    }
  }
  texture_cache_->RequestTextures(used_texture_mask, textures_3d_as_2d_mask);
  // A draw downsampling a scaled image renders its pitch class at 1x from the next draw on.
  if (pixel_shader) {
    render_target_cache_->LearnDownsamplingDraw(*texture_cache_,
                                                pixel_shader->GetUsedTextureMaskAfterTranslation());
  }

  // Bind the pipeline after everything that may bind other pipelines.
  if (current_guest_pipeline_ != pipeline_handle) {
    deferred_command_list_.SetPipelineStateHandle(pipeline_handle);
    current_guest_pipeline_ = pipeline_handle;
    current_external_pipeline_ = nullptr;
    ff_depth_bias_update_needed_ = true;
  }

  u32 draw_resolution_scale_x = render_target_cache_->GetDrawScaleX();
  u32 draw_resolution_scale_y = render_target_cache_->GetDrawScaleY();

  bool convert_z_to_float24 =
      host_render_targets_used && (render_target_cache_->IsDepthFloat24ConvertedInPixelShader() ||
                                   render_target_cache_->IsDrawDepthFloat24Converted());
  bool ps_writes_depth = pixel_shader && pixel_shader->IsDepthWritten();

  // Pipelines with one sample, including those without render targets, use the standard ones.
  xenos::MSAASamples sample_positions_msaa = xenos::MSAASamples::k1X;
  if ((xenos_sample_positions_used_ || center_sample_positions_used_) &&
      pipeline_cache_->GetHostMSAASamplesByHandle(pipeline_handle) != xenos::MSAASamples::k1X) {
    const xenos::MSAASamples msaa_samples = regs.Get<xenos::reg::RB_SURFACE_INFO>().msaa_samples;
    // Depth must be drawn at the positions it was cleared with.
    const bool at_pixel_center = center_sample_positions_used_ &&
                                 !normalized_depth_control.z_enable &&
                                 !normalized_depth_control.stencil_enable &&
                                 draw_state::AreSamplesAtPixelCenter(regs, msaa_samples);
    if (xenos_sample_positions_used_ && !at_pixel_center) {
      sample_positions_msaa = msaa_samples;
    }
    UpdateSamplePositions(msaa_samples, at_pixel_center);
  } else {
    UpdateSamplePositions(xenos::MSAASamples::k1X);
  }

  // The vertices and the scissor are at window offset 0 with the offset in the EDRAM bases.
  const i32 window_offset_tiles = render_target_cache_->GetLastUpdateWindowOffsetTiles();

  draw_state::HostViewport viewport_info;
  if (host_viewport_cache_.Get(
          GetXenosSettings(), regs, draw_resolution_scale_x, draw_resolution_scale_y, true,
          D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false, normalized_depth_control,
          convert_z_to_float24, host_render_targets_used, ps_writes_depth, viewport_info,
          sample_positions_msaa, PipelineCache::GetDrawClippingHost(), window_offset_tiles != 0)) {
    REX_PERF_INC("host_viewport_recomputed");
  }

  draw_state::Scissor scissor;
  draw_state::GetScissor(regs, scissor, true, window_offset_tiles != 0);
  scissor.offset[0] *= draw_resolution_scale_x;
  scissor.offset[1] *= draw_resolution_scale_y;
  scissor.extent[0] *= draw_resolution_scale_x;
  scissor.extent[1] *= draw_resolution_scale_y;

  UpdateFixedFunctionState(viewport_info, scissor, primitive_polygonal, normalized_depth_control,
                           normalized_color_mask, bound_depth_and_color_render_target_bits);

  UpdateSystemConstantValues(memexport_used, primitive_polygonal, primitive_processing_result,
                             viewport_info, used_texture_mask, normalized_depth_control,
                             normalized_color_mask, window_offset_tiles);

  if (!UpdateBindings(vertex_shader, pixel_shader, root_signature, memexport_used)) {
    return false;
  }
  // Must not call anything that can change the descriptor heap from now on.

  memexport_ranges_.clear();
  if (memexport_used_vertex) {
    draw_state::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);
  }
  if (memexport_used_pixel) {
    draw_state::AddMemExportRanges(regs, *pixel_shader, memexport_ranges_);
  }

  const Shader::ConstantRegisterMap& constant_map_vertex = vertex_shader->GetConstantRegisterMap();
  RevalidateVertexBufferResidency(shared_memory_->GetInvalidationGeneration());
  VertexFetchRangeNarrower vfetch_narrower;
  VertexIndexRange vfetch_indices;
  if (IsVertexIndexInR0X(primitive_processing_result.host_vertex_shader_type) &&
      GetIndexRangeRequestIndices(vfetch_indices)) {
    vfetch_narrower = VertexFetchRangeNarrower(*vertex_shader, pixel_shader, vfetch_indices);
  }
  draw_request_ranges_.clear();
  u64 vfetch_gathered[2] = {};
  // Pixel shaders fetch vertices too, at indices they compute, so their ranges are not narrowed.
  constexpr u32 kNoPixelFetches[3] = {};
  const VertexFetchGatherResult vfetch_gather = GatherVertexFetchRanges(
      constant_map_vertex.vertex_fetch_bitmap,
      pixel_shader ? pixel_shader->GetConstantRegisterMap().vertex_fetch_bitmap : kNoPixelFetches,
      vertex_buffers_in_sync_, GetXenosSettings().allow_invalid_fetch_constants.Get(),
      [&regs](u32 index) { return regs.GetVertexFetch(index); }, vfetch_narrower,
      draw_request_ranges_, vfetch_gathered);
  switch (vfetch_gather.error) {
    case VertexFetchGatherError::kNone:
      break;
    case VertexFetchGatherError::kInvalidType:
      REXGPU_WARN(
          "Vertex fetch constant {} ({:08X} {:08X}) has \"invalid\" type! "
          "This is incorrect behavior, but you can try bypassing this by "
          "setting xenos.allow_invalid_fetch_constants=true.",
          vfetch_gather.index, vfetch_gather.fetch.dword_0, vfetch_gather.fetch.dword_1);
      return false;
    case VertexFetchGatherError::kNotVertex:
      REXGPU_WARN("Vertex fetch constant {} ({:08X} {:08X}) is completely invalid!",
                  vfetch_gather.index, vfetch_gather.fetch.dword_0, vfetch_gather.fetch.dword_1);
      return false;
  }
  REX_PERF_ADD("vertex_fetch_range_requests", static_cast<i64>(draw_request_ranges_.size()));

  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    draw_request_ranges_.emplace_back(memexport_range.base_address_dwords << 2,
                                      memexport_range.size_bytes);
  }
  if (!shared_memory_->RequestRanges(draw_request_ranges_.data(), draw_request_ranges_.size())) {
    REXGPU_FAIL(false,
                "Failed to request the vertex buffers and memexport streams of a draw in the "
                "shared memory");
  }
  vertex_buffers_in_sync_[0] |= vfetch_gathered[0];
  vertex_buffers_in_sync_[1] |= vfetch_gathered[1];
  const bool memexport_whole_memory =
      memexport_used &&
      draw_state::IsMemExportWholeMemory(draw_state::ClassifyMemExportDestinations(
          pipeline_cache_->AreUnknownMemExportStreamsWritten() &&
              ((memexport_used_vertex && vertex_shader->HasUnknownMemExportStream()) ||
               (memexport_used_pixel && pixel_shader->HasUnknownMemExportStream())),
          memexport_ranges_.size(),
          (!memexport_used_vertex ||
           draw_state::AreMemExportRangesComplete(regs, *vertex_shader)) &&
              (!memexport_used_pixel ||
               draw_state::AreMemExportRangesComplete(regs, *pixel_shader))));
  if (memexport_whole_memory) {
    REX_PERF_INC("memexport_whole_memory_draws");
    if (!shared_memory_->RequestRange(0, SharedMemory::kBufferSize)) {
      REXGPU_FAIL(false,
                  "Failed to request full shared memory residency for unresolved "
                  "memexport destinations");
    }
  }

  u32 memexport_readback_size = 0;
  // Guest memory placed as the buffer receives the exports by itself, so they are awaited.
  if (memexport_used && IsReadbackMemexportEnabled() && !shared_memory_->IsZeroCopy()) {
    for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
      memexport_readback_size += memexport_range.size_bytes;
    }
  }
  const bool memexport_readback_at_sync =
      memexport_readback_size && GetXenosSettings().readback_memexport_await_at_sync.Get();
  // Snapshot the export ranges before the draw so the readback can tell what it changed.
  const bool memexport_readback_snapshot =
      memexport_readback_size && GetXenosSettings().readback_memexport_changed_bytes.Get() &&
      SnapshotMemexportForReadback(memexport_readback_size, memexport_readback_at_sync);

  D3D_PRIMITIVE_TOPOLOGY primitive_topology;
  if (primitive_processing_result.IsTessellated()) {
    primitive_topology =
        GetTessellationPatchTopology(primitive_processing_result.host_primitive_type,
                                     primitive_processing_result.tessellation_mode);
    if (primitive_topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
      REXGPU_ERROR(
          "Host tessellated primitive type {} returned by the primitive "
          "processor is not supported by the Direct3D 12 command processor",
          static_cast<u32>(primitive_processing_result.host_primitive_type));
      REX_UNHANDLED_CASE(primitive_processing_result.host_primitive_type);
      return false;
    }
  } else {
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kPointList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        break;
      case xenos::PrimitiveType::kLineList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        break;
      case xenos::PrimitiveType::kLineStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        break;
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kRectangleList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
      case xenos::PrimitiveType::kTriangleStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
        break;
      default:
        REXGPU_ERROR(
            "Host primitive type {} returned by the primitive processor is not "
            "supported by the Direct3D 12 command processor",
            static_cast<u32>(primitive_processing_result.host_primitive_type));
        REX_UNHANDLED_CASE(primitive_processing_result.host_primitive_type);
        return false;
    }
  }
  SetPrimitiveTopology(primitive_topology);
  // Must not call anything that may change the primitive topology from now on.

  // Draws with side effects in memory stay unconditional, so a false negative cannot lose them.
  const bool viz_predicated = viz_draw_predicate_ != kNoVizPredicate && !memexport_used;
  auto begin_viz_predicate = [&]() {
    viz_draw_recorded_ = true;
    if (viz_predicated) {
      deferred_command_list_.D3DSetPredication(viz_predicate_buffer_.Get(),
                                               sizeof(u64) * viz_draw_predicate_,
                                               D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
  };
  auto end_viz_predicate = [&]() {
    if (viz_predicated) {
      deferred_command_list_.D3DSetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      REX_PERF_INC("viz_predicated_draws");
    }
  };

  if (debug_markers_enabled_) {
    InsertDebugMarker("%s",
                      debug_markers::DrawLabel(primitive_type, primitive_processing_result,
                                               vertex_shader->GetUcodeDataHash(),
                                               pixel_shader ? pixel_shader->GetUcodeDataHash() : 0)
                          .c_str());
  }
  if (IsZpdInterlockCounterUsed()) {
    TransitionZpdCounterBuffer(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  if (primitive_processing_result.index_buffer_type ==
      PrimitiveProcessor::ProcessedIndexBufferType::kNone) {
    if (memexport_used) {
      shared_memory_->UseForWriting();
    } else {
      shared_memory_->UseForReading();
    }
    SubmitBarriers();
    REX_PERF_INC("draw_calls");
    REX_PERF_ADD("vertices_processed", primitive_processing_result.host_draw_vertex_count);
    begin_viz_predicate();
    deferred_command_list_.D3DDrawInstanced(primitive_processing_result.host_draw_vertex_count, 1,
                                            0, 0);
    end_viz_predicate();
  } else {
    D3D12_INDEX_BUFFER_VIEW index_buffer_view;
    index_buffer_view.SizeInBytes = primitive_processing_result.host_draw_vertex_count;
    if (primitive_processing_result.host_index_format == xenos::IndexFormat::kInt16) {
      index_buffer_view.SizeInBytes *= sizeof(u16);
      index_buffer_view.Format = DXGI_FORMAT_R16_UINT;
    } else {
      index_buffer_view.SizeInBytes *= sizeof(u32);
      index_buffer_view.Format = DXGI_FORMAT_R32_UINT;
    }
    ID3D12Resource* scratch_index_buffer = nullptr;
    switch (primitive_processing_result.index_buffer_type) {
      case PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA: {
        if (memexport_used) {
          // Shared memory in the UAV state cannot be an index buffer, so copy the indices.
          scratch_index_buffer = RequestScratchGPUBuffer(index_buffer_view.SizeInBytes,
                                                         D3D12_RESOURCE_STATE_COPY_DEST);
          if (scratch_index_buffer == nullptr) {
            return false;
          }
          shared_memory_->UseAsCopySource();
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              scratch_index_buffer, 0, shared_memory_->GetBuffer(),
              primitive_processing_result.guest_index_base, index_buffer_view.SizeInBytes);
          PushTransitionBarrier(scratch_index_buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_INDEX_BUFFER);
          index_buffer_view.BufferLocation = scratch_index_buffer->GetGPUVirtualAddress();
        } else {
          index_buffer_view.BufferLocation =
              shared_memory_->GetGPUAddress() + primitive_processing_result.guest_index_base;
        }
      } break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostConverted:
        index_buffer_view.BufferLocation = primitive_processor_->GetConvertedIndexBufferGPUAddress(
            primitive_processing_result.host_index_buffer_handle);
        break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForAuto:
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForDMA:
        index_buffer_view.BufferLocation = primitive_processor_->GetBuiltinIndexBufferGPUAddress(
            primitive_processing_result.host_index_buffer_handle);
        break;
      default:
        REX_UNHANDLED_CASE(primitive_processing_result.index_buffer_type);
        return false;
    }
    deferred_command_list_.D3DIASetIndexBuffer(&index_buffer_view);
    if (memexport_used) {
      shared_memory_->UseForWriting();
    } else {
      shared_memory_->UseForReading();
    }
    SubmitBarriers();
    REX_PERF_INC("draw_calls");
    REX_PERF_ADD("vertices_processed", primitive_processing_result.host_draw_vertex_count);
    begin_viz_predicate();
    deferred_command_list_.D3DDrawIndexedInstanced(
        primitive_processing_result.host_draw_vertex_count, 1, 0, 0, 0);
    end_viz_predicate();
    if (scratch_index_buffer != nullptr) {
      ReleaseScratchGPUBuffer(scratch_index_buffer, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    }
  }

  if (memexport_used) {
    shared_memory_->MarkUAVWritesCommitNeeded();
    if (memexport_whole_memory) {
      // An export may write outside the known streams, so invalidation covers all of memory.
      shared_memory_->RangeWrittenByGPU(0, SharedMemory::kBufferSize);
    } else {
      for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
        shared_memory_->RangeWrittenByGPU(memexport_range.base_address_dwords << 2,
                                          memexport_range.size_bytes);
      }
    }
    if (shared_memory_->IsZeroCopy()) {
      if (memexport_whole_memory) {
        NoteZeroCopyGuestWrite(0, SharedMemory::kBufferSize);
      } else {
        for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
          NoteZeroCopyGuestWrite(memexport_range.base_address_dwords << 2,
                                 memexport_range.size_bytes);
        }
      }
    }
    if (memexport_readback_size != 0) {
      // Output staged before the setting changed is older, so it is written first.
      if (!memexport_readback_at_sync && !memexport_deferred_.empty()) {
        FlushDeferredMemexportReadback();
      }
      if (memexport_readback_at_sync) {
        StageMemexportReadback(
            memexport_readback_size, memexport_readback_snapshot,
            readback::IsDeferredExportAwaited(
                memexport_used_vertex, memexport_used_pixel,
                GetXenosSettings().readback_memexport_sync_vertex_exports.Get()));
      } else if (memexport_readback_snapshot) {
        IssueDrawMemexportReadbackChangedBytes(memexport_readback_size,
                                               GetXenosSettings().readback_memexport_fast.Get());
      } else if (GetXenosSettings().readback_memexport_fast.Get()) {
        IssueDrawMemexportReadbackFastPath(memexport_readback_size);
      } else {
        IssueDrawMemexportReadbackFullPath(memexport_readback_size);
      }
    }
    if (shared_memory_->IsZeroCopy()) {
      AwaitZeroCopyOutput(zero_copy::GetMemexportAwait(
          IsReadbackMemexportEnabled(), GetXenosSettings().readback_memexport_await_at_sync.Get(),
          GetXenosSettings().readback_memexport_fast.Get(), memexport_used_vertex,
          memexport_used_pixel, GetXenosSettings().readback_memexport_sync_vertex_exports.Get()));
    }
  }

  return true;
}

bool D3D12CommandProcessor::IssueDrawMemexportReadbackFullPath(u32 total_size) {
  if (!total_size || memexport_ranges_.empty()) {
    return true;
  }
  // Changes of earlier draws are older than this copy, so they are written first.
  FlushPendingChangedBytes();

  ID3D12Resource* readback_buffer = RequestReadbackBuffer(total_size);
  if (!readback_buffer) {
    return true;
  }

  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  u32 readback_buffer_offset = 0;
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback_buffer, readback_buffer_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    readback_buffer_offset += memexport_range.size_bytes;
  }

  if (!AwaitAllQueueOperationsCompletion()) {
    return true;
  }

  D3D12_RANGE readback_range = {};
  readback_range.Begin = 0;
  readback_range.End = total_size;
  void* readback_mapping = nullptr;
  if (FAILED(readback_buffer->Map(0, &readback_range, &readback_mapping))) {
    return true;
  }

  const u8* readback_bytes = reinterpret_cast<const u8*>(readback_mapping);
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    if (u8* memexport_destination = GetPhysicalForWriteback(
            physical_memory_, primitive_processor_.get(), memexport_range.base_address_dwords << 2,
            memexport_range.size_bytes)) {
      std::memcpy(memexport_destination, readback_bytes, memexport_range.size_bytes);
    }
    readback_bytes += memexport_range.size_bytes;
  }

  D3D12_RANGE readback_write_range = {};
  readback_buffer->Unmap(0, &readback_write_range);
  return true;
}

bool D3D12CommandProcessor::IssueDrawMemexportReadbackFastPath(u32 total_size) {
  if (!total_size || memexport_ranges_.empty()) {
    return true;
  }
  // Changes of earlier draws are older than this copy, so they are written first.
  FlushPendingChangedBytes();

  const u64 readback_key =
      BuildMemexportReadbackKey(memexport_ranges_.front().base_address_dwords, total_size);
  ReadbackBuffer& readback = memexport_readback_buffers_[readback_key];
  readback.last_used_frame = frame_current_;

  const u32 write_index = readback.current_index;
  const u32 read_index = 1 - write_index;
  const u32 readback_size = AlignReadbackBufferSize(total_size);
  if (!AcquireMemexportReadbackSlot(readback, write_index, readback_size)) {
    return IssueDrawMemexportReadbackFullPath(total_size);
  }

  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  u32 readback_offset = 0;
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback.buffers[write_index], readback_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    readback_offset += memexport_range.size_bytes;
  }
  readback.submission_written[write_index] = submission_current_;
  readback.written_size[write_index] = total_size;

  CheckSubmissionFence(0);
  readback::SlotView previous_slot;
  previous_slot.mapped = readback.buffers[read_index] && readback.mapped_data[read_index];
  previous_slot.size = readback.sizes[read_index];
  previous_slot.written_size = readback.written_size[read_index];
  previous_slot.submission_written = readback.submission_written[read_index];
  const readback::ResolveReadPlan read_plan = readback::PlanMemexportFastRead(
      previous_slot, total_size, submission_completed_, submission_current_);
  readback.current_index = read_index;

  // Only the submission of the slot read is awaited, not the whole queue.
  u32 slot_index = write_index;
  u64 await_submission = submission_current_;
  if (read_plan.source == readback::ResolveReadSource::kPreviousSlot) {
    slot_index = read_index;
    await_submission = read_plan.await_submission;
  }
  if (await_submission) {
    CheckSubmissionFence(await_submission);
    if (submission_completed_ < await_submission) {
      REXGPU_ERROR("Failed to await completion of Direct3D 12 memexport readback");
      return true;
    }
  }

  const u8* readback_bytes = static_cast<const u8*>(readback.mapped_data[slot_index]);
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    if (u8* memexport_destination = GetPhysicalForWriteback(
            physical_memory_, primitive_processor_.get(), memexport_range.base_address_dwords << 2,
            memexport_range.size_bytes)) {
      std::memcpy(memexport_destination, readback_bytes, memexport_range.size_bytes);
    }
    readback_bytes += memexport_range.size_bytes;
  }
  return true;
}

bool D3D12CommandProcessor::AcquireMemexportReadbackSlot(ReadbackBuffer& readback, u32 index,
                                                         u32 size) {
  if (readback.buffers[index] && readback.mapped_data[index] && size <= readback.sizes[index]) {
    return true;
  }

  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
  ID3D12Resource* buffer = nullptr;
  if (FAILED(device->CreateCommittedResource(
          &gpu::d3d12::objects::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
          &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
    return false;
  }

  D3D12_RANGE read_range = {0, size};
  void* mapped_data = nullptr;
  if (FAILED(buffer->Map(0, &read_range, &mapped_data))) {
    buffer->Release();
    return false;
  }

  // The old buffer may still be the target of an earlier copy.
  RetireReadbackSlot(readback, index);

  readback.buffers[index] = buffer;
  readback.mapped_data[index] = mapped_data;
  readback.sizes[index] = size;
  readback.submission_written[index] = 0;
  readback.written_size[index] = 0;
  return true;
}

bool D3D12CommandProcessor::SnapshotMemexportForReadback(u32 total_size, bool deferred) {
  if (!readback::CanReadBackChangedBytes(total_size) || memexport_ranges_.empty()) {
    return false;
  }
  u64 key;
  if (deferred) {
    const std::vector<readback::DeferredRange> ranges = GetMemexportDeferredRanges();
    key = readback::BuildDeferredReadbackKey(ranges, true);
    // Ranges staged again before a sync point keep the snapshot from before their first draw.
    if (memexport_deferred_.CanReuseSnapshot(key, ranges)) {
      memexport_readback_buffers_[key].last_used_frame = frame_current_;
      return true;
    }
    if (memexport_deferred_.Find(key)) {
      return false;
    }
  } else {
    key = readback::GetChangedBytesReadbackKey(
        BuildMemexportReadbackKey(memexport_ranges_.front().base_address_dwords, total_size));
  }
  ReadbackBuffer& readback = memexport_readback_buffers_[key];
  readback.last_used_frame = frame_current_;
  // A staged slot is written and read whole, so it uses only the first buffer.
  const u32 write_index = deferred ? 0 : readback.current_index;
  // The key's last draw writes this slot's changes, so it is only pending if that failed.
  if (!deferred && memexport_changed_bytes_pending_.Contains(key, write_index)) {
    return false;
  }
  if (!AcquireMemexportReadbackSlot(
          readback, write_index,
          AlignReadbackBufferSize(readback::GetChangedBytesSlotSize(total_size)))) {
    return false;
  }

  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  u32 snapshot_offset = 0;
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback.buffers[write_index], snapshot_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    snapshot_offset += memexport_range.size_bytes;
  }
  return true;
}

void D3D12CommandProcessor::IssueDrawMemexportReadbackChangedBytes(u32 total_size, bool fast) {
  const u64 key = readback::GetChangedBytesReadbackKey(
      BuildMemexportReadbackKey(memexport_ranges_.front().base_address_dwords, total_size));
  ReadbackBuffer& readback = memexport_readback_buffers_[key];
  const u32 write_index = readback.current_index;
  const u32 read_index = 1 - write_index;
  const u32 slot_length = readback::GetChangedBytesSlotSize(total_size);

  // The output goes after the snapshot, which the copies before the draw wrote.
  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  u32 output_offset = total_size;
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback.buffers[write_index], output_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    output_offset += memexport_range.size_bytes;
  }
  readback.submission_written[write_index] = submission_current_;
  readback.written_size[write_index] = slot_length;
  memexport_changed_bytes_pending_.Push(
      {key, write_index, submission_current_, total_size, GetMemexportDeferredRanges()});

  CheckSubmissionFence(0);
  readback::SlotView previous_slot;
  previous_slot.mapped = readback.buffers[read_index] && readback.mapped_data[read_index];
  previous_slot.size = readback.sizes[read_index];
  previous_slot.written_size = readback.written_size[read_index];
  previous_slot.submission_written = readback.submission_written[read_index];
  const readback::ChangedBytesApplyPlan plan = readback::PlanChangedBytesApply(
      fast, previous_slot, slot_length, memexport_changed_bytes_pending_, key, read_index,
      submission_completed_, submission_current_);
  readback.current_index = read_index;
  if (plan.await_all) {
    FlushPendingChangedBytes();
  } else if (plan.await_submission) {
    CheckSubmissionFence(plan.await_submission);
    if (submission_completed_ < plan.await_submission) {
      REXGPU_ERROR("Failed to await completion of Direct3D 12 memexport readback");
      memexport_changed_bytes_pending_.Clear();
      return;
    }
    WritePendingChangedBytes(memexport_changed_bytes_pending_.CountReady(submission_completed_));
  } else {
    WritePendingChangedBytes(plan.apply_count);
  }
}

void D3D12CommandProcessor::WritePendingChangedBytes(size_t count) {
  for (const readback::PendingChangedBytes& entry :
       memexport_changed_bytes_pending_.TakeFront(count)) {
    auto it = memexport_readback_buffers_.find(entry.key);
    if (it == memexport_readback_buffers_.end() || !it->second.buffers[entry.index] ||
        !it->second.mapped_data[entry.index]) {
      continue;
    }
    ReadbackBuffer& readback = it->second;
    [[maybe_unused]] const u32 written = readback::WriteReadbackRanges(
        entry.ranges, entry.total_size, true,
        static_cast<const u8*>(readback.mapped_data[entry.index]),
        [this](u32 address, u32 length) -> u8* {
          return GetPhysicalForWriteback(physical_memory_, primitive_processor_.get(), address,
                                         length);
        });
    REX_PERF_ADD("memexport_readback_changed_bytes", written);
  }
}

void D3D12CommandProcessor::FlushPendingChangedBytes() {
  if (memexport_changed_bytes_pending_.empty()) {
    return;
  }
  // Only as far as the newest pending copy, so a later open submission is not ended.
  const u64 await_submission = memexport_changed_bytes_pending_.GetNewestSubmission();
  CheckSubmissionFence(0);
  if (submission_completed_ < await_submission) {
    CheckSubmissionFence(await_submission);
    if (submission_completed_ < await_submission) {
      REXGPU_ERROR("Failed to await completion of Direct3D 12 memexport readback");
      memexport_changed_bytes_pending_.Clear();
      return;
    }
  }
  WritePendingChangedBytes(memexport_changed_bytes_pending_.size());
}

std::vector<readback::DeferredRange> D3D12CommandProcessor::GetMemexportDeferredRanges() const {
  std::vector<readback::DeferredRange> ranges;
  ranges.reserve(memexport_ranges_.size());
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    ranges.push_back({memexport_range.base_address_dwords << 2, memexport_range.size_bytes});
  }
  return ranges;
}

void D3D12CommandProcessor::StageMemexportReadback(u32 total_size, bool changed_bytes,
                                                   bool awaited) {
  if (!total_size || memexport_ranges_.empty()) {
    return;
  }
  // Changes of earlier draws are older than this output, so they are written first.
  FlushPendingChangedBytes();
  std::vector<readback::DeferredRange> ranges = GetMemexportDeferredRanges();
  const u64 key = readback::BuildDeferredReadbackKey(ranges, changed_bytes);
  ReadbackBuffer& readback = memexport_readback_buffers_[key];
  readback.last_used_frame = frame_current_;
  const u32 slot_length =
      changed_bytes ? readback::GetChangedBytesSlotSize(total_size) : total_size;
  // The snapshot acquired a changed bytes slot. A key staged for other ranges is a hash collision.
  if (!changed_bytes) {
    const readback::DeferredReadback* staged = memexport_deferred_.Find(key);
    if ((staged && staged->ranges != ranges) ||
        !AcquireMemexportReadbackSlot(readback, 0, AlignReadbackBufferSize(slot_length))) {
      // The full path writes guest memory now, so older staged output must land first.
      FlushDeferredMemexportReadback();
      IssueDrawMemexportReadbackFullPath(total_size);
      return;
    }
  }

  // A copy staged again into the slot is ordered after the earlier one by the draw between them,
  // whose shared memory UAV transition waits for the earlier copy.
  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  u32 output_offset = changed_bytes ? total_size : 0;
  for (const draw_state::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback.buffers[0], output_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    output_offset += memexport_range.size_bytes;
  }
  readback.submission_written[0] = submission_current_;
  readback.written_size[0] = slot_length;

  readback::DeferredReadback entry;
  entry.key = key;
  entry.submission = submission_current_;
  entry.total_size = total_size;
  entry.changed_bytes = changed_bytes;
  entry.awaited = awaited;
  entry.ranges = std::move(ranges);
  memexport_deferred_.Stage(std::move(entry));
}

void D3D12CommandProcessor::FlushDeferredMemexportReadback() {
  if (memexport_deferred_.empty()) {
    return;
  }
  const u64 flush_submission = memexport_deferred_.GetFlushSubmission();
  CheckSubmissionFence(flush_submission);
  if (submission_completed_ < flush_submission) {
    if (device_removed_) {
      memexport_deferred_.Clear();
    } else {
      // Kept for the next sync point.
      REXGPU_ERROR("Failed to await completion of Direct3D 12 staged memexport readback");
    }
    return;
  }

  for (const readback::DeferredReadback& entry : memexport_deferred_.Take()) {
    auto it = memexport_readback_buffers_.find(entry.key);
    if (it == memexport_readback_buffers_.end() || !it->second.buffers[0] ||
        !it->second.mapped_data[0]) {
      continue;
    }
    ReadbackBuffer& readback = it->second;
    [[maybe_unused]] const u32 written = readback::WriteDeferredReadback(
        entry, static_cast<const u8*>(readback.mapped_data[0]),
        [this](u32 address, u32 length) -> u8* {
          return GetPhysicalForWriteback(physical_memory_, primitive_processor_.get(), address,
                                         length);
        });
    if (entry.changed_bytes) {
      REX_PERF_ADD("memexport_readback_changed_bytes", written);
    }
  }
}

void D3D12CommandProcessor::FlushDeferredMemexportBeforeGuestRead(
    const IndexBuffer* index_buffer_info) {
  if (memexport_deferred_.empty()) {
    return;
  }
  bool flush;
  {
    auto shared_memory_lock = shared_memory_->AcquireLock();
    flush = memexport_deferred_.MustFlushBeforeGuestRead(
        index_buffer_info ? index_buffer_info->guest_base : 0,
        index_buffer_info ? static_cast<u32>(index_buffer_info->length) : 0,
        [&](u32 address, u32 length) {
          return shared_memory_->IsRangeValid(shared_memory_lock, address, length);
        });
  }
  if (flush) {
    FlushDeferredMemexportReadback();
  }
}

void D3D12CommandProcessor::OnGuestSync(readback::GuestSync sync) {
  SubmitResolveOutput();
  if (memexport_deferred_.ShouldFlush(sync)) {
    FlushDeferredMemexportReadback();
  }
  if (shared_memory_ && shared_memory_->IsZeroCopy()) {
    // Output awaited at sync points is queued completion work; coherency requests do not await
    // it before this.
    if (zero_copy::AwaitsCompletionsAtSync(sync)) {
      AwaitGpuCompletionsBeforeGuestWrite();
    }
    if (zero_copy::AwaitsRecordedWorkAtSync(sync,
                                            GetXenosSettings().zero_copy_await_gpu_reads.Get()) &&
        GetGpuSubmissionOfRecordedWork() > submission_completed_) {
      CheckSubmissionFence(GetGpuSubmissionOfRecordedWork());
    }
  }
}

void D3D12CommandProcessor::SubmitBeforeGuestWrite() {
  // Before the guest can learn the GPU got past a resolve, so an access can copy its output.
  SubmitResolveOutput();
}

void D3D12CommandProcessor::PrepareForWait(bool is_memory, u32 address, u32 attempt) {
  CommandProcessor::PrepareForWait(is_memory, address, attempt);
  // GPU output polled for in guest memory lands only once its submission runs.
  if (shared_memory_ && shared_memory_->IsZeroCopy() &&
      zero_copy::SubmitsForMemoryWait(is_memory, attempt, submission_open_)) {
    EndSubmission(false);
  }
}

void D3D12CommandProcessor::AwaitZeroCopyOutput(zero_copy::OutputAwait await) {
  switch (zero_copy::GetZeroCopyOutputAwait(await,
                                            GetXenosSettings().zero_copy_unordered_output.Get())) {
    case zero_copy::OutputAwait::kNone:
      break;
    case zero_copy::OutputAwait::kAtSync:
      // The next guest memory write, fence or interrupt awaits queued completion work.
      RunOnGpuCompletion([](bool) {});
      break;
    case zero_copy::OutputAwait::kNow:
      CheckSubmissionFence(submission_current_);
      break;
  }
}

void D3D12CommandProcessor::NoteZeroCopyGuestWrite(u32 address, u32 length) {
  if (!length || !primitive_processor_) {
    return;
  }
  // Conversions made until the commands complete read the old bytes, so they are dropped then too.
  address &= kPhysicalAddressMask;
  primitive_processor_->OnPhysicalWrite({address, length}, true);
  zero_copy_pending_writes_.Add(GetGpuSubmissionOfRecordedWork(), address, length);
}

bool D3D12CommandProcessor::IssueCopy() {
  const bool result = IssueResolve();
  // A destination the CPU read recently is submitted now, outside the debug marker.
  if (resolve_read_watch_ && resolve_read_watch_->TakeSubmitRequest()) {
    SubmitResolveOutput();
  }
  return result;
}

bool D3D12CommandProcessor::IssueResolve() {
  REX_PROFILE_SCOPE("gpu");
  ReadbackResolveMode readback_mode =
      GetReadbackResolveMode(GetD3D12Settings().readback_resolve.Get());
  // A resolve read back to guest memory must land after older export output staged there.
  if (readback_mode != ReadbackResolveMode::kDisabled) {
    FlushDeferredMemexportReadback();
  } else {
    FlushDeferredMemexportBeforeGuestRead(nullptr);
  }
  if (!BeginSubmission(true)) {
    return false;
  }
  struct DebugMarkerScope {
    D3D12CommandProcessor& processor;
    ~DebugMarkerScope() { processor.PopDebugMarker(); }
  };
  if (debug_markers_enabled_) {
    PushDebugMarker("%s", debug_markers::ResolveLabel(*register_file_).c_str());
  }
  DebugMarkerScope debug_marker_scope{*this};
  if (readback_mode == ReadbackResolveMode::kDisabled) {
    u32 written_address, written_length;
    bool written_scaled;
    if (!render_target_cache_->Resolve(physical_memory_, *shared_memory_, *texture_cache_,
                                       written_address, written_length, &written_scaled)) {
      return false;
    }
    // Unscaled resolves into imported guest memory change it even without readback.
    if (shared_memory_->IsZeroCopy() && !written_scaled && written_length) {
      NoteZeroCopyGuestWrite(written_address, written_length);
      AwaitZeroCopyOutput(zero_copy::GetResolveAwait(readback_mode));
    }
    return true;
  }
  if (readback_mode == ReadbackResolveMode::kOnAccess && write_watch_.GetReadWatch()) {
    return IssueCopyOnAccessPath();
  }
  if (shared_memory_->IsZeroCopy()) {
    return IssueCopyZeroCopyPath(readback_mode);
  }
  return IssueCopyReadbackResolvePath();
}

bool D3D12CommandProcessor::IssueCopyOnAccessPath() {
  u32 written_address, written_length;
  bool written_scaled;
  if (!render_target_cache_->Resolve(physical_memory_, *shared_memory_, *texture_cache_,
                                     written_address, written_length, &written_scaled)) {
    return false;
  }
  if (!written_length || !GetPhysicalForWrite(physical_memory_, written_address, written_length)) {
    return true;
  }
  // A scaled resolve reaches the shared memory buffer through its downscale, in whole 1x tiles.
  u32 copied_length = written_length;
  if (written_scaled) {
    if (RecordResolveDownscale(written_address, written_length, copied_length)) {
      if (!MirrorResolveDownscale(written_address, copied_length)) {
        copied_length = 0;
      }
      EndResolveDownscale();
    } else {
      copied_length = 0;
    }
  }
  if (shared_memory_->IsZeroCopy()) {
    if (copied_length) {
      NoteZeroCopyGuestWrite(written_address, copied_length);
    }
    AwaitZeroCopyOutput(zero_copy::GetResolveAwait(ReadbackResolveMode::kOnAccess));
  }
  NoteResolveForAccess(written_address, copied_length ? copied_length : written_length,
                       submission_current_, copied_length != 0);
  return true;
}

void D3D12CommandProcessor::SubmitResolveOutput() {
  if (resolve_read_watch_ && resolve_read_watch_->HasUnsubmittedOutput() && submission_open_) {
    EndSubmission(false);
  }
}

bool D3D12CommandProcessor::CopyResolveOutputToGuest(std::span<const PhysicalRange> ranges) {
  if (ranges.empty()) {
    return false;
  }
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  // With zero copy the resolve wrote guest memory itself, so the copy only waits for it.
  if (shared_memory_->IsZeroCopy()) {
    return resolve_access_readback_.AwaitQueue(provider.GetDevice(), provider.GetDirectQueue());
  }
  return resolve_access_readback_.Copy(
      provider.GetDevice(), provider.GetDirectQueue(), shared_memory_->GetBuffer(), ranges,
      provider.GetHeapFlagCreateNotZeroed(), AlignReadbackBufferSize, [this](PhysicalRange range) {
        // Through the raw physical view, which no watch protects.
        return GetPhysicalForWriteback(physical_memory_, primitive_processor_.get(), range.address,
                                       range.length);
      });
}

bool D3D12CommandProcessor::IsWrittenByGPU(PhysicalRange range) const {
  return shared_memory_->IsRangeGPUWritten(shared_memory_->AcquireLock(),
                                           range.address & kPhysicalAddressMask, range.length);
}

bool D3D12CommandProcessor::IssueCopyZeroCopyPath(ReadbackResolveMode readback_mode) {
  u32 written_address, written_length;
  bool written_scaled;
  if (!render_target_cache_->Resolve(physical_memory_, *shared_memory_, *texture_cache_,
                                     written_address, written_length, &written_scaled)) {
    return false;
  }
  if (!written_length) {
    return true;
  }
  // A scaled resolve reaches guest memory through its downscale, unscaled ones write it already.
  if (written_scaled) {
    u32 downscaled_length;
    if (!RecordResolveDownscale(written_address, written_length, downscaled_length)) {
      return true;
    }
    const bool mirrored = MirrorResolveDownscale(written_address, downscaled_length);
    EndResolveDownscale();
    if (!mirrored) {
      return true;
    }
    written_length = downscaled_length;
  }
  NoteZeroCopyGuestWrite(written_address, written_length);
  AwaitZeroCopyOutput(zero_copy::GetResolveAwait(readback_mode));
  return true;
}

bool D3D12CommandProcessor::IssueCopyReadbackResolvePath() {
  u32 written_address, written_length;
  bool written_scaled;
  if (!render_target_cache_->Resolve(physical_memory_, *shared_memory_, *texture_cache_,
                                     written_address, written_length, &written_scaled)) {
    return false;
  }

  if (!written_length) {
    return true;
  }

  if (!GetPhysicalForWrite(physical_memory_, written_address, written_length)) {
    return true;
  }

  u64 resolve_key = BuildReadbackResolveKey(written_address, written_length);
  ReadbackBuffer& rb = readback_buffers_[resolve_key];
  rb.last_used_frame = frame_current_;

  u32 write_index = rb.current_index;
  u32 size = AlignReadbackBufferSize(written_length);

  if (size > rb.sizes[write_index]) {
    const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer = nullptr;
    if (FAILED(device->CreateCommittedResource(
            &gpu::d3d12::objects::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      REXGPU_FAIL(true, "Failed to create a {} MB readback buffer", size >> 20);
    }
    // The old buffer may still be the target of an earlier copy.
    RetireReadbackSlot(rb, write_index);
    rb.buffers[write_index] = buffer;
    rb.sizes[write_index] = size;
    D3D12_RANGE read_range = {0, size};
    if (FAILED(buffer->Map(0, &read_range, &rb.mapped_data[write_index]))) {
      REXGPU_ERROR("Failed to persistently map resolve readback buffer");
      rb.mapped_data[write_index] = nullptr;
    }
  }

  if (!rb.buffers[write_index]) {
    return true;
  }

  if (written_scaled) {
    u32 downscaled_length;
    if (!RecordResolveDownscale(written_address, written_length, downscaled_length)) {
      return true;
    }
    deferred_command_list_.D3DCopyBufferRegion(rb.buffers[write_index], 0,
                                               resolve_downscale_buffer_.Get(), 0, written_length);
    // Shared memory gets the 1x output too, where an unscaled resolve would have written it.
    if (GetXenosSettings().readback_resolve_mirror.Get()) {
      MirrorResolveDownscale(written_address, downscaled_length);
    }
    EndResolveDownscale();
  } else {
    shared_memory_->UseAsCopySource();
    SubmitBarriers();
    ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
    deferred_command_list_.D3DCopyBufferRegion(rb.buffers[write_index], 0, shared_memory_buffer,
                                               written_address, written_length);
  }
  rb.submission_written[write_index] = submission_current_;
  rb.written_size[write_index] = written_length;

  ReadbackResolveMode readback_mode =
      GetReadbackResolveMode(GetD3D12Settings().readback_resolve.Get());
  const u32 previous_index = 1 - write_index;
  readback::SlotView previous_slot;
  previous_slot.mapped = rb.buffers[previous_index] && rb.mapped_data[previous_index];
  previous_slot.size = rb.sizes[previous_index];
  previous_slot.written_size = rb.written_size[previous_index];
  previous_slot.submission_written = rb.submission_written[previous_index];
  CheckSubmissionFence(0);
  const readback::ResolveReadPlan read_plan = readback::PlanResolveRead(
      readback_mode, previous_slot, written_length, submission_completed_, submission_current_);
  rb.current_index = previous_index;

  u32 read_index = write_index;
  switch (read_plan.source) {
    case readback::ResolveReadSource::kNone:
      return true;
    case readback::ResolveReadSource::kWrittenSlot:
      if (!AwaitAllQueueOperationsCompletion()) {
        return true;
      }
      break;
    case readback::ResolveReadSource::kPreviousSlot:
      // Never read a slot whose copy is still in flight.
      if (read_plan.await_submission) {
        CheckSubmissionFence(read_plan.await_submission);
        if (submission_completed_ < read_plan.await_submission) {
          return true;
        }
      }
      read_index = previous_index;
      break;
  }

  if (rb.buffers[read_index] && written_length <= rb.sizes[read_index] &&
      rb.mapped_data[read_index]) {
    u8* destination = GetPhysicalForWriteback(physical_memory_, primitive_processor_.get(),
                                              written_address, written_length);
    if (destination) {
      std::memcpy(destination, static_cast<u8*>(rb.mapped_data[read_index]), written_length);
    }
  }
  return true;
}

bool D3D12CommandProcessor::RecordResolveDownscale(u32 written_address, u32 written_length,
                                                   u32& downscaled_length_out) {
  downscaled_length_out = 0;
  if (!resolve_downscale_pipeline_ || !resolve_downscale_root_signature_) {
    return false;
  }

  xenos::reg::RB_COPY_DEST_INFO copy_dest_info =
      register_file_->Get<xenos::reg::RB_COPY_DEST_INFO>();
  const xenos::FormatInfo* format_info =
      xenos::FormatInfo::Get(static_cast<u32>(copy_dest_info.copy_dest_format));
  u32 bits_per_pixel = format_info->bits_per_pixel;
  if (bits_per_pixel != 8 && bits_per_pixel != 16 && bits_per_pixel != 32 && bits_per_pixel != 64 &&
      bits_per_pixel != 128) {
    return false;
  }

  u32 pixel_size_log2;
  if (!rex::bit_scan_forward(bits_per_pixel >> 3, &pixel_size_log2)) {
    return false;
  }
  const ResolveDownscaleSetup setup =
      GetResolveDownscaleSetup(pixel_size_log2, texture_cache_->GetDrawResolutionScaleX(),
                               texture_cache_->GetDrawResolutionScaleY(),
                               GetXenosSettings().readback_resolve_half_pixel_offset.Get());
  u32 tile_size_1x = GetResolveDownscaleTileSize(setup.pixel_size_log2);
  u32 tile_count = written_length / tile_size_1x;
  if (!tile_count) {
    return false;
  }

  u32 scaled_length = static_cast<u32>(texture_cache_->GetCurrentScaledResolveRangeLength());
  u64 scaled_address = texture_cache_->GetCurrentScaledResolveRangeStart();
  if (!scaled_length) {
    return false;
  }

  if (!RequestResolveDownscaleBuffer(written_length)) {
    return false;
  }

  ID3D12Resource* scaled_resolve_buffer = texture_cache_->GetCurrentScaledResolveBufferResource();
  size_t scaled_resolve_buffer_index = texture_cache_->GetCurrentScaledResolveBufferIndex();
  if (!scaled_resolve_buffer) {
    return false;
  }
  u64 scaled_buffer_base = static_cast<u64>(scaled_resolve_buffer_index) << 30;
  // The current range starts at the copy destination base, which may precede the written range.
  u32 scale_area =
      texture_cache_->GetDrawResolutionScaleX() * texture_cache_->GetDrawResolutionScaleY();
  u64 written_scaled_address = static_cast<u64>(written_address) * scale_area;
  u64 source_length = static_cast<u64>(tile_count) * tile_size_1x * scale_area;
  if (scaled_address < scaled_buffer_base || written_scaled_address < scaled_address ||
      written_scaled_address + source_length > scaled_address + scaled_length ||
      (written_scaled_address & (D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT - 1))) {
    return false;
  }
  u64 source_offset = written_scaled_address - scaled_buffer_base;

  PushUAVBarrier(scaled_resolve_buffer);
  texture_cache_->TransitionCurrentScaledResolveRange(
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (!DispatchResolveDownscale(setup, scaled_resolve_buffer, source_offset,
                                static_cast<u32>(source_length), 0, tile_count * tile_size_1x)) {
    return false;
  }

  PushUAVBarrier(resolve_downscale_buffer_.Get());
  PushTransitionBarrier(resolve_downscale_buffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE);
  SubmitBarriers();
  downscaled_length_out = tile_count * tile_size_1x;
  return true;
}

ID3D12Resource* D3D12CommandProcessor::RequestResolveDownscaleBuffer(u32 size) {
  size = AlignReadbackBufferSize(size);
  if (size <= resolve_downscale_buffer_size_) {
    return resolve_downscale_buffer_.Get();
  }
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, size,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource* buffer = nullptr;
  if (FAILED(provider.GetDevice()->CreateCommittedResource(
          &gpu::d3d12::objects::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
          &buffer_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&buffer)))) {
    REXGPU_FAIL(nullptr, "Failed to create a {} MB resolve downscale buffer", size >> 20);
  }
  if (resolve_downscale_buffer_) {
    resources_for_deletion_.emplace_back(GetCurrentSubmission(),
                                         resolve_downscale_buffer_.Detach());
  }
  resolve_downscale_buffer_.Attach(buffer);
  resolve_downscale_buffer_size_ = size;
  return buffer;
}

bool D3D12CommandProcessor::DispatchResolveDownscale(const ResolveDownscaleSetup& setup,
                                                     ID3D12Resource* scaled_buffer,
                                                     u64 scaled_offset, u32 scaled_length,
                                                     u32 dest_offset, u32 dest_length) {
  if (!CanDispatchResolveDownscale() || !resolve_downscale_buffer_) {
    return false;
  }
  gpu::d3d12::objects::DescriptorCPUGPUHandlePair descriptors[2];
  if (!RequestOneUseSingleViewDescriptors(2, descriptors)) {
    return false;
  }
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  // The kept sample of 16-byte pixels is a multiple of 16 bytes from the start.
  gpu::d3d12::objects::CreateBufferRawSRV(
      device, descriptors[0].first, scaled_buffer,
      rex::RoundUpPow2(scaled_length - setup.source_offset,
                       static_cast<u32>(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)),
      scaled_offset + setup.source_offset);
  gpu::d3d12::objects::CreateBufferRawUAV(
      device, descriptors[1].first, resolve_downscale_buffer_.Get(),
      rex::RoundUpPow2(dest_length, static_cast<u32>(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)),
      dest_offset);
  SubmitBarriers();

  SetExternalPipeline(resolve_downscale_pipeline_.Get());
  deferred_command_list_.D3DSetComputeRootSignature(resolve_downscale_root_signature_.Get());
  // The view drops the writes of the last tile past the end.
  const u32 tile_size = GetResolveDownscaleTileSize(setup.pixel_size_log2);
  const u32 tile_count = (dest_length + (tile_size - 1)) / tile_size;
  ResolveDownscaleConstants constants;
  constants.scale_x = setup.scale_x;
  constants.scale_y = setup.scale_y;
  constants.pixel_size_log2 = setup.pixel_size_log2;
  constants.tile_count = tile_count;
  constants.half_pixel_offset = setup.half_pixel_offset;
  deferred_command_list_.D3DSetComputeRoot32BitConstants(
      static_cast<UINT>(ResolveDownscaleRootParameter::kConstants), sizeof(constants) / sizeof(u32),
      &constants, 0);
  deferred_command_list_.D3DSetComputeRootDescriptorTable(
      static_cast<UINT>(ResolveDownscaleRootParameter::kSource), descriptors[0].second);
  deferred_command_list_.D3DSetComputeRootDescriptorTable(
      static_cast<UINT>(ResolveDownscaleRootParameter::kDestination), descriptors[1].second);
  deferred_command_list_.D3DDispatch(tile_count, 1, 1);
  return true;
}

bool D3D12CommandProcessor::MirrorResolveDownscale(u32 written_address, u32 length) {
  if (!length || !shared_memory_->RequestRange(written_address, length)) {
    return false;
  }
  shared_memory_->UseAsCopyDestination();
  SubmitBarriers();
  deferred_command_list_.D3DCopyBufferRegion(shared_memory_->GetBuffer(), written_address,
                                             resolve_downscale_buffer_.Get(), 0, length);
  texture_cache_->MarkScaledResolveMirrored(written_address, length);
  return true;
}

void D3D12CommandProcessor::EndResolveDownscale() {
  PushTransitionBarrier(resolve_downscale_buffer_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  texture_cache_->TransitionCurrentScaledResolveRange(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  SubmitBarriers();
}

void D3D12CommandProcessor::CheckSubmissionFence(u64 await_submission) {
  // Nothing completes after a removal, so queued work is never known to have completed.
  if (device_removed_) {
    gpu_completion_queue_.Cancel();
    return;
  }

  auto wait_for_fence_event = [this]() {
    REX_PROFILE_SCOPE("gpu");
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    const u64 wait_start = rex::Clock::GetHostTickCount();
#endif
    WaitForSingleObject(fence_completion_event_, INFINITE);
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    REX_PERF_ADD("gpu_wait_us", HostMicrosecondsSince(wait_start));
#endif
  };
  if (await_submission >= submission_current_) {
    if (submission_open_) {
      EndSubmission(false);
    }
    // Queue operations done outside a submission, or after a failed end, must be awaited here.
    if (queue_operations_done_since_submission_signal_) {
      UINT64 fence_value = ++queue_operations_since_submission_fence_last_;
      ID3D12CommandQueue* direct_queue = GetD3D12Provider().GetDirectQueue();
      if (SUCCEEDED(direct_queue->Signal(queue_operations_since_submission_fence_, fence_value) &&
                    SUCCEEDED(queue_operations_since_submission_fence_->SetEventOnCompletion(
                        fence_value, fence_completion_event_)))) {
        REX_PERF_INC("command_buffer_stalls");
        wait_for_fence_event();
        queue_operations_done_since_submission_signal_ = false;
      } else {
        REXGPU_ERROR(
            "Failed to await a queue operation completion outside a submission "
            "Direct3D 12 fence");
      }
    }
    // A submission is not ended if not started or if ending failed, so clamp the index.
    await_submission = submission_current_ - 1;
  }

  u64 submission_completed_before = submission_completed_;
  submission_completed_ = submission_fence_->GetCompletedValue();
  if (submission_completed_ < await_submission) {
    if (SUCCEEDED(
            submission_fence_->SetEventOnCompletion(await_submission, fence_completion_event_))) {
      REX_PERF_INC("command_buffer_stalls");
      wait_for_fence_event();
      submission_completed_ = submission_fence_->GetCompletedValue();
    }
  }
  if (submission_completed_ == UINT64_MAX) {
    // A removed device reports UINT64_MAX as completed, though the GPU never ran the rest.
    submission_completed_ = submission_completed_before;
    OnDeviceRemoved(GetD3D12Provider().GetDevice());
    gpu_completion_queue_.Cancel();
    return;
  }
  if (submission_completed_ < await_submission) {
    REXGPU_ERROR("Failed to await a submission completion Direct3D 12 fence");
  }
  if (submission_completed_ <= submission_completed_before) {
    return;
  }
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  if (gpu_timing_) {
    CollectGPUTimestamps(submission_completed_before, submission_completed_);
  }
#endif

  while (command_allocator_submitted_first_) {
    if (command_allocator_submitted_first_->last_usage_submission > submission_completed_) {
      break;
    }
    if (command_allocator_writable_last_) {
      command_allocator_writable_last_->next = command_allocator_submitted_first_;
    } else {
      command_allocator_writable_first_ = command_allocator_submitted_first_;
    }
    command_allocator_writable_last_ = command_allocator_submitted_first_;
    command_allocator_submitted_first_ = command_allocator_submitted_first_->next;
    command_allocator_writable_last_->next = nullptr;
  }
  if (!command_allocator_submitted_first_) {
    command_allocator_submitted_last_ = nullptr;
  }

  while (!view_bindless_one_use_descriptors_.empty()) {
    if (view_bindless_one_use_descriptors_.front().second > submission_completed_) {
      break;
    }
    ReleaseViewBindlessDescriptorImmediately(view_bindless_one_use_descriptors_.front().first);
    view_bindless_one_use_descriptors_.pop_front();
  }

  while (!resources_for_deletion_.empty()) {
    if (resources_for_deletion_.front().first > submission_completed_) {
      break;
    }
    resources_for_deletion_.front().second->Release();
    resources_for_deletion_.pop_front();
  }

  if (!zero_copy_pending_writes_.empty()) {
    zero_copy_pending_writes_.Retire(submission_completed_, [this](u32 address, u32 length) {
      if (primitive_processor_) {
        primitive_processor_->OnPhysicalWrite({address, length}, true);
      }
    });
  }
  RetireGpuCompletions(submission_completed_);

  shared_memory_->CompletedSubmissionUpdated();

  render_target_cache_->CompletedSubmissionUpdated();

  primitive_processor_->CompletedSubmissionUpdated();

  texture_cache_->CompletedSubmissionUpdated(submission_completed_);
}

void D3D12CommandProcessor::OnDeviceRemoved(ID3D12Device* device) {
  if (device_removed_) {
    return;
  }
  device_removed_ = true;
  HRESULT device_removed_reason = device->GetDeviceRemovedReason();
  if (SUCCEEDED(device_removed_reason)) {
    device_removed_reason = DXGI_ERROR_DEVICE_REMOVED;
  }
  LogDeviceRemovalDiagnostics(device, device_removed_reason);
  if (graphics_system_) {
    graphics_system_->OnHostGPULossFromAnyThread(device_removed_reason !=
                                                 DXGI_ERROR_DEVICE_REMOVED);
  }
}

void D3D12CommandProcessor::LogDeviceRemovalDiagnostics(ID3D12Device* device, HRESULT reason) {
  const char* reason_str = "Unknown";
  switch (reason) {
    case DXGI_ERROR_DEVICE_HUNG:
      reason_str = "DEVICE_HUNG (TDR, GPU command took too long)";
      break;
    case DXGI_ERROR_DEVICE_REMOVED:
      reason_str = "DEVICE_REMOVED (driver internal error or hot-unplug)";
      break;
    case DXGI_ERROR_DEVICE_RESET:
      reason_str = "DEVICE_RESET (bad GPU command)";
      break;
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
      reason_str = "DRIVER_INTERNAL_ERROR";
      break;
    case DXGI_ERROR_INVALID_CALL:
      reason_str = "INVALID_CALL";
      break;
    default:
      break;
  }
  REXGPU_ERROR("D3D12 device removed: HRESULT 0x{:08X}, {}", static_cast<unsigned>(reason),
               reason_str);

  Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> dred;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) {
    return;
  }

  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
  if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs))) {
    for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode; node;
         node = node->pNext) {
      if (!node->pLastBreadcrumbValue || !node->pCommandHistory ||
          *node->pLastBreadcrumbValue == 0) {
        continue;
      }
      REXGPU_ERROR("DRED breadcrumb: completed {} of {} ops", *node->pLastBreadcrumbValue,
                   node->BreadcrumbCount);
      u32 last = std::min(*node->pLastBreadcrumbValue, node->BreadcrumbCount);
      u32 start = last > 3 ? last - 3 : 0;
      u32 end = std::min(last + 1, node->BreadcrumbCount);
      for (u32 i = start; i < end; i++) {
        REXGPU_ERROR("  [{}] op type {}{}", i, static_cast<int>(node->pCommandHistory[i]),
                     i == last ? " <-- FAULT" : "");
      }
    }
  }

  D3D12_DRED_PAGE_FAULT_OUTPUT page_fault = {};
  if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&page_fault)) && page_fault.PageFaultVA != 0) {
    REXGPU_ERROR("DRED page fault at VA 0x{:016X}", page_fault.PageFaultVA);
  }
}

bool D3D12CommandProcessor::BeginSubmission(bool is_guest_command) {
  REX_PROFILE_SCOPE("gpu");

  if (device_removed_) {
    return false;
  }

  bool is_opening_frame = is_guest_command && !frame_open_;
  if (submission_open_ && !is_opening_frame) {
    return true;
  }

  ID3D12Device* device = GetD3D12Provider().GetDevice();
  if (FAILED(device->GetDeviceRemovedReason())) {
    OnDeviceRemoved(device);
    return false;
  }

  CheckSubmissionFence(is_opening_frame ? closed_frame_submissions_[frame_current_ % kQueueFrames]
                                        : 0);
  if (is_opening_frame) {
    frame_completed_ = std::max(frame_current_, static_cast<u64>(kQueueFrames)) - kQueueFrames;
    for (u64 frame = frame_completed_ + 1; frame < frame_current_; ++frame) {
      if (closed_frame_submissions_[frame % kQueueFrames] > submission_completed_) {
        break;
      }
      frame_completed_ = frame;
    }
  }

  if (!submission_open_) {
    submission_open_ = true;

    deferred_command_list_.Reset();

    ff_viewport_update_needed_ = true;
    ff_scissor_update_needed_ = true;
    ff_blend_factor_update_needed_ = true;
    ff_stencil_ref_update_needed_ = true;
    ff_depth_bias_update_needed_ = true;
    host_viewport_cache_.Invalidate();
    current_guest_pipeline_ = nullptr;
    current_external_pipeline_ = nullptr;
    current_graphics_root_signature_ = nullptr;
    current_graphics_root_up_to_date_ = 0;
    if (bindless_resources_used_) {
      deferred_command_list_.SetDescriptorHeaps(view_bindless_heap_,
                                                sampler_bindless_heap_current_);
    } else {
      view_bindful_heap_current_ = nullptr;
      sampler_bindful_heap_current_ = nullptr;
    }
    primitive_topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    current_sample_positions_ = xenos::MSAASamples::k1X;
    current_sample_positions_at_pixel_center_ = false;

    render_target_cache_->BeginSubmission();

    primitive_processor_->BeginSubmission();

    texture_cache_->BeginSubmission(submission_current_);

    // An occlusion query spanning submissions continues here.
    ZpdHost zpd_host(*this);
    zpd_lifecycle_.OnSubmissionBegin(zpd_host);
  }

  if (is_opening_frame) {
    frame_open_ = true;

    std::memset(current_float_constant_map_vertex_, 0, sizeof(current_float_constant_map_vertex_));
    std::memset(current_float_constant_map_pixel_, 0, sizeof(current_float_constant_map_pixel_));
    cbuffer_binding_system_.up_to_date = false;
    cbuffer_binding_float_vertex_.up_to_date = false;
    cbuffer_binding_float_pixel_.up_to_date = false;
    cbuffer_binding_bool_loop_.up_to_date = false;
    cbuffer_binding_fetch_.up_to_date = false;
    current_shared_memory_binding_is_uav_.reset();
    if (bindless_resources_used_) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    } else {
      draw_view_bindful_heap_index_ = gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      draw_sampler_bindful_heap_index_ = gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      bindful_textures_written_vertex_ = false;
      bindful_textures_written_pixel_ = false;
      bindful_samplers_written_vertex_ = false;
      bindful_samplers_written_pixel_ = false;
    }

    constant_buffer_pool_->Reclaim(frame_completed_);
    if (!bindless_resources_used_) {
      view_bindful_heap_pool_->Reclaim(frame_completed_);
      sampler_bindful_heap_pool_->Reclaim(frame_completed_);
    }
    EvictOldReadbackBuffers(readback_buffers_);
    EvictOldReadbackBuffers(memexport_readback_buffers_);

    primitive_processor_->BeginFrame();

    texture_cache_->BeginFrame();
  }

  return true;
}

bool D3D12CommandProcessor::EndSubmission(bool is_swap) {
  REX_PROFILE_SCOPE("gpu");
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();

  if (submission_open_ && !command_allocator_writable_first_) {
    ID3D12CommandAllocator* command_allocator;
    if (FAILED(provider.GetDevice()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                            IID_PPV_ARGS(&command_allocator)))) {
      REXGPU_ERROR("Failed to create a command allocator");
      // The submission cannot be skipped, as resources would be left in an undefined state.
      return false;
    }
    command_allocator_writable_first_ = new CommandAllocator;
    command_allocator_writable_first_->command_allocator = command_allocator;
    command_allocator_writable_first_->last_usage_submission = 0;
    command_allocator_writable_first_->next = nullptr;
    command_allocator_writable_last_ = command_allocator_writable_first_;
  }

  bool is_closing_frame = is_swap && frame_open_;

  if (is_closing_frame) {
    texture_cache_->EndFrame();

    primitive_processor_->EndFrame();
  }

  if (submission_open_) {
    REX_ASSERT(!scratch_buffer_used_);

    // A survey's query cannot span command lists, so the survey stays visible.
    InterruptVizSurvey();

    // A query spanning command lists closes its segment here and resumes in the next one.
    ZpdHost zpd_host(*this);
    if (zpd_lifecycle_.OnSubmissionEnd(zpd_host)) {
      REX_PERF_INC("zpd_query_splits");
    }

    if (active_occlusion_query_.valid && occlusion_query_heap_) {
      EndZpdHostQuery(active_occlusion_query_.host_index, false);
      active_occlusion_query_ = {};
    }

    pipeline_cache_->EndSubmission();

    // Resources with queued barriers may be destroyed between frames, so submit barriers now.
    SubmitBarriers();

    ID3D12CommandQueue* direct_queue = provider.GetDirectQueue();

    // ExecuteCommandLists boundaries are full UAV and aliasing barriers, so use one list per call.
    ID3D12CommandAllocator* command_allocator =
        command_allocator_writable_first_->command_allocator;
    command_allocator->Reset();
    command_list_->Reset(command_allocator, nullptr);
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    const u32 timestamp_slot = gpu_timing_
                                   ? gpu_timestamp_ring_.BeginSubmission(submission_current_)
                                   : GPUTimestampRing::kNoSlot;
    if (timestamp_slot != GPUTimestampRing::kNoSlot) {
      command_list_->EndQuery(gpu_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                              2 * timestamp_slot);
    }
#endif
    deferred_command_list_.Execute(command_list_, command_list_1_);
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    if (timestamp_slot != GPUTimestampRing::kNoSlot) {
      command_list_->EndQuery(gpu_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                              2 * timestamp_slot + 1);
      command_list_->ResolveQueryData(gpu_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                      2 * timestamp_slot, 2, gpu_timestamp_readback_.Get(),
                                      2 * sizeof(u64) * timestamp_slot);
    }
#endif
    command_list_->Close();
    ID3D12CommandList* execute_command_lists[] = {command_list_};
    direct_queue->ExecuteCommandLists(1, execute_command_lists);
    REX_PERF_INC("gpu_submissions");
    command_allocator_writable_first_->last_usage_submission = submission_current_;
    if (command_allocator_submitted_last_) {
      command_allocator_submitted_last_->next = command_allocator_writable_first_;
    } else {
      command_allocator_submitted_first_ = command_allocator_writable_first_;
    }
    command_allocator_submitted_last_ = command_allocator_writable_first_;
    command_allocator_writable_first_ = command_allocator_writable_first_->next;
    command_allocator_submitted_last_->next = nullptr;
    if (!command_allocator_writable_first_) {
      command_allocator_writable_last_ = nullptr;
    }

    direct_queue->Signal(submission_fence_, submission_current_);
    OnResolveOutputSubmitted(submission_current_);
    ++submission_current_;

    submission_open_ = false;

    queue_operations_done_since_submission_signal_ = false;
  }

  if (is_closing_frame) {
    if (GetXenosSettings().clear_memory_page_state.Get() && shared_memory_) {
      shared_memory_->SetSystemPageFlagsValidWithGPUDataWritten();
    }
    frame_open_ = false;
    closed_frame_submissions_[(frame_current_++) % kQueueFrames] = submission_current_ - 1;
    // Export output no sync point asked for does not stay staged past the frame.
    if (!submission_open_) {
      OnGuestSync(readback::GuestSync::kFrameEnd);
    }

    if (cache_clear_requested_ && AwaitAllQueueOperationsCompletion()) {
      cache_clear_requested_ = false;

      ClearCommandAllocatorCache();

      gpu::d3d12::objects::ReleaseAndNull(scratch_buffer_);
      scratch_buffer_size_ = 0;

      if (bindless_resources_used_) {
        texture_cache_bindless_sampler_map_.clear();
        for (const auto& sampler_bindless_heap_overflowed : sampler_bindless_heaps_overflowed_) {
          sampler_bindless_heap_overflowed.first->Release();
        }
        sampler_bindless_heaps_overflowed_.clear();
        sampler_bindless_heap_allocated_ = 0;
      } else {
        sampler_bindful_heap_pool_->ClearCache();
        view_bindful_heap_pool_->ClearCache();
      }
      constant_buffer_pool_->ClearCache();

      texture_cache_->ClearCache();

      // Root signatures are not cleared, as the pipelines that reference them are not destroyed.

      primitive_processor_->ClearCache();

      render_target_cache_->ClearCache();

      shared_memory_->ClearCache();
    }
  }

  return true;
}

void D3D12CommandProcessor::ClearCommandAllocatorCache() {
  while (command_allocator_submitted_first_) {
    auto next = command_allocator_submitted_first_->next;
    command_allocator_submitted_first_->command_allocator->Release();
    delete command_allocator_submitted_first_;
    command_allocator_submitted_first_ = next;
  }
  command_allocator_submitted_last_ = nullptr;
  while (command_allocator_writable_first_) {
    auto next = command_allocator_writable_first_->next;
    command_allocator_writable_first_->command_allocator->Release();
    delete command_allocator_writable_first_;
    command_allocator_writable_first_ = next;
  }
  command_allocator_writable_last_ = nullptr;
}

void D3D12CommandProcessor::UpdateFixedFunctionState(
    const draw_state::HostViewport& viewport_info, const draw_state::Scissor& scissor,
    bool primitive_polygonal, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
    u32 normalized_color_mask, u32 bound_depth_and_color_render_target_bits) {
  REX_PROFILE_SCOPE("gpu");

  D3D12_VIEWPORT viewport;
  viewport.TopLeftX = static_cast<f32>(viewport_info.xy_offset[0]);
  viewport.TopLeftY = static_cast<f32>(viewport_info.xy_offset[1]);
  viewport.Width = static_cast<f32>(viewport_info.xy_extent[0]);
  viewport.Height = static_cast<f32>(viewport_info.xy_extent[1]);
  viewport.MinDepth = viewport_info.z_min;
  viewport.MaxDepth = viewport_info.z_max;
  SetViewport(viewport);

  D3D12_RECT scissor_rect;
  scissor_rect.left = static_cast<LONG>(scissor.offset[0]);
  scissor_rect.top = static_cast<LONG>(scissor.offset[1]);
  scissor_rect.right = static_cast<LONG>(scissor.offset[0]) + static_cast<LONG>(scissor.extent[0]);
  scissor_rect.bottom = static_cast<LONG>(scissor.offset[1]) + static_cast<LONG>(scissor.extent[1]);
  SetScissorRect(scissor_rect);

  if (render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    const xenos::RegisterFile& regs = *register_file_;

    f32 blend_factor[4];
    draw_state::GetHostBlendConstant(
        regs, normalized_color_mask, bound_depth_and_color_render_target_bits,
        GetD3D12Provider().IsAlphaBlendFactorSupported(), blend_factor);
    // Bit pattern comparison instead of != so NaN does not invalidate it on every draw.
    ff_blend_factor_update_needed_ |= !AreBitsEqual(ff_blend_factor_, blend_factor);
    if (ff_blend_factor_update_needed_) {
      std::memcpy(ff_blend_factor_, blend_factor, sizeof(f32) * 4);
      deferred_command_list_.D3DOMSetBlendFactor(ff_blend_factor_);
      ff_blend_factor_update_needed_ = false;
    }

    // Xenos has a stencil reference for each face. Where the device has them too (D3D12 options
    // 14), a draw with back faces gets RB_STENCILREFMASK_BF's reference for them, as in the Vulkan
    // backend. Otherwise there is one reference for both faces, the back one only when drawing
    // only back faces.
    u32 stencil_ref =
        regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK).stencilref;
    u32 stencil_ref_back = stencil_ref;
    if (primitive_polygonal && normalized_depth_control.backface_enable) {
      stencil_ref_back =
          regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK_BF).stencilref;
    }
    if (!GetD3D12Provider().IsIndependentFrontAndBackStencilRefMaskSupported()) {
      auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
      if (pa_su_sc_mode_cntl.cull_front && !pa_su_sc_mode_cntl.cull_back) {
        stencil_ref = stencil_ref_back;
      }
      stencil_ref_back = stencil_ref;
    }
    ff_stencil_ref_update_needed_ |=
        ff_stencil_ref_ != stencil_ref || ff_stencil_ref_back_ != stencil_ref_back;
    if (ff_stencil_ref_update_needed_) {
      ff_stencil_ref_ = stencil_ref;
      ff_stencil_ref_back_ = stencil_ref_back;
      if (stencil_ref == stencil_ref_back) {
        deferred_command_list_.D3DOMSetStencilRef(ff_stencil_ref_);
      } else {
        deferred_command_list_.D3DOMSetFrontAndBackStencilRef(ff_stencil_ref_,
                                                              ff_stencil_ref_back_);
      }
      ff_stencil_ref_update_needed_ = false;
    }

    // Guest pipelines have the dynamic depth bias flag here, and the pipeline is already bound.
    if (GetD3D12Provider().IsDynamicDepthBiasSupported()) {
      const draw_state::D3D10DepthBias depth_bias = draw_state::GetD3D10DepthBias(
          regs, primitive_polygonal,
          static_cast<f32>(GetXenosSettings().depth_bias_decal_clamp.Get()));
      const f32 depth_bias_constant = static_cast<f32>(depth_bias.constant);
      // The values the pipeline cache bakes without the dynamic depth bias.
      const f32 depth_bias_slope_scaled =
          depth_bias.slope_scaled *
          static_cast<f32>(std::max(render_target_cache_->GetDrawScaleX(),
                                    render_target_cache_->GetDrawScaleY()));
      ff_depth_bias_update_needed_ |=
          std::bit_cast<u32>(ff_depth_bias_) != std::bit_cast<u32>(depth_bias_constant) ||
          std::bit_cast<u32>(ff_depth_bias_slope_scaled_) !=
              std::bit_cast<u32>(depth_bias_slope_scaled);
      if (ff_depth_bias_update_needed_) {
        ff_depth_bias_ = depth_bias_constant;
        ff_depth_bias_slope_scaled_ = depth_bias_slope_scaled;
        deferred_command_list_.D3DRSSetDepthBias(ff_depth_bias_, 0.0f, ff_depth_bias_slope_scaled_);
        ff_depth_bias_update_needed_ = false;
      }
    }
  }
}

void D3D12CommandProcessor::UpdateSystemConstantValues(
    bool shared_memory_is_uav, bool primitive_polygonal,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    const draw_state::HostViewport& viewport_info, u32 used_texture_mask,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, u32 normalized_color_mask,
    i32 window_offset_tiles) {
  REX_PROFILE_SCOPE("gpu");

  const xenos::RegisterFile& regs = *register_file_;
  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<xenos::reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();
  auto rb_alpha_ref = regs.Get<f32>(xenos::Register::RB_ALPHA_REF);
  auto rb_colorcontrol = regs.Get<xenos::reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
  auto rb_stencilrefmask = regs.Get<xenos::reg::RB_STENCILREFMASK>();
  auto rb_stencilrefmask_bf =
      regs.Get<xenos::reg::RB_STENCILREFMASK>(xenos::Register::RB_STENCILREFMASK_BF);
  auto rb_surface_info = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  auto vgt_draw_initiator = regs.Get<xenos::reg::VGT_DRAW_INITIATOR>();
  u32 vgt_indx_offset = regs.Get<xenos::reg::VGT_INDX_OFFSET>().indx_offset;
  u32 vgt_max_vtx_indx = regs.Get<xenos::reg::VGT_MAX_VTX_INDX>().max_indx;
  u32 vgt_min_vtx_indx = regs.Get<xenos::reg::VGT_MIN_VTX_INDX>().min_indx;

  bool edram_rov_used =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  u32 draw_resolution_scale_x = render_target_cache_->GetDrawScaleX();
  u32 draw_resolution_scale_y = render_target_cache_->GetDrawScaleY();

  // Fully overlapping render targets are not excluded, dynamic control flow may pick one of them.
  xenos::reg::RB_COLOR_INFO color_infos[4];
  f32 rt_clamp[4][4];
  // Both UINT32_MAX when no component present in the render target is written.
  u32 rt_keep_masks[4][2];
  for (u32 i = 0; i < 4; ++i) {
    auto color_info =
        regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i]);
    color_infos[i] = color_info;
    if (edram_rov_used) {
      RenderTargetCache::GetPSIColorClampsAndKeepMasks(
          color_info.color_format, (normalized_color_mask >> (i * 4)) & 0b1111, rt_clamp[i][0],
          rt_clamp[i][1], rt_clamp[i][2], rt_clamp[i][3], rt_keep_masks[i][0], rt_keep_masks[i][1],
          render_target_cache_->IsFixed16S5Point10());
    }
  }

  // Depth and stencil are disabled if they alias a color render target.
  bool depth_stencil_enabled =
      normalized_depth_control.stencil_enable || normalized_depth_control.z_enable;
  if (edram_rov_used && depth_stencil_enabled) {
    for (u32 i = 0; i < 4; ++i) {
      if (rb_depth_info.depth_base == color_infos[i].color_base &&
          render_target_cache_->IsPSIDepthStencilDisabledByColor(
              normalized_depth_control, color_infos[i].color_format, rt_keep_masks[i][0],
              rt_keep_masks[i][1])) {
        depth_stencil_enabled = false;
        break;
      }
    }
  }

  bool dirty = false;

  u32 flags = 0;
  // A resource cannot be in UAV and read only states at once, so memexport requires a UAV.
  if (shared_memory_is_uav) {
    flags |= DXBCShaderTranslator::kSysFlagSharedMemoryIsUAV;
  }
  // VTX_XY_FMT and VTX_Z_FMT mean pre divided by W0, VTX_W0_FMT means W0 is not 1/W0.
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= DXBCShaderTranslator::kSysFlagXYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= DXBCShaderTranslator::kSysFlagZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= DXBCShaderTranslator::kSysFlagWNotReciprocal;
  }
  if (primitive_polygonal) {
    flags |= DXBCShaderTranslator::kSysFlagPrimitivePolygonal;
  }
  if (draw_state::IsPrimitiveLine(regs)) {
    flags |= DXBCShaderTranslator::kSysFlagPrimitiveLine;
  }
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= DXBCShaderTranslator::kSysFlagDepthFloat24;
  }
  xenos::CompareFunction alpha_test_function = rb_colorcontrol.alpha_test_enable
                                                   ? rb_colorcontrol.alpha_func
                                                   : xenos::CompareFunction::kAlways;
  flags |= static_cast<u32>(alpha_test_function)
           << DXBCShaderTranslator::kSysFlagAlphaPassIfLessShift;
  if (!render_target_cache_->IsGammaRenderTargetAsUnorm16()) {
    for (u32 i = 0; i < 4; ++i) {
      if (color_infos[i].color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        flags |= DXBCShaderTranslator::kSysFlagConvertColor0ToGamma << i;
      }
    }
  }
  if (edram_rov_used && depth_stencil_enabled) {
    flags |= DXBCShaderTranslator::kSysFlagROVDepthStencil;
    if (normalized_depth_control.z_enable) {
      flags |= static_cast<u32>(normalized_depth_control.zfunc)
               << DXBCShaderTranslator::kSysFlagROVDepthPassIfLessShift;
      if (normalized_depth_control.z_write_enable) {
        flags |= DXBCShaderTranslator::kSysFlagROVDepthWrite;
      }
    } else {
      // Stencil without depth testing always passes and keeps the stored depth.
      flags |= DXBCShaderTranslator::kSysFlagROVDepthPassIfLess |
               DXBCShaderTranslator::kSysFlagROVDepthPassIfEqual |
               DXBCShaderTranslator::kSysFlagROVDepthPassIfGreater;
    }
    if (normalized_depth_control.stencil_enable) {
      flags |= DXBCShaderTranslator::kSysFlagROVStencilTest;
    }
    if (alpha_test_function == xenos::CompareFunction::kAlways &&
        !rb_colorcontrol.alpha_to_mask_enable) {
      flags |= DXBCShaderTranslator::kSysFlagROVDepthStencilEarlyWrite;
    }
  }
  dirty |= system_constants_.flags != flags;
  system_constants_.flags = flags;

  // The tessellation factor range is offset by 1.0.
  draw_state::HostTessellationFactorRange tessellation_factor_range =
      draw_state::GetHostTessellationFactorRange(regs);
  dirty |= system_constants_.tessellation_factor_range_min != tessellation_factor_range.min;
  system_constants_.tessellation_factor_range_min = tessellation_factor_range.min;
  dirty |= system_constants_.tessellation_factor_range_max != tessellation_factor_range.max;
  system_constants_.tessellation_factor_range_max = tessellation_factor_range.max;

  // The line loop closing index is 0 when drawing other primitives or using an index buffer.
  dirty |= system_constants_.line_loop_closing_index !=
           primitive_processing_result.line_loop_closing_index;
  system_constants_.line_loop_closing_index = primitive_processing_result.line_loop_closing_index;

  dirty |=
      system_constants_.vertex_index_endian != primitive_processing_result.host_shader_index_endian;
  system_constants_.vertex_index_endian = primitive_processing_result.host_shader_index_endian;

  dirty |= system_constants_.vertex_index_offset != vgt_indx_offset;
  system_constants_.vertex_index_offset = vgt_indx_offset;

  dirty |= system_constants_.vertex_index_min != vgt_min_vtx_indx;
  dirty |= system_constants_.vertex_index_max != vgt_max_vtx_indx;
  system_constants_.vertex_index_min = vgt_min_vtx_indx;
  system_constants_.vertex_index_max = vgt_max_vtx_indx;

  // The used user clip planes are tightly packed, the shader knows only the total count.
  if (!pa_cl_clip_cntl.clip_disable) {
    f32* user_clip_plane_write_ptr = system_constants_.user_clip_planes[0];
    u32 user_clip_planes_remaining = pa_cl_clip_cntl.ucp_ena;
    u32 user_clip_plane_index;
    while (rex::bit_scan_forward(user_clip_planes_remaining, &user_clip_plane_index)) {
      user_clip_planes_remaining &= ~(UINT32_C(1) << user_clip_plane_index);
      const u32 user_clip_plane_reg =
          std::to_underlying(xenos::Register::PA_CL_UCP_0_X) + user_clip_plane_index * 4;
      const f32 user_clip_plane_regs[4] = {
          regs.Get<f32>(user_clip_plane_reg),
          regs.Get<f32>(user_clip_plane_reg + 1),
          regs.Get<f32>(user_clip_plane_reg + 2),
          regs.Get<f32>(user_clip_plane_reg + 3),
      };
      if (!AreBitsEqual(std::span<const f32>(user_clip_plane_write_ptr, 4), user_clip_plane_regs)) {
        dirty = true;
        std::ranges::copy(user_clip_plane_regs, user_clip_plane_write_ptr);
      }
      user_clip_plane_write_ptr += 4;
    }
  }

  // Guard band and discard band half sizes for the raw position clip and cull distances.
  const f32 guard_band_adj[4] = {
      regs.Get<f32>(xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ),
      regs.Get<f32>(xenos::Register::PA_CL_GB_VERT_CLIP_ADJ),
      regs.Get<f32>(xenos::Register::PA_CL_GB_HORZ_DISC_ADJ),
      regs.Get<f32>(xenos::Register::PA_CL_GB_VERT_DISC_ADJ),
  };
  if (!AreBitsEqual(std::span<const f32>(system_constants_.guard_band_adj), guard_band_adj)) {
    dirty = true;
    std::ranges::copy(guard_band_adj, system_constants_.guard_band_adj);
  }

  for (u32 i = 0; i < 3; ++i) {
    dirty |= system_constants_.ndc_scale[i] != viewport_info.ndc_scale[i];
    dirty |= system_constants_.ndc_offset[i] != viewport_info.ndc_offset[i];
    system_constants_.ndc_scale[i] = viewport_info.ndc_scale[i];
    system_constants_.ndc_offset[i] = viewport_info.ndc_offset[i];
  }

  // The window offset the EDRAM bases carry, for PsParamGen.
  f32 param_gen_window_offset[2] = {};
  if (window_offset_tiles) {
    auto pa_sc_window_offset = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
    param_gen_window_offset[0] = static_cast<f32>(pa_sc_window_offset.window_x_offset);
    param_gen_window_offset[1] = static_cast<f32>(pa_sc_window_offset.window_y_offset);
  }
  for (u32 i = 0; i < 2; ++i) {
    dirty |= system_constants_.param_gen_window_offset[i] != param_gen_window_offset[i];
    system_constants_.param_gen_window_offset[i] = param_gen_window_offset[i];
  }

  // The NDC radius of one guest pixel is also the half width of lines from the line geometry
  // shader.
  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList ||
      vgt_draw_initiator.prim_type == xenos::PrimitiveType::kLineList ||
      vgt_draw_initiator.prim_type == xenos::PrimitiveType::kLineStrip ||
      vgt_draw_initiator.prim_type == xenos::PrimitiveType::kLineLoop) {
    draw_state::PointSizeConstants point_size =
        draw_state::GetPointSizeConstants(regs, GetXenosSettings().point_size_by_export_mode.Get());
    dirty |= system_constants_.point_vertex_diameter_min != point_size.vertex_diameter_min;
    dirty |= system_constants_.point_vertex_diameter_max != point_size.vertex_diameter_max;
    dirty |= system_constants_.point_constant_diameter[0] != point_size.constant_diameter[0];
    dirty |= system_constants_.point_constant_diameter[1] != point_size.constant_diameter[1];
    system_constants_.point_vertex_diameter_min = point_size.vertex_diameter_min;
    system_constants_.point_vertex_diameter_max = point_size.vertex_diameter_max;
    system_constants_.point_constant_diameter[0] = point_size.constant_diameter[0];
    system_constants_.point_constant_diameter[1] = point_size.constant_diameter[1];
    // 2 because 1 in NDC is half the viewport axis, 0.5 for the diameter to radius conversion.
    f32 point_screen_diameter_to_ndc_radius_x =
        (static_cast<f32>(draw_resolution_scale_x)) /
        static_cast<f32>(std::max(viewport_info.xy_extent[0], u32{1}));
    f32 point_screen_diameter_to_ndc_radius_y =
        (static_cast<f32>(draw_resolution_scale_y)) /
        static_cast<f32>(std::max(viewport_info.xy_extent[1], u32{1}));
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[0] !=
             point_screen_diameter_to_ndc_radius_x;
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[1] !=
             point_screen_diameter_to_ndc_radius_y;
    system_constants_.point_screen_diameter_to_ndc_radius[0] =
        point_screen_diameter_to_ndc_radius_x;
    system_constants_.point_screen_diameter_to_ndc_radius[1] =
        point_screen_diameter_to_ndc_radius_y;
  }

  // Guest pixel mapping for moving the edges of rectangles and single quads to guest pixels.
  GuestPixelSnapConstants snap_constants = {};
  if ((vgt_draw_initiator.prim_type == xenos::PrimitiveType::kRectangleList ||
       primitive_processing_result.IsQuadSized()) &&
      pipeline_cache_->IsGuestPixelSnapEnabled()) {
    snap_constants = GetGuestPixelSnapConstants(viewport_info.xy_offset, viewport_info.xy_extent,
                                                draw_resolution_scale_x, draw_resolution_scale_y,
                                                regs.Get<xenos::reg::PA_SU_VTX_CNTL>(),
                                                GetXenosSettings().half_pixel_offset.Get());
  }
  for (u32 i = 0; i < 2; ++i) {
    dirty |= system_constants_.snap_ndc_to_guest_scale[i] != snap_constants.ndc_to_guest_scale[i];
    dirty |= system_constants_.snap_ndc_to_guest_offset[i] != snap_constants.ndc_to_guest_offset[i];
    system_constants_.snap_ndc_to_guest_scale[i] = snap_constants.ndc_to_guest_scale[i];
    system_constants_.snap_ndc_to_guest_offset[i] = snap_constants.ndc_to_guest_offset[i];
  }
  dirty |= system_constants_.snap_quantization != snap_constants.quantization;
  dirty |= system_constants_.snap_center_offset != snap_constants.center_offset;
  system_constants_.snap_quantization = snap_constants.quantization;
  system_constants_.snap_center_offset = snap_constants.center_offset;

  u32 textures_resolution_scaled = 0;
  u32 textures_remaining = used_texture_mask;
  u32 texture_index;
  while (rex::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(static_cast<u32>(1) << texture_index);
    u32& texture_signs_uint = system_constants_.texture_swizzled_signs[texture_index >> 2];
    u32 texture_signs_shift = (texture_index & 3) * 8;
    u8 texture_signs = texture_cache_->GetActiveTextureSwizzledSigns(texture_index);
    u32 texture_signs_shifted = static_cast<u32>(texture_signs) << texture_signs_shift;
    u32 texture_signs_mask = static_cast<u32>(0b11111111) << texture_signs_shift;
    dirty |= (texture_signs_uint & texture_signs_mask) != texture_signs_shifted;
    texture_signs_uint = (texture_signs_uint & ~texture_signs_mask) | texture_signs_shifted;
    u32 texture_integer_scale_bits = texture_cache_->GetActiveIntegerScaleBits(texture_index);
    dirty |=
        system_constants_.texture_integer_scale_bits[texture_index] != texture_integer_scale_bits;
    system_constants_.texture_integer_scale_bits[texture_index] = texture_integer_scale_bits;
    textures_resolution_scaled |=
        static_cast<u32>(texture_cache_->IsActiveTextureResolutionScaled(texture_index))
        << texture_index;
  }
  dirty |= system_constants_.textures_resolution_scaled != textures_resolution_scaled;
  system_constants_.textures_resolution_scaled = textures_resolution_scaled;

  // Scaled resolve textures the guest size of the scissor.
  u32 textures_scissor_sized = 0;
  if (textures_resolution_scaled &&
      GetXenosSettings().resolution_scale_param_gen_guest_pixel.Get()) {
    draw_state::Scissor scissor;
    draw_state::GetScissor(regs, scissor);
    textures_scissor_sized = texture_cache_->GetActiveScaledTexturesSized(
        textures_resolution_scaled, scissor.extent[0], scissor.extent[1]);
  }
  dirty |= system_constants_.textures_scissor_sized != textures_scissor_sized;
  system_constants_.textures_scissor_sized = textures_scissor_sized;

  const u32 color_float16_bits = render_target_cache_->GetLastUpdateColorFloat16Bits();
  dirty |= system_constants_.color_float16_bits != color_float16_bits;
  system_constants_.color_float16_bits = color_float16_bits;

  const u32 draw_resolution_scale_native =
      static_cast<u32>(render_target_cache_->IsDrawScaleNative());
  dirty |= system_constants_.draw_resolution_scale_native != draw_resolution_scale_native;
  system_constants_.draw_resolution_scale_native = draw_resolution_scale_native;

  // Log2 of sample count, for alpha to mask and for ROV EDRAM addressing with MSAA.
  u32 sample_count_log2_x = rb_surface_info.msaa_samples >= xenos::MSAASamples::k4X ? 1 : 0;
  u32 sample_count_log2_y = rb_surface_info.msaa_samples >= xenos::MSAASamples::k2X ? 1 : 0;
  dirty |= system_constants_.sample_count_log2[0] != sample_count_log2_x;
  dirty |= system_constants_.sample_count_log2[1] != sample_count_log2_y;
  system_constants_.sample_count_log2[0] = sample_count_log2_x;
  system_constants_.sample_count_log2[1] = sample_count_log2_y;

  dirty |= system_constants_.alpha_test_reference != rb_alpha_ref;
  system_constants_.alpha_test_reference = rb_alpha_ref;
  u32 alpha_to_mask =
      rb_colorcontrol.alpha_to_mask_enable ? (rb_colorcontrol.value >> 24) | (1 << 8) : 0;
  dirty |= system_constants_.alpha_to_mask != alpha_to_mask;
  system_constants_.alpha_to_mask = alpha_to_mask;

  dirty |= system_constants_.zpd_counter_index != zpd_counter_slot_;
  system_constants_.zpd_counter_index = zpd_counter_slot_;

  u32 edram_tile_dwords_scaled = xenos::kEDRAMTileWidthSamples * xenos::kEDRAMTileHeightSamples *
                                 (draw_resolution_scale_x * draw_resolution_scale_y);

  if (edram_rov_used) {
    u32 edram_32bpp_tile_pitch_dwords_scaled =
        ((rb_surface_info.surface_pitch *
          (rb_surface_info.msaa_samples >= xenos::MSAASamples::k4X ? 2 : 1)) +
         (xenos::kEDRAMTileWidthSamples - 1)) /
        xenos::kEDRAMTileWidthSamples * edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_32bpp_tile_pitch_dwords_scaled !=
             edram_32bpp_tile_pitch_dwords_scaled;
    system_constants_.edram_32bpp_tile_pitch_dwords_scaled = edram_32bpp_tile_pitch_dwords_scaled;
  }

  for (u32 i = 0; i < 4; ++i) {
    xenos::reg::RB_COLOR_INFO color_info = color_infos[i];
    // Exponent bias is in bits 20:25 of RB_COLOR_INFO.
    i32 color_exp_bias = color_info.color_exp_bias;
    f32 color_exp_bias_scale =
        std::bit_cast<f32>(static_cast<i32>(0x3F800000 + (color_exp_bias << 23)));
    f32 color_alpha_exp_bias_scale = color_exp_bias_scale;
    if ((color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 ||
         color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16) &&
        render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
        !render_target_cache_->IsFixed16TruncatedToMinus1To1()) {
      // Remap from -32...32 to -1...1, losing blending correctness but keeping the range.
      const f32 remap = fixed16::GetHostRemap(render_target_cache_->IsFixed16S5Point10());
      draw_state::Fixed16RemappedOutputs remapped;
      if (render_target_cache_->IsFixed16RemapPerChannel()) {
        remapped = draw_state::GetFixed16RemappedOutputs(
            regs.Get<xenos::reg::RB_BLENDCONTROL>(
                xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]),
            color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16,
            (normalized_color_mask >> (4 * i + 3)) & 1);
      }
      if (remapped.color) {
        color_exp_bias_scale *= remap;
      }
      if (remapped.alpha) {
        color_alpha_exp_bias_scale *= remap;
      }
    }
    dirty |= system_constants_.color_alpha_exp_bias[i] != color_alpha_exp_bias_scale;
    system_constants_.color_alpha_exp_bias[i] = color_alpha_exp_bias_scale;
    dirty |= system_constants_.color_exp_bias[i] != color_exp_bias_scale;
    system_constants_.color_exp_bias[i] = color_exp_bias_scale;
    const u32 color_unorm_max =
        !edram_rov_used && GetXenosSettings().host_render_target_exact_unorm.Get()
            ? host_render_target_unorm::GetColorUnormMax(color_info.color_format)
            : 0;
    dirty |= system_constants_.color_unorm_max[i] != color_unorm_max;
    system_constants_.color_unorm_max[i] = color_unorm_max;
    if (edram_rov_used) {
      dirty |= system_constants_.edram_rt_keep_mask[i][0] != rt_keep_masks[i][0];
      system_constants_.edram_rt_keep_mask[i][0] = rt_keep_masks[i][0];
      dirty |= system_constants_.edram_rt_keep_mask[i][1] != rt_keep_masks[i][1];
      system_constants_.edram_rt_keep_mask[i][1] = rt_keep_masks[i][1];
      if (rt_keep_masks[i][0] != UINT32_MAX || rt_keep_masks[i][1] != UINT32_MAX) {
        u32 rt_base_dwords_scaled =
            draw_state::AddWindowOffsetToEDRAMBase(
                color_info.color_base, window_offset_tiles,
                xenos::IsColorRenderTargetFormat64bpp(color_info.color_format)) *
            edram_tile_dwords_scaled;
        dirty |= system_constants_.edram_rt_base_dwords_scaled[i] != rt_base_dwords_scaled;
        system_constants_.edram_rt_base_dwords_scaled[i] = rt_base_dwords_scaled;
        u32 format_flags = RenderTargetCache::AddPSIColorFormatFlags(color_info.color_format);
        dirty |= system_constants_.edram_rt_format_flags[i] != format_flags;
        system_constants_.edram_rt_format_flags[i] = format_flags;
        // Float comparisons would make NaNs always set the dirty flag.
        dirty |= !AreBitsEqual(system_constants_.edram_rt_clamp[i], rt_clamp[i]);
        std::memcpy(system_constants_.edram_rt_clamp[i], rt_clamp[i], 4 * sizeof(f32));
        u32 blend_factors_ops = draw_state::GetInterlockBlendFactorsOps(
            regs[xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i]]);
        dirty |= system_constants_.edram_rt_blend_factors_ops[i] != blend_factors_ops;
        system_constants_.edram_rt_blend_factors_ops[i] = blend_factors_ops;
      }
    }
  }

  if (edram_rov_used) {
    u32 depth_base_dwords_scaled = draw_state::AddWindowOffsetToEDRAMBase(
                                       rb_depth_info.depth_base, window_offset_tiles, false) *
                                   edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_depth_base_dwords_scaled != depth_base_dwords_scaled;
    system_constants_.edram_depth_base_dwords_scaled = depth_base_dwords_scaled;

    // Non polygons use the front offset (POLY_OFFSET_PARA_ENABLED), polygons use front and back.
    f32 poly_offset_front_scale = 0.0f, poly_offset_front_offset = 0.0f;
    f32 poly_offset_back_scale = 0.0f, poly_offset_back_offset = 0.0f;
    if (primitive_polygonal) {
      if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
        poly_offset_front_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
      }
      if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
        poly_offset_back_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_SCALE);
        poly_offset_back_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_BACK_OFFSET);
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
        poly_offset_front_scale = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<f32>(xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET);
        poly_offset_back_scale = poly_offset_front_scale;
        poly_offset_back_offset = poly_offset_front_offset;
      }
    }
    // Non square scaling takes the max to revert the worst case, as less bias means Z fighting.
    f32 poly_offset_scale_factor =
        xenos::kPolygonOffsetScaleSubpixelUnit *
        static_cast<f32>(std::max(draw_resolution_scale_x, draw_resolution_scale_y));
    poly_offset_front_scale *= poly_offset_scale_factor;
    poly_offset_back_scale *= poly_offset_scale_factor;
    dirty |= system_constants_.edram_poly_offset_front_scale != poly_offset_front_scale;
    system_constants_.edram_poly_offset_front_scale = poly_offset_front_scale;
    dirty |= system_constants_.edram_poly_offset_front_offset != poly_offset_front_offset;
    system_constants_.edram_poly_offset_front_offset = poly_offset_front_offset;
    dirty |= system_constants_.edram_poly_offset_back_scale != poly_offset_back_scale;
    system_constants_.edram_poly_offset_back_scale = poly_offset_back_scale;
    dirty |= system_constants_.edram_poly_offset_back_offset != poly_offset_back_offset;
    system_constants_.edram_poly_offset_back_offset = poly_offset_back_offset;

    if (depth_stencil_enabled && normalized_depth_control.stencil_enable) {
      dirty |= system_constants_.edram_stencil_front_reference != rb_stencilrefmask.stencilref;
      system_constants_.edram_stencil_front_reference = rb_stencilrefmask.stencilref;
      dirty |= system_constants_.edram_stencil_front_read_mask != rb_stencilrefmask.stencilmask;
      system_constants_.edram_stencil_front_read_mask = rb_stencilrefmask.stencilmask;
      dirty |=
          system_constants_.edram_stencil_front_write_mask != rb_stencilrefmask.stencilwritemask;
      system_constants_.edram_stencil_front_write_mask = rb_stencilrefmask.stencilwritemask;
      u32 stencil_func_ops = (normalized_depth_control.value >> 8) & ((1 << 12) - 1);
      dirty |= system_constants_.edram_stencil_front_func_ops != stencil_func_ops;
      system_constants_.edram_stencil_front_func_ops = stencil_func_ops;

      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        dirty |= system_constants_.edram_stencil_back_reference != rb_stencilrefmask_bf.stencilref;
        system_constants_.edram_stencil_back_reference = rb_stencilrefmask_bf.stencilref;
        dirty |= system_constants_.edram_stencil_back_read_mask != rb_stencilrefmask_bf.stencilmask;
        system_constants_.edram_stencil_back_read_mask = rb_stencilrefmask_bf.stencilmask;
        dirty |= system_constants_.edram_stencil_back_write_mask !=
                 rb_stencilrefmask_bf.stencilwritemask;
        system_constants_.edram_stencil_back_write_mask = rb_stencilrefmask_bf.stencilwritemask;
        u32 stencil_func_ops_bf = (normalized_depth_control.value >> 20) & ((1 << 12) - 1);
        dirty |= system_constants_.edram_stencil_back_func_ops != stencil_func_ops_bf;
        system_constants_.edram_stencil_back_func_ops = stencil_func_ops_bf;
      } else {
        dirty |= !std::ranges::equal(system_constants_.edram_stencil_back,
                                     system_constants_.edram_stencil_front);
        std::memcpy(system_constants_.edram_stencil_back, system_constants_.edram_stencil_front,
                    4 * sizeof(u32));
      }
    }

    dirty |=
        system_constants_.edram_blend_constant[0] != regs.Get<f32>(xenos::Register::RB_BLEND_RED);
    system_constants_.edram_blend_constant[0] = regs.Get<f32>(xenos::Register::RB_BLEND_RED);
    dirty |=
        system_constants_.edram_blend_constant[1] != regs.Get<f32>(xenos::Register::RB_BLEND_GREEN);
    system_constants_.edram_blend_constant[1] = regs.Get<f32>(xenos::Register::RB_BLEND_GREEN);
    dirty |=
        system_constants_.edram_blend_constant[2] != regs.Get<f32>(xenos::Register::RB_BLEND_BLUE);
    system_constants_.edram_blend_constant[2] = regs.Get<f32>(xenos::Register::RB_BLEND_BLUE);
    dirty |=
        system_constants_.edram_blend_constant[3] != regs.Get<f32>(xenos::Register::RB_BLEND_ALPHA);
    system_constants_.edram_blend_constant[3] = regs.Get<f32>(xenos::Register::RB_BLEND_ALPHA);
  }

  cbuffer_binding_system_.up_to_date &= !dirty;
}

bool D3D12CommandProcessor::UpdateBindings(const D3D12Shader* vertex_shader,
                                           const D3D12Shader* pixel_shader,
                                           ID3D12RootSignature* root_signature,
                                           bool shared_memory_is_uav) {
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  const xenos::RegisterFile& regs = *register_file_;

  REX_PROFILE_SCOPE("gpu");

  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    if (!bindless_resources_used_) {
      GetRootBindfulExtraParameterIndices(vertex_shader, pixel_shader,
                                          current_graphics_root_bindful_extras_);
    }
    current_graphics_root_up_to_date_ = 0;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }

  u32 root_parameter_fetch_constants = bindless_resources_used_
                                           ? kRootParameterBindlessFetchConstants
                                           : kRootParameterBindfulFetchConstants;
  u32 root_parameter_float_constants_vertex = bindless_resources_used_
                                                  ? kRootParameterBindlessFloatConstantsVertex
                                                  : kRootParameterBindfulFloatConstantsVertex;
  u32 root_parameter_float_constants_pixel = bindless_resources_used_
                                                 ? kRootParameterBindlessFloatConstantsPixel
                                                 : kRootParameterBindfulFloatConstantsPixel;
  u32 root_parameter_system_constants = bindless_resources_used_
                                            ? kRootParameterBindlessSystemConstants
                                            : kRootParameterBindfulSystemConstants;
  u32 root_parameter_bool_loop_constants = bindless_resources_used_
                                               ? kRootParameterBindlessBoolLoopConstants
                                               : kRootParameterBindfulBoolLoopConstants;
  u32 root_parameter_shared_memory_and_bindful_edram =
      bindless_resources_used_ ? kRootParameterBindlessSharedMemory
                               : kRootParameterBindfulSharedMemoryAndEDRAM;

  // Shader constant base addresses are hardcoded, as they never differ in practice.
  REX_ASSERT(regs[std::to_underlying(xenos::Register::SQ_VS_CONST)] == 0x000FF000 ||
             regs[std::to_underlying(xenos::Register::SQ_VS_CONST)] == 0x00000000);
  REX_ASSERT(regs[std::to_underlying(xenos::Register::SQ_PS_CONST)] == 0x000FF100 ||
             regs[std::to_underlying(xenos::Register::SQ_PS_CONST)] == 0x00000000);
  const Shader::ConstantRegisterMap& float_constant_map_vertex =
      vertex_shader->GetConstantRegisterMap();
  u32 float_constant_count_vertex = float_constant_map_vertex.float_count;
  for (u32 i = 0; i < 4; ++i) {
    if (current_float_constant_map_vertex_[i] != float_constant_map_vertex.float_bitmap[i]) {
      current_float_constant_map_vertex_[i] = float_constant_map_vertex.float_bitmap[i];
      // With no float constants any buffer can be reused, so do not invalidate.
      if (float_constant_count_vertex) {
        cbuffer_binding_float_vertex_.up_to_date = false;
      }
    }
  }
  u32 float_constant_count_pixel = 0;
  if (pixel_shader != nullptr) {
    const Shader::ConstantRegisterMap& float_constant_map_pixel =
        pixel_shader->GetConstantRegisterMap();
    float_constant_count_pixel = float_constant_map_pixel.float_count;
    for (u32 i = 0; i < 4; ++i) {
      if (current_float_constant_map_pixel_[i] != float_constant_map_pixel.float_bitmap[i]) {
        current_float_constant_map_pixel_[i] = float_constant_map_pixel.float_bitmap[i];
        if (float_constant_count_pixel) {
          cbuffer_binding_float_pixel_.up_to_date = false;
        }
      }
    }
  } else {
    std::memset(current_float_constant_map_pixel_, 0, sizeof(current_float_constant_map_pixel_));
  }

  if (!cbuffer_binding_system_.up_to_date) {
    u8* system_constants = constant_buffer_pool_->Request(
        frame_current_, sizeof(system_constants_), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
        nullptr, nullptr, &cbuffer_binding_system_.address);
    if (system_constants == nullptr) {
      return false;
    }
    std::memcpy(system_constants, &system_constants_, sizeof(system_constants_));
    cbuffer_binding_system_.up_to_date = true;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_system_constants);
  }
  if (!cbuffer_binding_float_vertex_.up_to_date) {
    // A valid binding is required even without float constants, so allocate an empty buffer.
    u8* float_constants = constant_buffer_pool_->Request(
        frame_current_,
        sizeof(f32) * 4 * std::max(float_constant_count_vertex, static_cast<u32>(1)),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_float_vertex_.address);
    if (float_constants == nullptr) {
      return false;
    }
    for (u32 i = 0; i < 4; ++i) {
      u64 float_constant_map_entry = float_constant_map_vertex.float_bitmap[i];
      u32 float_constant_index;
      while (rex::bit_scan_forward(float_constant_map_entry, &float_constant_index)) {
        float_constant_map_entry &= ~(1ull << float_constant_index);
        std::memcpy(float_constants,
                    &regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) + (i << 8) +
                          (float_constant_index << 2)],
                    4 * sizeof(f32));
        float_constants += 4 * sizeof(f32);
      }
    }
    cbuffer_binding_float_vertex_.up_to_date = true;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_float_constants_vertex);
  }
  if (!cbuffer_binding_float_pixel_.up_to_date) {
    u8* float_constants = constant_buffer_pool_->Request(
        frame_current_, sizeof(f32) * 4 * std::max(float_constant_count_pixel, static_cast<u32>(1)),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_float_pixel_.address);
    if (float_constants == nullptr) {
      return false;
    }
    if (pixel_shader != nullptr) {
      const Shader::ConstantRegisterMap& float_constant_map_pixel =
          pixel_shader->GetConstantRegisterMap();
      for (u32 i = 0; i < 4; ++i) {
        u64 float_constant_map_entry = float_constant_map_pixel.float_bitmap[i];
        u32 float_constant_index;
        while (rex::bit_scan_forward(float_constant_map_entry, &float_constant_index)) {
          float_constant_map_entry &= ~(1ull << float_constant_index);
          std::memcpy(float_constants,
                      &regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_256_X) + (i << 8) +
                            (float_constant_index << 2)],
                      4 * sizeof(f32));
          float_constants += 4 * sizeof(f32);
        }
      }
    }
    cbuffer_binding_float_pixel_.up_to_date = true;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_float_constants_pixel);
  }
  if (!cbuffer_binding_bool_loop_.up_to_date) {
    constexpr u32 kBoolLoopConstantsSize = (8 + 32) * sizeof(u32);
    u8* bool_loop_constants = constant_buffer_pool_->Request(
        frame_current_, kBoolLoopConstantsSize, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
        nullptr, nullptr, &cbuffer_binding_bool_loop_.address);
    if (bool_loop_constants == nullptr) {
      return false;
    }
    std::memcpy(bool_loop_constants,
                &regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_BOOL_000_031)],
                kBoolLoopConstantsSize);
    cbuffer_binding_bool_loop_.up_to_date = true;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_bool_loop_constants);
  }
  if (!cbuffer_binding_fetch_.up_to_date) {
    constexpr u32 kFetchConstantsSize = 32 * 6 * u32{sizeof(u32)};
    u8* fetch_constants = constant_buffer_pool_->Request(
        frame_current_, kFetchConstantsSize, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
        nullptr, nullptr, &cbuffer_binding_fetch_.address);
    if (fetch_constants == nullptr) {
      return false;
    }
    std::memcpy(fetch_constants,
                &regs[std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0)],
                kFetchConstantsSize);
    cbuffer_binding_fetch_.up_to_date = true;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_fetch_constants);
  }

  if (!current_shared_memory_binding_is_uav_.has_value() ||
      current_shared_memory_binding_is_uav_.value() != shared_memory_is_uav) {
    current_shared_memory_binding_is_uav_ = shared_memory_is_uav;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_shared_memory_and_bindful_edram);
  }

  size_t texture_layout_uid_vertex = vertex_shader->GetTextureBindingLayoutUserUID();
  size_t sampler_layout_uid_vertex = vertex_shader->GetSamplerBindingLayoutUserUID();
  const std::vector<D3D12Shader::TextureBinding>& textures_vertex =
      vertex_shader->GetTextureBindingsAfterTranslation();
  const std::vector<D3D12Shader::SamplerBinding>& samplers_vertex =
      vertex_shader->GetSamplerBindingsAfterTranslation();
  size_t texture_count_vertex = textures_vertex.size();
  size_t sampler_count_vertex = samplers_vertex.size();
  if (sampler_count_vertex) {
    if (current_sampler_layout_uid_vertex_ != sampler_layout_uid_vertex) {
      current_sampler_layout_uid_vertex_ = sampler_layout_uid_vertex;
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      bindful_samplers_written_vertex_ = false;
    }
    current_samplers_vertex_.resize(
        std::max(current_samplers_vertex_.size(), sampler_count_vertex));
    for (size_t i = 0; i < sampler_count_vertex; ++i) {
      D3D12TextureCache::SamplerParameters parameters =
          texture_cache_->GetSamplerParameters(samplers_vertex[i]);
      if (current_samplers_vertex_[i] != parameters) {
        cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
        bindful_samplers_written_vertex_ = false;
        current_samplers_vertex_[i] = parameters;
      }
    }
  }

  size_t texture_layout_uid_pixel, sampler_layout_uid_pixel;
  const std::vector<D3D12Shader::TextureBinding>* textures_pixel;
  const std::vector<D3D12Shader::SamplerBinding>* samplers_pixel;
  size_t texture_count_pixel, sampler_count_pixel;
  if (pixel_shader != nullptr) {
    texture_layout_uid_pixel = pixel_shader->GetTextureBindingLayoutUserUID();
    sampler_layout_uid_pixel = pixel_shader->GetSamplerBindingLayoutUserUID();
    textures_pixel = &pixel_shader->GetTextureBindingsAfterTranslation();
    texture_count_pixel = textures_pixel->size();
    samplers_pixel = &pixel_shader->GetSamplerBindingsAfterTranslation();
    sampler_count_pixel = samplers_pixel->size();
    if (sampler_count_pixel) {
      if (current_sampler_layout_uid_pixel_ != sampler_layout_uid_pixel) {
        current_sampler_layout_uid_pixel_ = sampler_layout_uid_pixel;
        cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
        bindful_samplers_written_pixel_ = false;
      }
      current_samplers_pixel_.resize(std::max(current_samplers_pixel_.size(), sampler_count_pixel));
      for (u32 i = 0; i < sampler_count_pixel; ++i) {
        D3D12TextureCache::SamplerParameters parameters =
            texture_cache_->GetSamplerParameters((*samplers_pixel)[i]);
        if (current_samplers_pixel_[i] != parameters) {
          current_samplers_pixel_[i] = parameters;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          bindful_samplers_written_pixel_ = false;
        }
      }
    }
  } else {
    texture_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    sampler_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    textures_pixel = nullptr;
    texture_count_pixel = 0;
    samplers_pixel = nullptr;
    sampler_count_pixel = 0;
  }

  REX_ASSERT(sampler_count_vertex + sampler_count_pixel <= kSamplerHeapSize);

  if (bindless_resources_used_) {
    if (texture_count_vertex && cbuffer_binding_descriptor_indices_vertex_.up_to_date &&
        (current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
         !texture_cache_->IsActiveTextureSRVKeysUpToDate(current_texture_srv_keys_vertex_.data(),
                                                         textures_vertex.data(),
                                                         texture_count_vertex))) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
    }
    if (texture_count_pixel && cbuffer_binding_descriptor_indices_pixel_.up_to_date &&
        (current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
         !texture_cache_->IsActiveTextureSRVKeysUpToDate(current_texture_srv_keys_pixel_.data(),
                                                         textures_pixel->data(),
                                                         texture_count_pixel))) {
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    }

    if ((sampler_count_vertex && !cbuffer_binding_descriptor_indices_vertex_.up_to_date) ||
        (sampler_count_pixel && !cbuffer_binding_descriptor_indices_pixel_.up_to_date)) {
      for (u32 i = 0; i < 2; ++i) {
        if (i) {
          // After an overflow, sampler indices are undefined even if heap creation fails.
          cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          ID3D12DescriptorHeap* sampler_heap_new;
          if (!sampler_bindless_heaps_overflowed_.empty() &&
              sampler_bindless_heaps_overflowed_.front().second <= submission_completed_) {
            sampler_heap_new = sampler_bindless_heaps_overflowed_.front().first;
            sampler_bindless_heaps_overflowed_.pop_front();
          } else {
            D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_new_desc;
            sampler_heap_new_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sampler_heap_new_desc.NumDescriptors = kSamplerHeapSize;
            sampler_heap_new_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            sampler_heap_new_desc.NodeMask = 0;
            if (FAILED(device->CreateDescriptorHeap(&sampler_heap_new_desc,
                                                    IID_PPV_ARGS(&sampler_heap_new)))) {
              REXGPU_FAIL(false,
                          "Failed to create a new bindless sampler descriptor heap "
                          "after an overflow of the previous one");
            }
          }
          // The heap changes only after successful creation, so failure leaves values defined.
          sampler_bindless_heaps_overflowed_.push_back(
              std::make_pair(sampler_bindless_heap_current_, submission_current_));
          sampler_bindless_heap_current_ = sampler_heap_new;
          sampler_bindless_heap_cpu_start_ =
              sampler_bindless_heap_current_->GetCPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_gpu_start_ =
              sampler_bindless_heap_current_->GetGPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_allocated_ = 0;
          // The heap only holds texture cache samplers, so invalidate all of them.
          texture_cache_bindless_sampler_map_.clear();
          deferred_command_list_.SetDescriptorHeaps(view_bindless_heap_,
                                                    sampler_bindless_heap_current_);
          current_graphics_root_up_to_date_ &= ~(1u << kRootParameterBindlessSamplerHeap);
        }
        bool samplers_overflowed = false;
        if (sampler_count_vertex && !cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
          current_sampler_bindless_indices_vertex_.resize(
              std::max(current_sampler_bindless_indices_vertex_.size(), sampler_count_vertex));
          for (u32 j = 0; j < sampler_count_vertex; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters = current_samplers_vertex_[j];
            u32 sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(sampler_parameters,
                                           provider.OffsetSamplerDescriptor(
                                               sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_vertex_[j] = sampler_index;
          }
        }
        if (samplers_overflowed) {
          continue;
        }
        if (sampler_count_pixel && !cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
          current_sampler_bindless_indices_pixel_.resize(
              std::max(current_sampler_bindless_indices_pixel_.size(), sampler_count_pixel));
          for (u32 j = 0; j < sampler_count_pixel; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters = current_samplers_pixel_[j];
            u32 sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(sampler_parameters,
                                           provider.OffsetSamplerDescriptor(
                                               sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_pixel_[j] = sampler_index;
          }
        }
        if (!samplers_overflowed) {
          break;
        }
      }
    }

    if (!cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
      u32* descriptor_indices = reinterpret_cast<u32*>(constant_buffer_pool_->Request(
          frame_current_,
          std::max(texture_count_vertex + sampler_count_vertex, static_cast<size_t>(1)) *
              sizeof(u32),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_descriptor_indices_vertex_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_vertex; ++i) {
        const D3D12Shader::TextureBinding& texture = textures_vertex[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            std::to_underlying(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
      if (texture_count_vertex) {
        current_texture_srv_keys_vertex_.resize(
            std::max(current_texture_srv_keys_vertex_.size(), texture_count_vertex));
        texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_vertex_.data(),
                                                  textures_vertex.data(), texture_count_vertex);
      }
      for (size_t i = 0; i < sampler_count_vertex; ++i) {
        descriptor_indices[samplers_vertex[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_vertex_[i];
      }
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = true;
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameterBindlessDescriptorIndicesVertex);
    }

    if (!cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
      u32* descriptor_indices = reinterpret_cast<u32*>(constant_buffer_pool_->Request(
          frame_current_,
          std::max(texture_count_pixel + sampler_count_pixel, static_cast<size_t>(1)) * sizeof(u32),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_descriptor_indices_pixel_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_pixel; ++i) {
        const D3D12Shader::TextureBinding& texture = (*textures_pixel)[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            std::to_underlying(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
      if (texture_count_pixel) {
        current_texture_srv_keys_pixel_.resize(
            std::max(current_texture_srv_keys_pixel_.size(), texture_count_pixel));
        texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_pixel_.data(),
                                                  textures_pixel->data(), texture_count_pixel);
      }
      for (size_t i = 0; i < sampler_count_pixel; ++i) {
        descriptor_indices[(*samplers_pixel)[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_pixel_[i];
      }
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = true;
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameterBindlessDescriptorIndicesPixel);
    }
  } else {
    bool write_textures_vertex =
        texture_count_vertex && (!bindful_textures_written_vertex_ ||
                                 current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
                                 !texture_cache_->IsActiveTextureSRVKeysUpToDate(
                                     current_texture_srv_keys_vertex_.data(),
                                     textures_vertex.data(), texture_count_vertex));
    bool write_textures_pixel =
        texture_count_pixel &&
        (!bindful_textures_written_pixel_ ||
         current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
         !texture_cache_->IsActiveTextureSRVKeysUpToDate(
             current_texture_srv_keys_pixel_.data(), textures_pixel->data(), texture_count_pixel));
    bool write_samplers_vertex = sampler_count_vertex && !bindful_samplers_written_vertex_;
    bool write_samplers_pixel = sampler_count_pixel && !bindful_samplers_written_pixel_;
    bool edram_rov_used =
        render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

    size_t view_count_partial_update = 0;
    if (write_textures_vertex) {
      view_count_partial_update += texture_count_vertex;
    }
    if (write_textures_pixel) {
      view_count_partial_update += texture_count_pixel;
    }
    // 4 descriptors for shared memory SRV, null UAV, null SRV and shared memory UAV.
    size_t view_count_full_update = 4 + texture_count_vertex + texture_count_pixel;
    if (edram_rov_used) {
      // 2 more for the EDRAM UAV in both tables.
      view_count_full_update += 2;
    }
    if (IsZpdInterlockCounterUsed()) {
      // 2 more for the occlusion counter UAV in both tables.
      view_count_full_update += 2;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE view_cpu_handle;
    D3D12_GPU_DESCRIPTOR_HANDLE view_gpu_handle;
    u32 descriptor_size_view = provider.GetViewDescriptorSize();
    u64 view_heap_index = RequestViewBindfulDescriptors(
        draw_view_bindful_heap_index_, static_cast<u32>(view_count_partial_update),
        static_cast<u32>(view_count_full_update), view_cpu_handle, view_gpu_handle);
    if (view_heap_index == gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      REXGPU_FAIL(false, "Failed to allocate view descriptors");
    }
    size_t sampler_count_partial_update = 0;
    if (write_samplers_vertex) {
      sampler_count_partial_update += sampler_count_vertex;
    }
    if (write_samplers_pixel) {
      sampler_count_partial_update += sampler_count_pixel;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu_handle = {};
    D3D12_GPU_DESCRIPTOR_HANDLE sampler_gpu_handle = {};
    u32 descriptor_size_sampler = provider.GetSamplerDescriptorSize();
    u64 sampler_heap_index = gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
    if (sampler_count_vertex != 0 || sampler_count_pixel != 0) {
      sampler_heap_index = RequestSamplerBindfulDescriptors(
          draw_sampler_bindful_heap_index_, static_cast<u32>(sampler_count_partial_update),
          static_cast<u32>(sampler_count_vertex + sampler_count_pixel), sampler_cpu_handle,
          sampler_gpu_handle);
      if (sampler_heap_index == gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
        REXGPU_FAIL(false, "Failed to allocate sampler descriptors");
      }
    }
    if (draw_view_bindful_heap_index_ != view_heap_index) {
      write_textures_vertex = texture_count_vertex != 0;
      write_textures_pixel = texture_count_pixel != 0;
      bindful_textures_written_vertex_ = false;
      bindful_textures_written_pixel_ = false;
      gpu_handle_shared_memory_srv_and_edram_ = view_gpu_handle;
      shared_memory_->WriteRawSRVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      gpu::d3d12::objects::CreateBufferRawUAV(device, view_cpu_handle, nullptr, 0);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      if (edram_rov_used) {
        render_target_cache_->WriteEDRAMUintPow2UAVDescriptor(view_cpu_handle, 2);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      if (IsZpdInterlockCounterUsed()) {
        gpu::d3d12::objects::CreateBufferRawUAV(device, view_cpu_handle, zpd_counter_buffer_.Get(),
                                                zpd_counter_buffer_.GetSize());
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      gpu_handle_shared_memory_uav_and_edram_ = view_gpu_handle;
      gpu::d3d12::objects::CreateBufferRawSRV(device, view_cpu_handle, nullptr, 0);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      shared_memory_->WriteRawUAVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      if (edram_rov_used) {
        render_target_cache_->WriteEDRAMUintPow2UAVDescriptor(view_cpu_handle, 2);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      if (IsZpdInterlockCounterUsed()) {
        gpu::d3d12::objects::CreateBufferRawUAV(device, view_cpu_handle, zpd_counter_buffer_.Get(),
                                                zpd_counter_buffer_.GetSize());
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameterBindfulSharedMemoryAndEDRAM);
    }
    if (sampler_heap_index != gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid &&
        draw_sampler_bindful_heap_index_ != sampler_heap_index) {
      write_samplers_vertex = sampler_count_vertex != 0;
      write_samplers_pixel = sampler_count_pixel != 0;
      bindful_samplers_written_vertex_ = false;
      bindful_samplers_written_pixel_ = false;
    }

    if (write_textures_vertex) {
      REX_ASSERT(current_graphics_root_bindful_extras_.textures_vertex !=
                 RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_textures_vertex_ = view_gpu_handle;
      for (size_t i = 0; i < texture_count_vertex; ++i) {
        texture_cache_->WriteActiveTextureBindfulSRV(textures_vertex[i], view_cpu_handle);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
      current_texture_srv_keys_vertex_.resize(
          std::max(current_texture_srv_keys_vertex_.size(), texture_count_vertex));
      texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_vertex_.data(),
                                                textures_vertex.data(), texture_count_vertex);
      bindful_textures_written_vertex_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.textures_vertex);
    }
    if (write_textures_pixel) {
      REX_ASSERT(current_graphics_root_bindful_extras_.textures_pixel !=
                 RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_textures_pixel_ = view_gpu_handle;
      for (size_t i = 0; i < texture_count_pixel; ++i) {
        texture_cache_->WriteActiveTextureBindfulSRV((*textures_pixel)[i], view_cpu_handle);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
      current_texture_srv_keys_pixel_.resize(
          std::max(current_texture_srv_keys_pixel_.size(), texture_count_pixel));
      texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_pixel_.data(),
                                                textures_pixel->data(), texture_count_pixel);
      bindful_textures_written_pixel_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.textures_pixel);
    }
    if (write_samplers_vertex) {
      REX_ASSERT(current_graphics_root_bindful_extras_.samplers_vertex !=
                 RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_samplers_vertex_ = sampler_gpu_handle;
      for (size_t i = 0; i < sampler_count_vertex; ++i) {
        texture_cache_->WriteSampler(current_samplers_vertex_[i], sampler_cpu_handle);
        sampler_cpu_handle.ptr += descriptor_size_sampler;
        sampler_gpu_handle.ptr += descriptor_size_sampler;
      }
      bindful_samplers_written_vertex_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.samplers_vertex);
    }
    if (write_samplers_pixel) {
      REX_ASSERT(current_graphics_root_bindful_extras_.samplers_pixel !=
                 RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_samplers_pixel_ = sampler_gpu_handle;
      for (size_t i = 0; i < sampler_count_pixel; ++i) {
        texture_cache_->WriteSampler(current_samplers_pixel_[i], sampler_cpu_handle);
        sampler_cpu_handle.ptr += descriptor_size_sampler;
        sampler_gpu_handle.ptr += descriptor_size_sampler;
      }
      bindful_samplers_written_pixel_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.samplers_pixel);
    }

    draw_view_bindful_heap_index_ = view_heap_index;
    if (sampler_heap_index != gpu::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      draw_sampler_bindful_heap_index_ = sampler_heap_index;
    }
  }

  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_fetch_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_fetch_constants,
                                                                cbuffer_binding_fetch_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_fetch_constants;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_float_constants_vertex))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_vertex, cbuffer_binding_float_vertex_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_float_constants_vertex;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_float_constants_pixel))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_pixel, cbuffer_binding_float_pixel_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_float_constants_pixel;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_system_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_system_constants,
                                                                cbuffer_binding_system_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_system_constants;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_bool_loop_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_bool_loop_constants,
                                                                cbuffer_binding_bool_loop_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_bool_loop_constants;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_shared_memory_and_bindful_edram))) {
    REX_ASSERT(current_shared_memory_binding_is_uav_.has_value());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_shared_memory_and_bindful_edram;
    if (bindless_resources_used_) {
      gpu_handle_shared_memory_and_bindful_edram = provider.OffsetViewDescriptor(
          view_bindless_heap_gpu_start_,
          static_cast<u32>(current_shared_memory_binding_is_uav_.value()
                               ? SystemBindlessView ::kNullRawSRVAndSharedMemoryRawUAVStart
                               : SystemBindlessView ::kSharedMemoryRawSRVAndNullRawUAVStart));
    } else {
      gpu_handle_shared_memory_and_bindful_edram = current_shared_memory_binding_is_uav_.value()
                                                       ? gpu_handle_shared_memory_uav_and_edram_
                                                       : gpu_handle_shared_memory_srv_and_edram_;
    }
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        root_parameter_shared_memory_and_bindful_edram, gpu_handle_shared_memory_and_bindful_edram);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_shared_memory_and_bindful_edram;
  }
  if (bindless_resources_used_) {
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameterBindlessDescriptorIndicesPixel))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameterBindlessDescriptorIndicesPixel,
          cbuffer_binding_descriptor_indices_pixel_.address);
      current_graphics_root_up_to_date_ |= 1u << kRootParameterBindlessDescriptorIndicesPixel;
    }
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameterBindlessDescriptorIndicesVertex))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameterBindlessDescriptorIndicesVertex,
          cbuffer_binding_descriptor_indices_vertex_.address);
      current_graphics_root_up_to_date_ |= 1u << kRootParameterBindlessDescriptorIndicesVertex;
    }
    if (!(current_graphics_root_up_to_date_ & (1u << kRootParameterBindlessSamplerHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(kRootParameterBindlessSamplerHeap,
                                                               sampler_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |= 1u << kRootParameterBindlessSamplerHeap;
    }
    if (!(current_graphics_root_up_to_date_ & (1u << kRootParameterBindlessViewHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(kRootParameterBindlessViewHeap,
                                                               view_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |= 1u << kRootParameterBindlessViewHeap;
    }
  } else {
    u32 extra_index;
    extra_index = current_graphics_root_bindful_extras_.textures_pixel;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_textures_pixel_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.samplers_pixel;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_samplers_pixel_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.textures_vertex;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_textures_vertex_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.samplers_vertex;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_samplers_vertex_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
  }

  return true;
}

void D3D12CommandProcessor::RetireReadbackSlot(ReadbackBuffer& readback, u32 index) {
  if (readback.buffers[index]) {
    if (readback.mapped_data[index]) {
      readback.buffers[index]->Unmap(0, nullptr);
    }
    // A copy into the slot may still be in flight.
    const u64 retire_submission = readback::GetSlotRetireSubmission(
        readback.submission_written[index], submission_completed_);
    if (retire_submission) {
      resources_for_deletion_.emplace_back(retire_submission, readback.buffers[index]);
    } else {
      readback.buffers[index]->Release();
    }
  }
  readback.buffers[index] = nullptr;
  readback.mapped_data[index] = nullptr;
  readback.sizes[index] = 0;
  readback.submission_written[index] = 0;
  readback.written_size[index] = 0;
}

void D3D12CommandProcessor::EvictOldReadbackBuffers(
    std::unordered_map<u64, ReadbackBuffer>& buffer_map) {
  if (buffer_map.empty()) {
    return;
  }
  std::vector<readback::EvictionCandidate> candidates;
  candidates.reserve(buffer_map.size());
  for (const auto& [key, readback] : buffer_map) {
    // A staged or pending slot is written to guest memory before it may go.
    if (memexport_deferred_.Find(key) || memexport_changed_bytes_pending_.Contains(key)) {
      continue;
    }
    candidates.push_back({key, readback.last_used_frame});
  }
  for (u64 key : readback::SelectEvictions(candidates, frame_current_, kMaxReadbackBuffers,
                                           kReadbackBufferEvictionAgeFrames)) {
    auto it = buffer_map.find(key);
    for (u32 i = 0; i < 2; ++i) {
      RetireReadbackSlot(it->second, i);
    }
    buffer_map.erase(it);
  }
}

ID3D12Resource* D3D12CommandProcessor::RequestReadbackBuffer(u32 size) {
  if (size == 0) {
    return nullptr;
  }
  size = rex::RoundUpPow2(size, kReadbackBufferSizeIncrement);
  if (size > readback_buffer_size_) {
    const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer;
    if (FAILED(device->CreateCommittedResource(
            &gpu::d3d12::objects::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      REXGPU_FAIL(nullptr, "Failed to create a {} MB readback buffer", size >> 20);
    }
    if (readback_buffer_ != nullptr) {
      readback_buffer_->Release();
    }
    readback_buffer_ = buffer;
    readback_buffer_size_ = size;
  }
  return readback_buffer_;
}

void D3D12CommandProcessor::InitializeVizQueryResources() {
  ShutdownVizQueryResources();
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  if (!device) {
    return;
  }
  D3D12_QUERY_HEAP_DESC heap_desc;
  heap_desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
  heap_desc.Count = kVizQueryCount;
  heap_desc.NodeMask = 0;
  if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&viz_query_heap_)))) {
    REXGPU_WARN("D3D12CommandProcessor: Failed to create the visibility query heap");
    viz_query_heap_.Reset();
    return;
  }
  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, sizeof(u64) * kVizQueryCount,
                                              D3D12_RESOURCE_FLAG_NONE);
  viz_predicate_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesDefault,
                                             GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                             &buffer_desc, viz_predicate_buffer_state_, nullptr,
                                             IID_PPV_ARGS(&viz_predicate_buffer_)))) {
    REXGPU_WARN("D3D12CommandProcessor: Failed to create the visibility predicate buffer");
    ShutdownVizQueryResources();
  }
}

void D3D12CommandProcessor::ShutdownVizQueryResources() {
  InterruptVizSurvey();
  viz_tracker_.Reset();
  viz_predicate_buffer_.Reset();
  viz_query_heap_.Reset();
}

bool D3D12CommandProcessor::OpenVizSurvey(u32 id) {
  if (!viz_query_heap_ || !BeginSubmission(true)) {
    return false;
  }
  // Only zero or not matters.
  deferred_command_list_.D3DBeginQuery(viz_query_heap_.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION,
                                       id);
  return true;
}

bool D3D12CommandProcessor::CloseVizSurvey(u32 id, bool keep) {
  if (!viz_query_heap_ || !submission_open_) {
    return false;
  }
  deferred_command_list_.D3DEndQuery(viz_query_heap_.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, id);
  if (!keep || !viz_predicate_buffer_) {
    return false;
  }
  PushTransitionBarrier(viz_predicate_buffer_.Get(), viz_predicate_buffer_state_,
                        D3D12_RESOURCE_STATE_COPY_DEST);
  viz_predicate_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  SubmitBarriers();
  deferred_command_list_.D3DResolveQueryData(viz_query_heap_.Get(),
                                             D3D12_QUERY_TYPE_BINARY_OCCLUSION, id, 1,
                                             viz_predicate_buffer_.Get(), sizeof(u64) * id);
  PushTransitionBarrier(viz_predicate_buffer_.Get(), viz_predicate_buffer_state_,
                        D3D12_RESOURCE_STATE_PREDICATION);
  viz_predicate_buffer_state_ = D3D12_RESOURCE_STATE_PREDICATION;
  return true;
}

bool D3D12CommandProcessor::InitializeOcclusionQueryResources() {
  active_occlusion_query_ = {};
  zpd_lifecycle_.Reset();
  zpd_query_slots_.Reset(kMaxOcclusionQueries);
  zpd_report_retires_.Reset();
  occlusion_query_cursor_ = 0;
  occlusion_query_resources_available_ = false;
  occlusion_query_heap_.Reset();
  occlusion_query_readback_.Reset();
  occlusion_query_readback_mapping_ = nullptr;

  ID3D12Device* device = GetD3D12Provider().GetDevice();
  if (!device) {
    return false;
  }

  D3D12_QUERY_HEAP_DESC heap_desc;
  heap_desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
  heap_desc.Count = kMaxOcclusionQueries;
  heap_desc.NodeMask = 0;
  if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&occlusion_query_heap_)))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to create occlusion query heap, using fake sample counts");
    return false;
  }

  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(buffer_desc, GetOcclusionQueryReadbackSize(),
                                              D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesReadback,
                                             GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                             &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&occlusion_query_readback_)))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to allocate occlusion query readback buffer, using fake "
        "sample counts");
    occlusion_query_heap_.Reset();
    return false;
  }

  D3D12_RANGE read_range = {0, GetOcclusionQueryReadbackSize()};
  void* mapping = nullptr;
  if (FAILED(occlusion_query_readback_->Map(0, &read_range, &mapping))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to map occlusion query readback buffer, using fake sample "
        "counts");
    occlusion_query_readback_.Reset();
    occlusion_query_heap_.Reset();
    return false;
  }

  occlusion_query_readback_mapping_ = mapping;
  occlusion_query_resources_available_ = true;
  return true;
}

void D3D12CommandProcessor::ShutdownOcclusionQueryResources() {
  DisableHostOcclusionQueries();
  // Deferred results read the readback buffer.
  if (zpd_query_slots_.GetPendingCount()) {
    AwaitAllQueueOperationsCompletion();
    if (zpd_query_slots_.GetPendingCount()) {
      gpu_completion_queue_.Cancel();
    }
  }

  if (occlusion_query_readback_ && occlusion_query_readback_mapping_) {
    occlusion_query_readback_->Unmap(0, nullptr);
  }
  occlusion_query_readback_mapping_ = nullptr;
  occlusion_query_readback_.Reset();
  occlusion_query_heap_.Reset();
}

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
void D3D12CommandProcessor::InitializeGPUTiming() {
  gpu_timing_ = false;
  gpu_time_counters_ = {};
  if (!rex::platform::IsGPUTimingRequested()) {
    rex::platform::SetRunInfo("gpu_timing", "off");
    return;
  }
  const gpu::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  UINT64 frequency = 0;
  if (!device || FAILED(provider.GetDirectQueue()->GetTimestampFrequency(&frequency)) ||
      !frequency) {
    REXGPU_WARN("perf.gpu_timing: the Direct3D 12 queue has no timestamp frequency");
    rex::platform::SetRunInfo("gpu_timing", "unavailable");
    return;
  }
  D3D12_QUERY_HEAP_DESC heap_desc;
  heap_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  heap_desc.Count = 2 * GPUTimestampRing::kSlotCount;
  heap_desc.NodeMask = 0;
  D3D12_RESOURCE_DESC buffer_desc;
  gpu::d3d12::objects::FillBufferResourceDesc(
      buffer_desc, sizeof(u64) * 2 * GPUTimestampRing::kSlotCount, D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&gpu_timestamp_heap_))) ||
      FAILED(device->CreateCommittedResource(&gpu::d3d12::objects::kHeapPropertiesReadback,
                                             provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&gpu_timestamp_readback_)))) {
    REXGPU_WARN("perf.gpu_timing: failed to create the Direct3D 12 timestamp queries");
    ShutdownGPUTiming();
    rex::platform::SetRunInfo("gpu_timing", "unavailable");
    return;
  }
  gpu_timestamp_ring_.Configure(64, 1.0e9 / static_cast<f64>(frequency));
  gpu_timing_ = true;
  rex::platform::SetRunInfo("gpu_timing", "on");
}

void D3D12CommandProcessor::ShutdownGPUTiming() {
  gpu_timing_ = false;
  gpu_timestamp_readback_.Reset();
  gpu_timestamp_heap_.Reset();
}

void D3D12CommandProcessor::CollectGPUTimestamps(u64 first_submission, u64 last_submission) {
  // A removed device reports UINT64_MAX as completed.
  last_submission = std::min(last_submission, submission_current_ - 1);
  const D3D12_RANGE read_range = {0, sizeof(u64) * 2 * GPUTimestampRing::kSlotCount};
  void* mapping = nullptr;
  const bool mapped = SUCCEEDED(gpu_timestamp_readback_->Map(0, &read_range, &mapping));
  const u64* ticks = static_cast<const u64*>(mapping);
  for (u64 submission = first_submission + 1; submission <= last_submission; ++submission) {
    const u32 slot = gpu_timestamp_ring_.SlotOf(submission);
    if (slot == GPUTimestampRing::kNoSlot) {
      continue;
    }
    if (mapped) {
      gpu_timestamp_ring_.Complete(submission, ticks[size_t{2} * slot],
                                   ticks[size_t{2} * slot + 1]);
    } else {
      gpu_timestamp_ring_.Drop(submission);
    }
  }
  if (mapped) {
    const D3D12_RANGE written_range = {};
    gpu_timestamp_readback_->Unmap(0, &written_range);
  }
  if (!gpu_time_counters_.Add(gpu_timestamp_ring_.TakeTotals())) {
    REXGPU_WARN(
        "perf.gpu_timing: most Direct3D 12 timestamp results are implausible, timing stopped");
    rex::platform::SetRunInfo("gpu_timing", "unavailable");
    gpu_timing_ = false;
  }
}
#endif

void D3D12CommandProcessor::DisableHostOcclusionQueries() {
  AbandonZpdLifecycleQuery();
  if (active_occlusion_query_.valid && occlusion_query_heap_) {
    u32 host_index = active_occlusion_query_.host_index;
    // Clear before EndSubmission so its safety net does not issue a second EndQuery.
    active_occlusion_query_ = {};
    if (BeginSubmission(true)) {
      EndZpdHostQuery(host_index, false);
      EndSubmission(false);
    }
  } else {
    active_occlusion_query_ = {};
  }
  occlusion_query_cursor_ = 0;
  occlusion_query_resources_available_ = false;
}

void D3D12CommandProcessor::TransitionZpdCounterBuffer(D3D12_RESOURCE_STATES state) {
  PushTransitionBarrier(zpd_counter_buffer_.Get(), zpd_counter_buffer_.SetState(state), state);
}

void D3D12CommandProcessor::BeginZpdHostQuery(u32 host_index) {
  if (!IsZpdInterlockCounterUsed()) {
    deferred_command_list_.D3DBeginQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                         host_index);
    return;
  }
  // After the shader adds and readback copies of the slot's earlier use.
  TransitionZpdCounterBuffer(D3D12_RESOURCE_STATE_COPY_DEST);
  SubmitBarriers();
  zpd_counter_buffer_.Clear(
      host_index, [this](auto... args) { deferred_command_list_.D3DCopyBufferRegion(args...); });
  zpd_counter_slot_ = host_index;
}

void D3D12CommandProcessor::EndZpdHostQuery(u32 host_index, bool copy) {
  if (!IsZpdInterlockCounterUsed()) {
    deferred_command_list_.D3DEndQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                       host_index);
    if (copy) {
      deferred_command_list_.D3DResolveQueryData(
          occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, host_index, 1,
          occlusion_query_readback_.Get(), sizeof(u64) * host_index);
    }
    return;
  }
  zpd_counter_slot_ = zpd_interlock_counter::kNoSlot;
  if (!copy) {
    return;
  }
  TransitionZpdCounterBuffer(D3D12_RESOURCE_STATE_COPY_SOURCE);
  SubmitBarriers();
  zpd_counter_buffer_.CopyToReadback(
      host_index, occlusion_query_readback_.Get(),
      [this](auto... args) { deferred_command_list_.D3DCopyBufferRegion(args...); });
}

u64 D3D12CommandProcessor::GetZpdHostQueryResult(u32 host_index) const {
  return IsZpdInterlockCounterUsed()
             ? ZpdCounterBuffer::GetResult(occlusion_query_readback_mapping_, host_index)
             : static_cast<const u64*>(occlusion_query_readback_mapping_)[host_index];
}

bool D3D12CommandProcessor::BeginGuestOcclusionQuery(u32 sample_count_address) {
  if (!GetXenosSettings().occlusion_query_enable.Get() || !occlusion_query_resources_available_) {
    return false;
  }
  if (active_occlusion_query_.valid) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Occlusion query begin issued while another query is active");
    DisableHostOcclusionQueries();
    return false;
  }

  u32 host_index = 0;
  if (!AcquireHostOcclusionQuery(host_index)) {
    return false;
  }
  if (!BeginSubmission(true)) {
    return false;
  }

  BeginZpdHostQuery(host_index);
  active_occlusion_query_.sample_count_address = sample_count_address;
  active_occlusion_query_.host_index = host_index;
  active_occlusion_query_.valid = true;
  return true;
}

bool D3D12CommandProcessor::EndGuestOcclusionQuery(xenos::DepthSampleCounts* sample_counts) {
  if (!GetXenosSettings().occlusion_query_enable.Get() || !occlusion_query_resources_available_ ||
      !active_occlusion_query_.valid || !occlusion_query_heap_ || !occlusion_query_readback_) {
    return false;
  }

  u32 host_index = active_occlusion_query_.host_index;
  active_occlusion_query_ = {};

  if (!BeginSubmission(true)) {
    return false;
  }

  EndZpdHostQuery(host_index, true);

  if (!EndSubmission(false)) {
    return false;
  }

  u64 query_submission = submission_current_ ? submission_current_ - 1 : 0;
  CheckSubmissionFence(query_submission);
  if (submission_completed_ < query_submission) {
    return false;
  }
  if (!occlusion_query_readback_mapping_) {
    return false;
  }

  u32 scale_x = texture_cache_ ? texture_cache_->GetDrawResolutionScaleX() : 1;
  u32 scale_y = texture_cache_ ? texture_cache_->GetDrawResolutionScaleY() : 1;
  u32 samples = NormalizeOcclusionSamples(GetZpdHostQueryResult(host_index), scale_x, scale_y);
  WriteGuestOcclusionResult(sample_counts, samples);
  return true;
}

bool D3D12CommandProcessor::ExecuteZpdLifecycleEvent(memory::RingBuffer* reader, u32 count) {
  // The ZPD model switches here, on the command processor thread.
  AbandonGuestOcclusionQuery();
  u32 address = 0;
  xenos::DepthSampleCounts* sample_counts = ReadZpdEvent(reader, count, address);
  if (!sample_counts) {
    return true;
  }
  const bool host_queries = GetXenosSettings().occlusion_query_enable.Get() &&
                            occlusion_query_resources_available_ && occlusion_query_heap_ &&
                            occlusion_query_readback_mapping_ != nullptr;
  ZpdHost host(*this, sample_counts, address);
  const bool running_requested = GetXenosSettings().zpd_running_counter.Get();
  if (running_requested != zpd_lifecycle_.IsRunningRequested() || zpd_lifecycle_.IsStopPending()) {
    // Reports the other mode deferred land first.
    AwaitGpuCompletionsBeforeGuestWrite();
    zpd_lifecycle_.SetRunning(host, running_requested);
  }
  const bool running = zpd_lifecycle_.IsRunning();
  bool is_end = IsZpdEndReport(*sample_counts);
  // With no query to end, a marker whose result is pending is stale: the GPU wrote that result
  // before this event, so this is a BEGIN reusing the report.
  const bool maybe_stale =
      running ? zpd_lifecycle_.MayHoldStaleEndMarker(address)
              : !zpd_lifecycle_.IsActive() && zpd_report_retires_.IsPending(address);
  if (is_end && maybe_stale) {
    AwaitGpuCompletions();
    is_end = IsZpdEndReport(*sample_counts);
  }
  if (running) {
    zpd_lifecycle_.OnRunningEvent(host, is_end, address, host_queries);
  } else {
    zpd_lifecycle_.OnEvent(host, is_end, address, host_queries);
  }
  return true;
}

void D3D12CommandProcessor::AbandonGuestOcclusionQuery() {
  if (!active_occlusion_query_.valid) {
    return;
  }
  u32 host_index = active_occlusion_query_.host_index;
  active_occlusion_query_ = {};
  if (submission_open_ && occlusion_query_heap_) {
    EndZpdHostQuery(host_index, false);
  }
}

void D3D12CommandProcessor::AbandonZpdLifecycleQuery(bool drop) {
  if (!zpd_lifecycle_.IsTracking()) {
    return;
  }
  ZpdHost host(*this);
  if (drop) {
    zpd_lifecycle_.Drop(host);
  } else {
    zpd_lifecycle_.Abandon(host);
  }
}

bool D3D12CommandProcessor::AcquireHostOcclusionQuery(u32& host_index) {
  AcquireOcclusionQueryIndex(host_index);
  const u32 index = host_index;
  if (zpd_query_slots_.IsPending(index) &&
      !AwaitGpuCompletionsUntil(
          gpu_completion_queue_, submission_open_ ? submission_current_ : 0,
          [this](u64 submission) { CheckSubmissionFence(submission); },
          [this, index] { return !zpd_query_slots_.IsPending(index); })) {
    return false;
  }
  zpd_query_slots_.TakeForUse(index);
  return true;
}

void D3D12CommandProcessor::RetireZpdResult(const ZpdRetire& retire, bool completed) {
  const bool running = retire.running_ticket != 0;
  const bool write = !running && zpd_report_retires_.Finish(retire.address, retire.sequence);
  auto* sample_counts =
      write ? GetPhysicalForWrite<xenos::DepthSampleCounts>(physical_memory_, retire.address,
                                                            sizeof(xenos::DepthSampleCounts))
            : nullptr;
  if (!completed || !occlusion_query_readback_mapping_) {
    zpd_query_slots_.Release(retire.host_indices, false);
    if (running) {
      ZpdHost host(*this);
      zpd_lifecycle_.OnIntervalResolved(host, retire.running_ticket, false, 0);
    } else if (sample_counts) {
      WriteFakeSampleCounts(*sample_counts, true);
    }
    return;
  }
  u64 host_samples = 0;
  for (u32 host_index : retire.host_indices) {
    host_samples += std::min(GetZpdHostQueryResult(host_index), ~host_samples);
  }
  zpd_query_slots_.Release(retire.host_indices, false);
  if (running) {
    ZpdHost host(*this);
    zpd_lifecycle_.OnIntervalResolved(
        host, retire.running_ticket, true,
        NormalizeOcclusionSamples(host_samples, retire.scale_x, retire.scale_y));
    return;
  }
  WriteGuestOcclusionResult(
      sample_counts, NormalizeOcclusionSamples(host_samples, retire.scale_x, retire.scale_y));
}

void D3D12CommandProcessor::PollGpuCompletions() {
  // Completion work waiting for the open submission needs it submitted.
  if (submission_open_ && gpu_completion_queue_.GetNewestSubmission() >= submission_current_) {
    EndSubmission(false);
  }
  CheckSubmissionFence(0);
}

void D3D12CommandProcessor::AwaitGpuCompletions() {
  AwaitAllGpuCompletions(gpu_completion_queue_,
                         [this](u64 submission) { CheckSubmissionFence(submission); });
}

void D3D12CommandProcessor::WriteGuestOcclusionResult(xenos::DepthSampleCounts* sample_counts,
                                                      u32 samples) {
  if (!sample_counts) {
    return;
  }
  WriteSampleCounts(*sample_counts, samples);
  REX_PERF_INC("zpd_host_results");
}

void D3D12CommandProcessor::WriteGammaRampSRV(bool is_pwl,
                                              D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  D3D12_SHADER_RESOURCE_VIEW_DESC desc;
  desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  desc.Buffer.StructureByteStride = 0;
  desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
  if (is_pwl) {
    desc.Format = DXGI_FORMAT_R16G16_UINT;
    desc.Buffer.FirstElement = 256 * 4 / 4;
    desc.Buffer.NumElements = 128 * 3;
  } else {
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = 256;
  }
  device->CreateShaderResourceView(gamma_ramp_buffer_.Get(), &desc, handle);
}

}  // namespace rex::gpu::d3d12
