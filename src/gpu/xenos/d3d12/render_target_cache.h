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

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/hash.h>
#include <rex/assert.h>
#include "gpu/xenos/d3d12/shared_memory.h"
#include "gpu/xenos/d3d12/texture_cache.h"
#include "gpu/xenos/d3d12/transfer_address.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.h"
#include "gpu/xenos/draw_state.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/memory.h>
#include "gpu/xenos/host/d3d12/d3d12_cpu_descriptor_pool.h"
#include "gpu/xenos/host/d3d12/d3d12_provider.h"
#include "gpu/xenos/host/d3d12/d3d12_upload_buffer_pool.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"
namespace rex::gpu::d3d12 {

class D3D12CommandProcessor;

class D3D12RenderTargetCache final : public RenderTargetCache {
 public:
  D3D12RenderTargetCache(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                         IPhysicalMemory& memory, u32 draw_resolution_scale_x,
                         u32 draw_resolution_scale_y, D3D12CommandProcessor& command_processor,
                         bool bindless_resources_used)
      : RenderTargetCache(register_file, settings, memory, draw_resolution_scale_x,
                          draw_resolution_scale_y),
        command_processor_(command_processor),
        bindless_resources_used_(bindless_resources_used) {}
  ~D3D12RenderTargetCache() override;

  /** Creates the EDRAM buffer, descriptors, root signatures and pipelines. */
  bool Initialize();
  void Shutdown(bool from_destructor = false);

  void CompletedSubmissionUpdated();
  void BeginSubmission();

  Path GetPath() const override { return path_; }

  bool Update(bool is_rasterization_done, xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
              u32 normalized_color_mask, const Shader& vertex_shader) override;

  void InvalidateCommandListRenderTargets() {
    are_current_command_list_render_targets_valid_ = false;
  }

  bool IsMSAA2xSupported() const { return msaa_2x_supported_; }

  void WriteEDRAMRawSRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  void WriteEDRAMRawUAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  void WriteEDRAMUintPow2SRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                       u32 element_size_bytes_pow2);
  void WriteEDRAMUintPow2UAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                       u32 element_size_bytes_pow2);

  /**
   * Resolves to a shared memory area according to the current registers and clears the render
   * targets if needed. Requires a frame in progress. Descriptors cover the full shared memory
   * without resolution scaling, or the range of the scaled resolve buffer with scaling, as only
   * 128 * 2^20 R32 elements must be addressable (D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP).
   *
   * @param shared_memory Shared memory receiving the resolve.
   * @param texture_cache Texture cache to invalidate over the written range.
   * @param written_address_out Receives the start of the written range.
   * @param written_length_out Receives the length of the written range.
   * @param written_scaled_out Receives whether the copy went to the resolution-scaled resolve
   *        memory rather than shared memory, may be null.
   */
  bool Resolve(IPhysicalMemory& memory, D3D12SharedMemory& shared_memory,
               D3D12TextureCache& texture_cache, u32& written_address_out, u32& written_length_out,
               bool* written_scaled_out = nullptr);

  bool IsGammaRenderTargetAsUnorm16() const { return gamma_render_target_as_unorm16_; }
  /** Whether draws may write 16-bit float host render targets as bits through unorm views. */
  bool IsFloat16RenderTargetBitsUsed() const { return float16_render_target_bits_; }
  /** The bound color render targets the last updated draw writes as float16 bits. */
  u32 GetLastUpdateColorFloat16Bits() const { return last_update_color_float16_bits_; }

  /**
   * Reports whether fixed16 values are truncated to the -1 to 1 range of R16G16[B16A16]_SNORM
   * instead of the needed -32 to 32. Per project configuration can override it.
   */
  bool IsFixed16TruncatedToMinus1To1() const;
  /**
   * Whether 16-bit fixed EDRAM components have 10 fraction bits, as in
   * gpu/xenos/pipeline/render_target/fixed16_edram.h.
   */
  bool IsFixed16S5Point10() const;
  /**
   * Whether 16-bit fixed host render targets remap the color and the alpha separately, as
   * draw_state::GetFixed16RemappedOutputs says.
   */
  bool IsFixed16RemapPerChannel() const;

  bool IsDepthFloat24Rounded() const { return depth_float24_round_; }
  bool IsDepthFloat24ConvertedInPixelShader() const {
    return depth_float24_convert_in_pixel_shader_;
  }

  DXGI_FORMAT GetColorResourceDXGIFormat(xenos::ColorRenderTargetFormat format) const;
  DXGI_FORMAT GetColorDrawDXGIFormat(xenos::ColorRenderTargetFormat format) const;
  /** Of the 16-bit unorm view of a 16-bit float format, or DXGI_FORMAT_UNKNOWN. */
  static DXGI_FORMAT GetColorFloat16BitsDXGIFormat(xenos::ColorRenderTargetFormat format);
  DXGI_FORMAT GetColorOwnershipTransferDXGIFormat(xenos::ColorRenderTargetFormat format,
                                                  bool* is_integer_out = nullptr) const;
  static DXGI_FORMAT GetDepthResourceDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthDSVDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthSRVDepthDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthSRVStencilDXGIFormat(xenos::DepthRenderTargetFormat format);

 protected:
  u32 GetMaxRenderTargetWidth() const override { return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION; }
  u32 GetMaxRenderTargetHeight() const override { return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION; }

  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override;
  u64 GetRenderTargetUseFrame() const override;
  void RenderTargetReused(RenderTarget& render_target, RenderTargetKey old_key) override;

  bool IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat format) const override;
  bool IsDepthFloat24ConversionSupported() const override { return true; }
  bool IsDepthFloat24ConversionRounded() const override { return depth_float24_round_; }

  bool IsGammaFormatHostStorageSeparate() const override;

  void RequestPixelShaderInterlockBarrier() override;

 private:
  /** Ordered by barrier strength. */
  enum class EDRAMBufferModificationStatus : u8 {
    kUnmodified,
    /** Needs a commit before the next overlapping ROV usage. */
    kAsROV,
    /** Needs a commit before any next ROV usage. */
    kAsUAV,
  };
  void TransitionEDRAMBuffer(D3D12_RESOURCE_STATES new_state);
  void MarkEDRAMBufferModified(
      EDRAMBufferModificationStatus modification_status = EDRAMBufferModificationStatus::kAsUAV);
  void CommitEDRAMBufferUAVWrites(
      EDRAMBufferModificationStatus commit_status = EDRAMBufferModificationStatus::kAsROV);

  D3D12CommandProcessor& command_processor_;
  bool bindless_resources_used_;

  Path path_ = Path::kHostRenderTargets;

  /**
   * With host render targets, an EDRAM sized scratch buffer for guest data copied from host render
   * targets during resolves, and for host float32 depth in ownership transfers when the host depth
   * texture and the destination are the same. With ROV, the buffer holding the EDRAM data.
   */
  ID3D12Resource* edram_buffer_ = nullptr;
  D3D12_RESOURCE_STATES edram_buffer_state_;
  EDRAMBufferModificationStatus edram_buffer_modification_status_ =
      EDRAMBufferModificationStatus::kUnmodified;

  /** SRV and UAV descriptors of the EDRAM buffer in a non shader visible heap. */
  enum class EDRAMBufferDescriptorIndex : u8 {
    kRawSRV,
    kR32UintSRV,
    kR32G32UintSRV,
    kR32G32B32A32UintSRV,
    kRawUAV,
    kR32UintUAV,
    kR32G32UintUAV,
    kR32G32B32A32UintUAV,

    kCount,
  };
  ID3D12DescriptorHeap* edram_buffer_descriptor_heap_ = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE edram_buffer_descriptor_heap_start_;

  /**
   * Parameter 0 is draw_state::ResolveCopyShaderConstants or its DestRelative, parameter 1 the
   * destination (shared memory or a part of it), parameter 2 the source (EDRAM).
   */
  ID3D12RootSignature* resolve_copy_root_signature_ = nullptr;
  struct ResolveCopyShaderCode {
    const void* unscaled;
    size_t unscaled_size;
    const void* scaled;
    size_t scaled_size;
  };
  static const ResolveCopyShaderCode
      kResolveCopyShaders[static_cast<size_t>(draw_state::ResolveCopyShaderIndex::kCount)];
  ID3D12PipelineState*
      resolve_copy_pipelines_[static_cast<size_t>(draw_state::ResolveCopyShaderIndex::kCount)] = {};
  /** For the copies to unscaled memory with resolution scaling. */
  ID3D12RootSignature* resolve_copy_native_root_signature_ = nullptr;
  /** The copies of resolves at 1x, only when IsDrawScaleNativePossible. */
  ID3D12PipelineState* resolve_copy_native_pipelines_[static_cast<size_t>(
      draw_state::ResolveCopyShaderIndex::kCount)] = {};

  class D3D12RenderTarget final : public RenderTarget {
   public:
    /**
     * Creates a host render target. descriptor_load_separate is present when the DXGI formats
     * differ for drawing and bit exact loading, which preserves NaN patterns across EDRAM tile
     * ownership transfers in floating point formats and keeps the 2 representations of -1 apart
     * in snorm formats.
     *
     * @param key Selects the EDRAM base, pitch, MSAA sample count, depth or color and format.
     * @param descriptor_load_separate Descriptor for bit exact loading, if the format differs.
     * @param descriptor_float16_bits 16-bit unorm view for writing float16 bits, if used.
     */
    D3D12RenderTarget(RenderTargetKey key, ID3D12Resource* resource,
                      gpu::d3d12::D3D12CPUDescriptorPool::Descriptor&& descriptor_draw,
                      gpu::d3d12::D3D12CPUDescriptorPool::Descriptor&& descriptor_load_separate,
                      gpu::d3d12::D3D12CPUDescriptorPool::Descriptor&& descriptor_float16_bits,
                      gpu::d3d12::D3D12CPUDescriptorPool::Descriptor&& descriptor_srv,
                      gpu::d3d12::D3D12CPUDescriptorPool::Descriptor&& descriptor_srv_stencil,
                      D3D12_RESOURCE_STATES resource_state)
        : RenderTarget(key),
          resource_(resource),
          descriptor_draw_(std::move(descriptor_draw)),
          descriptor_load_separate_(std::move(descriptor_load_separate)),
          descriptor_float16_bits_(std::move(descriptor_float16_bits)),
          descriptor_srv_(std::move(descriptor_srv)),
          descriptor_srv_stencil_(std::move(descriptor_srv_stencil)),
          resource_state_(resource_state) {}

    ID3D12Resource* GetResource() const { return resource_.Get(); }
    const gpu::d3d12::D3D12CPUDescriptorPool::Descriptor& GetDescriptorDraw() const {
      return descriptor_draw_;
    }
    const gpu::d3d12::D3D12CPUDescriptorPool::Descriptor& GetDescriptorSRV() const {
      return descriptor_srv_;
    }
    const gpu::d3d12::D3D12CPUDescriptorPool::Descriptor& GetDescriptorSRVStencil() const {
      return descriptor_srv_stencil_;
    }
    const gpu::d3d12::D3D12CPUDescriptorPool::Descriptor& GetDescriptorLoadSeparate() const {
      return descriptor_load_separate_;
    }

    /** The 16-bit unorm view of 16-bit float formats with float16_render_target_bits. */
    const gpu::d3d12::D3D12CPUDescriptorPool::Descriptor& GetDescriptorFloat16Bits() const {
      return descriptor_float16_bits_;
    }

    D3D12_RESOURCE_STATES SetResourceState(D3D12_RESOURCE_STATES new_state) {
      D3D12_RESOURCE_STATES old_state = resource_state_;
      resource_state_ = new_state;
      return old_state;
    }

    u32 GetTemporarySRVDescriptorIndex() const { return temporary_srv_descriptor_index_; }
    void SetTemporarySRVDescriptorIndex(u32 index) { temporary_srv_descriptor_index_ = index; }
    u32 GetTemporarySRVDescriptorIndexStencil() const {
      return temporary_srv_descriptor_index_stencil_;
    }
    void SetTemporarySRVDescriptorIndexStencil(u32 index) {
      temporary_srv_descriptor_index_stencil_ = index;
    }
    u32 GetTemporarySortIndex() const { return temporary_sort_index_; }
    void SetTemporarySortIndex(u32 index) { temporary_sort_index_ = index; }

   private:
    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
    gpu::d3d12::D3D12CPUDescriptorPool::Descriptor descriptor_draw_;
    gpu::d3d12::D3D12CPUDescriptorPool::Descriptor descriptor_load_separate_;
    gpu::d3d12::D3D12CPUDescriptorPool::Descriptor descriptor_float16_bits_;
    /** Non shader visible, copied to make shader visible descriptors. */
    gpu::d3d12::D3D12CPUDescriptorPool::Descriptor descriptor_srv_;
    gpu::d3d12::D3D12CPUDescriptorPool::Descriptor descriptor_srv_stencil_;
    D3D12_RESOURCE_STATES resource_state_;
    /** Temporary storage for indices in transfers and dumps. */
    u32 temporary_srv_descriptor_index_ = UINT32_MAX;
    u32 temporary_srv_descriptor_index_stencil_ = UINT32_MAX;
    u32 temporary_sort_index_ = 0;
  };

  /**
   * Transitions a render target. Depth is transitioned under its sample positions, and multisampled
   * depth drawn at Xenos positions is decompressed in place before leaving DEPTH_WRITE, as shader
   * reads may interpret compressed depth with the standard positions.
   */
  void TransitionRenderTarget(D3D12RenderTarget& render_target, D3D12_RESOURCE_STATES new_state);

  enum TransferCBVRegister : u8 {
    kTransferCBVRegisterStencilMask,
    kTransferCBVRegisterAddress,
    kTransferCBVRegisterHostDepthAddress,
  };
  enum TransferSRVRegister : u8 {
    kTransferSRVRegisterColor,
    kTransferSRVRegisterDepth,
    kTransferSRVRegisterStencil,
    kTransferSRVRegisterHostDepth,
    kTransferSRVRegisterCount,
  };
  enum TransferUsedRootParameter : u8 {
    /** Changed 8 times per transfer. */
    kTransferUsedRootParameterStencilMaskConstant,
    kTransferUsedRootParameterColorSRV,
    /** Mutually exclusive with ColorSRV. */
    kTransferUsedRootParameterDepthSRV,
    /** Mutually exclusive with ColorSRV. */
    kTransferUsedRootParameterStencilSRV,
    /** May be the same for different sources. */
    kTransferUsedRootParameterAddressConstant,
    kTransferUsedRootParameterHostDepthSRV,
    kTransferUsedRootParameterHostDepthAddressConstant,
    kTransferUsedRootParameterCount,

    kTransferUsedRootParameterStencilMaskConstantBit =
        static_cast<u32>(1) << kTransferUsedRootParameterStencilMaskConstant,
    kTransferUsedRootParameterColorSRVBit = static_cast<u32>(1)
                                            << kTransferUsedRootParameterColorSRV,
    kTransferUsedRootParameterDepthSRVBit = static_cast<u32>(1)
                                            << kTransferUsedRootParameterDepthSRV,
    kTransferUsedRootParameterStencilSRVBit = static_cast<u32>(1)
                                              << kTransferUsedRootParameterStencilSRV,
    kTransferUsedRootParameterAddressConstantBit = static_cast<u32>(1)
                                                   << kTransferUsedRootParameterAddressConstant,
    kTransferUsedRootParameterHostDepthSRVBit = static_cast<u32>(1)
                                                << kTransferUsedRootParameterHostDepthSRV,
    kTransferUsedRootParameterHostDepthAddressConstantBit =
        static_cast<u32>(1) << kTransferUsedRootParameterHostDepthAddressConstant,

    kTransferUsedRootParametersDescriptorMask =
        kTransferUsedRootParameterColorSRVBit | kTransferUsedRootParameterDepthSRVBit |
        kTransferUsedRootParameterStencilSRVBit | kTransferUsedRootParameterHostDepthSRVBit,
  };
  enum class TransferRootSignatureIndex : u8 {
    kColor,
    kDepth,
    kDepthStencil,
    kColorToStencilBit,
    kStencilToStencilBit,
    kColorAndHostDepth,
    kDepthAndHostDepth,
    kDepthStencilAndHostDepth,
    kCount,
  };
  static const u32
      kTransferUsedRootParameters[static_cast<size_t>(TransferRootSignatureIndex::kCount)];
  /**
   * Transfer modes. The modes with host depth use it if, converted to the guest format, it
   * matches the owner source, which keeps the host precision. Otherwise they use the title data,
   * which was significantly modified or possibly cleared. Stencil for SV_StencilRef always comes
   * from the guest source.
   */
  // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
  enum class TransferMode : u32 {
    /** 1 SRV (color texture), source constant. */
    kColorToDepth,
    /** 1 SRV (color texture), source constant. */
    kColorToColor,

    /**
     * 1 or 2 SRVs (depth texture, stencil texture if SV_StencilRef is supported), source
     * constant.
     */
    kDepthToDepth,
    /** 2 SRVs (depth texture, stencil texture), source constant. */
    kDepthToColor,

    /**
     * 1 SRV (color texture), mask constant (most frequently changed, 8 times per transfer),
     * source constant.
     */
    kColorToStencilBit,
    /** 1 SRV (stencil texture), mask constant, source constant. */
    kDepthToStencilBit,

    /** 2 SRVs (color texture, host depth texture or buffer), source and host depth constants. */
    kColorAndHostDepthToDepth,
    /**
     * For different source and destination depth formats. 2 or 3 SRVs (depth texture, stencil
     * texture if SV_StencilRef is supported, host depth texture or buffer), source constant,
     * host depth source constant.
     */
    kDepthAndHostDepthToDepth,

    kCount,
  };
  enum class TransferOutput : u8 {
    kColor,
    kDepth,
    /** Uses kTransferCBVRegisterStencilMask. */
    kStencilBit,
  };
  struct TransferModeTraits {
    TransferOutput output;
    TransferRootSignatureIndex root_signature_no_stencil_ref;
    TransferRootSignatureIndex root_signature_with_stencil_reference;
  };
  static const TransferModeTraits kTransferModes[static_cast<size_t>(TransferMode::kCount)];

  union TransferShaderKey {
    u32 key;
    struct {
      xenos::MSAASamples dest_msaa_samples : xenos::kMSAASamplesBits;
      u32 dest_resource_format : xenos::kRenderTargetFormatBits;
      xenos::MSAASamples source_msaa_samples : xenos::kMSAASamplesBits;
      /** Always 1x when host_depth_source_is_copy is true, to avoid duplicate pipelines. */
      xenos::MSAASamples host_depth_source_msaa_samples : xenos::kMSAASamplesBits;
      u32 source_resource_format : xenos::kRenderTargetFormatBits;
      /**
       * True when host depth, if fetched, is pre copied to the EDRAM buffer. As a scratch
       * buffer, it starts at destination (0, 0), its tiles are laid out linearly with the pitch of
       * the original render target, and 40 sample columns are not swapped, which only the color
       * source does.
       */
      u32 host_depth_source_is_copy : 1;
      /** The side is at 1x, kept there by draw_resolution_scale_threshold. */
      u32 dest_scale_native : 1;
      u32 source_scale_native : 1;

      // Last because it affects the root signature, extended by a stencil SRV for depth.
      static_assert(static_cast<size_t>(TransferMode::kCount) <= (static_cast<size_t>(1) << 3));
      TransferMode mode : 3;
    };

    TransferShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<TransferShaderKey>;
    bool operator==(const TransferShaderKey& other_key) const { return key == other_key.key; }
    bool operator!=(const TransferShaderKey& other_key) const { return !(*this == other_key); }
    bool operator<(const TransferShaderKey& other_key) const { return key < other_key.key; }
  };

  struct TransferInvocation {
    Transfer transfer;
    TransferShaderKey shader_key;
    TransferInvocation(const Transfer& transfer, const TransferShaderKey& shader_key)
        : transfer(transfer), shader_key(shader_key) {}
    /**
     * Sorts by shader key first to reduce pipeline state switches, then by source and start
     * tiles. Host depth render targets are ignored, as their existence is part of the shader key.
     */
    bool operator<(const TransferInvocation& other_invocation) const {
      if (shader_key != other_invocation.shader_key) {
        return shader_key < other_invocation.shader_key;
      }
      REX_ASSERT(transfer.source != nullptr);
      REX_ASSERT(other_invocation.transfer.source != nullptr);
      u32 source_index =
          static_cast<const D3D12RenderTarget*>(transfer.source)->GetTemporarySortIndex();
      u32 other_source_index =
          static_cast<const D3D12RenderTarget*>(other_invocation.transfer.source)
              ->GetTemporarySortIndex();
      if (source_index != other_source_index) {
        return source_index < other_source_index;
      }
      return transfer.start_tiles < other_invocation.transfer.start_tiles;
    }
    bool CanBeMergedIntoOneDraw(const TransferInvocation& other_invocation) const {
      return shader_key == other_invocation.shader_key &&
             transfer.AreSourcesSame(other_invocation.transfer);
    }
  };

  enum : u8 {
    kHostDepthStoreRootParameterConstants,
    kHostDepthStoreRootParameterSource,
    kHostDepthStoreRootParameterDest,
    kHostDepthStoreRootParameterCount,
  };

  enum DumpCbuffer : u8 {
    kDumpCbufferOffsets = kEDRAMDumpShaderDXBCCbufferOffsets,
    kDumpCbufferPitches = kEDRAMDumpShaderDXBCCbufferPitches,
    kDumpCbufferCount = kEDRAMDumpShaderDXBCCbufferCount,
    /** The resolve constants, only in the direct resolve shaders. */
    kDumpCbufferDirectResolve = kEDRAMDumpShaderDXBCCbufferDirectResolve,
  };

  enum DumpRootParameter : u8 {
    /** May be changed multiple times for the same source. */
    kDumpRootParameterOffsets,
    /** One resolve may need multiple sources. */
    kDumpRootParameterSource,

    /** May be different for different sources. */
    kDumpRootParameterColorPitches = kDumpRootParameterSource + 1,
    /** Only changed between 32bpp and 64bpp. */
    kDumpRootParameterColorEDRAM,

    kDumpRootParameterColorCount,

    /**
     * Changes as often as the source. The command processor cannot contiguously allocate
     * multiple descriptors with bindless.
     */
    kDumpRootParameterDepthStencil = kDumpRootParameterSource + 1,
    kDumpRootParameterDepthPitches,
    kDumpRootParameterDepthEDRAM,

    kDumpRootParameterDepthCount,

    /**
     * The direct resolve root signatures add the resolve constants after the dump parameters, and
     * bind shared memory where the dumps bind the EDRAM buffer.
     */
    kDumpRootParameterColorDirectResolve = kDumpRootParameterColorCount,
    kDumpRootParameterColorDirectCount,
    kDumpRootParameterDepthDirectResolve = kDumpRootParameterDepthCount,
    kDumpRootParameterDepthDirectCount,
  };

  struct DumpInvocation {
    ResolveCopyDumpRectangle rectangle;
    EDRAMDumpShaderKey pipeline_key;
    DumpInvocation(const ResolveCopyDumpRectangle& rectangle,
                   const EDRAMDumpShaderKey& pipeline_key)
        : rectangle(rectangle), pipeline_key(pipeline_key) {}
    /** Sorts by pipeline key first to reduce state switches, then by render target and rows. */
    bool operator<(const DumpInvocation& other_invocation) const {
      if (pipeline_key != other_invocation.pipeline_key) {
        return pipeline_key < other_invocation.pipeline_key;
      }
      REX_ASSERT(rectangle.render_target != nullptr);
      u32 render_target_index =
          static_cast<const D3D12RenderTarget*>(rectangle.render_target)->GetTemporarySortIndex();
      const ResolveCopyDumpRectangle& other_rectangle = other_invocation.rectangle;
      u32 other_render_target_index =
          static_cast<const D3D12RenderTarget*>(other_rectangle.render_target)
              ->GetTemporarySortIndex();
      if (render_target_index != other_render_target_index) {
        return render_target_index < other_render_target_index;
      }
      if (rectangle.row_first != other_rectangle.row_first) {
        return rectangle.row_first < other_rectangle.row_first;
      }
      return rectangle.row_first_start < other_rectangle.row_first_start;
    }
  };

  /**
   * Returns the transfer pipelines for a shader key, creating them on first use, or null if
   * creation failed. Returns one pipeline writing color or depth (or stencil via SV_StencilRef),
   * or eight pipelines writing stencil by discarding samples depending on whether they have the
   * bit from 1 << 0 to 1 << 7 set.
   */
  ID3D12PipelineState* const* GetOrCreateTransferPipelines(TransferShaderKey key);

  /**
   * Performs ownership transfers for render targets. Each render target or vector may be null or
   * empty when there is nothing to do for it. Barriers are inserted in one place where possible,
   * so without cross copying none are needed between transfers. With cross copying, the
   * destination state is chosen if its use precedes the source use, otherwise the source state,
   * matching the transfer order and avoiding a switch back and forth.
   *
   * @param resolve_clear_rectangle The rectangle from PrepareHostRenderTargetsResolveClear, may be
   * null.
   */
  void PerformTransfersAndResolveClears(
      u32 render_target_count, RenderTarget* const* render_targets,
      const std::vector<Transfer>* render_target_transfers,
      const u64* render_target_resolve_clear_values = nullptr,
      const Transfer::Rectangle* resolve_clear_rectangle = nullptr);

  /**
   * Takes 1 + xenos::kMaxColorRenderTargets render targets, depth first, then color.
   *
   * @param color_float16_bits The color ones bound through their 16-bit unorm views.
   */
  void SetCommandListRenderTargets(RenderTarget* const* depth_and_color_render_targets,
                                   u32 color_float16_bits);

  /**
   * Returns the compute pipeline dumping a host render target to the EDRAM buffer, or with
   * direct_resolve in the key, resolving it straight into shared memory, creating it on first use,
   * or null if creation failed.
   */
  ID3D12PipelineState* GetOrCreateDumpPipeline(EDRAMDumpShaderKey key);

  /**
   * Writes the host render targets of dump_rectangles_ straight into shared memory in the
   * destination's guest texture layout, or with resolution scaling into the scaled resolve range
   * in its layout, skipping edram_buffer_ and the copy back out of it. Records nothing and returns
   * false if it cannot, leaving the caller to dump and copy.
   *
   * @param copy_shader_constants Constants of the fast copy the resolve would have used.
   * @param dump_base Span of the source, from ResolveRequest::GetCopyEDRAMTileSpan.
   */
  bool DirectResolveRenderTargets(
      const draw_state::ResolveRequest& resolve_info,
      const draw_state::ResolveCopyShaderConstants& copy_shader_constants, u32 dump_base,
      u32 dump_row_length_used, u32 dump_pitch, D3D12SharedMemory& shared_memory,
      D3D12TextureCache& texture_cache);

  /**
   * Writes host render target contents within the rectangles from
   * ResolveRequest::GetCopyEDRAMTileSpan to edram_buffer_. The dump_* arguments are in tiles.
   *
   * @param dump_base The first tile.
   * @param native_layout Dumps in the 1x layout, with every render target in the range at 1x.
   */
  bool DumpRenderTargets(u32 dump_base, u32 dump_row_length_used, u32 dump_rows, u32 dump_pitch,
                         bool native_layout);

  bool use_stencil_reference_output_ = false;

  bool gamma_render_target_as_unorm16_ = false;
  bool float16_render_target_bits_ = false;
  u32 last_update_color_float16_bits_ = 0;

  bool depth_float24_round_ = false;
  bool depth_float24_convert_in_pixel_shader_ = false;

  bool msaa_2x_supported_ = false;

  std::shared_ptr<gpu::d3d12::D3D12CPUDescriptorPool> descriptor_pool_color_;
  std::shared_ptr<gpu::d3d12::D3D12CPUDescriptorPool> descriptor_pool_depth_;
  std::shared_ptr<gpu::d3d12::D3D12CPUDescriptorPool> descriptor_pool_srv_;
  gpu::d3d12::D3D12CPUDescriptorPool::Descriptor null_rtv_descriptor_ss_;
  gpu::d3d12::D3D12CPUDescriptorPool::Descriptor null_rtv_descriptor_ms_;

  const RenderTarget* current_command_list_render_targets_[1 + xenos::kMaxColorRenderTargets];
  u32 current_command_list_color_float16_bits_ = 0;
  bool are_current_command_list_render_targets_valid_ = false;

  /** Temporary storage for PerformTransfersAndResolveClears and DumpRenderTargets descriptors. */
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> current_temporary_descriptors_cpu_;
  std::vector<gpu::d3d12::objects::DescriptorCPUGPUHandlePair> current_temporary_descriptors_gpu_;

  ID3D12RootSignature* host_depth_store_root_signature_ = nullptr;
  ID3D12PipelineState*
      host_depth_store_pipelines_[static_cast<size_t>(xenos::MSAASamples::k4X) + 1] = {};

  std::unique_ptr<gpu::d3d12::D3D12UploadBufferPool> transfer_vertex_buffer_pool_;

  ID3D12RootSignature*
      transfer_root_signatures_[static_cast<size_t>(TransferRootSignatureIndex::kCount)] = {};
  std::unordered_map<TransferShaderKey, ID3D12PipelineState*, TransferShaderKey::Hasher>
      transfer_pipelines_;
  std::unordered_map<TransferShaderKey, std::array<ID3D12PipelineState*, 8>,
                     TransferShaderKey::Hasher>
      transfer_stencil_bit_pipelines_;

  /** Temporary storage for PerformTransfersAndResolveClears. */
  std::vector<TransferInvocation> current_transfer_invocations_;

  /** Temporary storage for DumpRenderTargets. */
  std::vector<ResolveCopyDumpRectangle> dump_rectangles_;
  std::vector<DumpInvocation> dump_invocations_;

  ID3D12RootSignature* dump_root_signature_color_ = nullptr;
  ID3D12RootSignature* dump_root_signature_depth_ = nullptr;
  /** Null if creation failed. */
  std::unordered_map<EDRAMDumpShaderKey, ID3D12PipelineState*, EDRAMDumpShaderKey::Hasher>
      dump_pipelines_;
  ID3D12RootSignature* direct_resolve_root_signature_color_ = nullptr;
  ID3D12RootSignature* direct_resolve_root_signature_depth_ = nullptr;
  u64 direct_resolve_attempt_count_ = 0;
  u64 direct_resolve_success_count_ = 0;
  u64 direct_resolve_fallback_count_ = 0;

  /** Parameter 0 is 2 root constants (red, green). */
  ID3D12RootSignature* uint32_rtv_clear_root_signature_ = nullptr;
  /** Indexed by [32 or 32_32][MSAA samples]. */
  ID3D12PipelineState*
      uint32_rtv_clear_pipelines_[2][static_cast<size_t>(xenos::MSAASamples::k4X) + 1] = {};

  std::vector<Transfer> clear_transfers_[2];

  std::vector<u32> built_shader_;

  ID3D12RootSignature* resolve_rov_clear_root_signature_ = nullptr;
  /** Clears 32bpp color or depth. */
  ID3D12PipelineState* resolve_rov_clear_32bpp_pipeline_ = nullptr;
  /** Clears 64bpp color. */
  ID3D12PipelineState* resolve_rov_clear_64bpp_pipeline_ = nullptr;
};

}  // namespace rex::gpu::d3d12
