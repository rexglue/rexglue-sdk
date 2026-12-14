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

#pragma once

#include <array>
#include <climits>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/types.h>
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include <rex/utility.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/texture/resolve_downscale.h"
#include "gpu/xenos/resolve_read_watch.h"
#include "gpu/xenos/zero_copy_policy.h"
#include "gpu/xenos/vulkan/constant_buffer_binding.h"
#include "gpu/xenos/vulkan/deferred_command_buffer.h"
#include "gpu/xenos/vulkan/vulkan_xenos_graphics_driver.h"
#include "gpu/xenos/vulkan/pipeline_cache.h"
#include "gpu/xenos/vulkan/primitive_processor.h"
#include "gpu/xenos/vulkan/render_target_cache.h"
#include "gpu/xenos/vulkan/shader.h"
#include "gpu/xenos/vulkan/shared_memory.h"
#include "gpu/xenos/vulkan/texture_cache.h"
#include "gpu/xenos/vulkan/texture_descriptor_reuse.h"
#include <rex/xenos/state.h>
#include <rex/hash.h>
#include "gpu/xenos/host/vulkan/linked_type_descriptor_set_allocator.h"
#include "gpu/xenos/host/vulkan/vulkan_presenter.h"
#include "gpu/xenos/host/vulkan/vulkan_provider.h"
#include "gpu/xenos/host/vulkan/vulkan_submission_tracker.h"
#include "gpu/xenos/host/vulkan/vulkan_upload_buffer_pool.h"
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
#include "gpu/xenos/xenos_counters.h"
#endif
#include "gpu/xenos/submission_history.h"
#include "gpu/xenos/zpd_pass_segments.h"
#include "gpu/xenos/zpd_interlock_counter.h"
#include "gpu/xenos/zpd_query_lifecycle.h"

namespace rex::gpu::vulkan {

class VulkanCommandProcessor : public CommandProcessor {
 public:
  enum class SingleTransientDescriptorLayout : u8 {
    kStorageBufferCompute,
    kStorageBufferPairCompute,
    /** A storage buffer at binding 0 and a storage image at binding 1. */
    kStorageBufferAndImageCompute,
    kCount,
  };

  class ScratchBufferAcquisition : public rex::MoveOnly {
   public:
    explicit ScratchBufferAcquisition() = default;
    explicit ScratchBufferAcquisition(VulkanCommandProcessor& command_processor, VkBuffer buffer,
                                      VkPipelineStageFlags stage_mask, VkAccessFlags access_mask)
        : command_processor_(&command_processor),
          buffer_(buffer),
          stage_mask_(stage_mask),
          access_mask_(access_mask) {}

    ScratchBufferAcquisition(ScratchBufferAcquisition&& acquisition) noexcept
        : command_processor_(std::exchange(acquisition.command_processor_, nullptr)),
          buffer_(std::exchange(acquisition.buffer_, VK_NULL_HANDLE)),
          stage_mask_(std::exchange(acquisition.stage_mask_, 0)),
          access_mask_(std::exchange(acquisition.access_mask_, 0)) {}
    ScratchBufferAcquisition& operator=(ScratchBufferAcquisition&& acquisition) noexcept {
      if (this == &acquisition) {
        return *this;
      }
      Release();
      command_processor_ = std::exchange(acquisition.command_processor_, nullptr);
      buffer_ = std::exchange(acquisition.buffer_, VK_NULL_HANDLE);
      stage_mask_ = std::exchange(acquisition.stage_mask_, 0);
      access_mask_ = std::exchange(acquisition.access_mask_, 0);
      return *this;
    }

    ~ScratchBufferAcquisition() { Release(); }

    /** Returns the buffer, or VK_NULL_HANDLE when acquisition failed or this was moved from. */
    VkBuffer GetBuffer() const { return buffer_; }

    VkPipelineStageFlags GetStageMask() const { return stage_mask_; }
    VkPipelineStageFlags SetStageMask(VkPipelineStageFlags new_stage_mask) {
      VkPipelineStageFlags old_stage_mask = stage_mask_;
      stage_mask_ = new_stage_mask;
      return old_stage_mask;
    }
    VkAccessFlags GetAccessMask() const { return access_mask_; }
    VkAccessFlags SetAccessMask(VkAccessFlags new_access_mask) {
      VkAccessFlags old_access_mask = access_mask_;
      access_mask_ = new_access_mask;
      return old_access_mask;
    }

   private:
    void Release() noexcept {
      if (buffer_ == VK_NULL_HANDLE) {
        return;
      }
      REX_ASSERT(command_processor_->scratch_buffer_used_);
      REX_ASSERT(command_processor_->scratch_buffer_ == buffer_);
      command_processor_->scratch_buffer_last_stage_mask_ = stage_mask_;
      command_processor_->scratch_buffer_last_access_mask_ = access_mask_;
      command_processor_->scratch_buffer_last_usage_submission_ =
          command_processor_->GetCurrentSubmission();
      command_processor_->scratch_buffer_used_ = false;
      buffer_ = VK_NULL_HANDLE;
    }

    VulkanCommandProcessor* command_processor_ = nullptr;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkPipelineStageFlags stage_mask_ = 0;
    VkAccessFlags access_mask_ = 0;
  };

  VulkanCommandProcessor(VulkanXenosGraphicsDriver* graphics_system, const TitleInfo& info,
                         IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                         IGuestInterrupts& interrupts);
  ~VulkanCommandProcessor();

  void ClearCaches() override;
  void InvalidateGPUMemory() override;
  void InitializeShaderStorage(const std::filesystem::path& cache_root, u32 title_id,
                               bool blocking) override;

  const VulkanSettings& GetVulkanSettings() const;
  /** Whether interlock draws count occlusion samples in the shader counter buffer. */
  bool IsZpdInterlockCounterUsed() const { return zpd_counter_buffer_ != VK_NULL_HANDLE; }

  /**
   * Whether render target cache passes use dynamic rendering rather than render passes. Render
   * passes are kept for sample locations that need VkRenderPassSampleLocationsBeginInfoEXT.
   */
  bool IsDynamicRenderingUsed() const;

  gpu::vulkan::VulkanDevice* GetVulkanDevice() const {
    return static_cast<const gpu::vulkan::VulkanProvider*>(graphics_system_->GetProvider())
        ->GetVulkanDevice();
  }

  bool CompileGLSLToSPIRV(VkShaderStageFlagBits stage, std::string_view source,
                          std::vector<u32>& spirv_out, std::string& error_out) const;

  /** Returns the deferred drawing command list for the open submission. */
  DeferredCommandBuffer& GetDeferredCommandBuffer() {
    REX_ASSERT(submission_open_);
    return deferred_command_buffer_;
  }

  bool IsSubmissionOpen() const { return submission_open_; }
  u64 GetCurrentSubmission() const {
    return submission_completed_ + static_cast<u64>(submissions_in_flight_fences_.size()) + 1;
  }
  u64 GetCompletedSubmission() const { return submission_completed_; }

  /**
   * Queues sparse binds. A submission sends them in 1 vkQueueBindSparse without waiting for a
   * semaphore, so binds between the completed and current submission and within 1 submission
   * must not touch overlapping memory.
   *
   * @param wait_stage_mask Pipeline stages that wait for the binds.
   */
  void SparseBindBuffer(VkBuffer buffer, u32 bind_count, const VkSparseMemoryBind* binds,
                        VkPipelineStageFlags wait_stage_mask);

  u64 GetCurrentFrame() const { return frame_current_; }
  u64 GetCompletedFrame() const { return frame_completed_; }

  /**
   * Inserts a buffer memory barrier. The submission must be open. Stage masks are 0 when no
   * pipeline stage accesses the resource in a synchronization scope.
   *
   * @param offset Range start in bytes.
   * @param size Range size in bytes.
   * @param skip_if_equal Whether to skip the barrier when source and destination are equal.
   * @return True when the barrier was inserted and not skipped.
   */
  bool PushBufferMemoryBarrier(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                               VkPipelineStageFlags src_stage_mask,
                               VkPipelineStageFlags dst_stage_mask, VkAccessFlags src_access_mask,
                               VkAccessFlags dst_access_mask,
                               u32 src_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                               u32 dst_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                               bool skip_if_equal = true);
  /**
   * Inserts an image memory barrier, with the same rules as PushBufferMemoryBarrier.
   *
   * @param old_layout Layout before the barrier.
   * @param new_layout Layout after the barrier.
   * @param skip_if_equal Whether to skip the barrier when source and destination are equal.
   * @param sample_locations Sample locations of a depth image, valid until the barriers are
   *                         submitted.
   * @return True when the barrier was inserted and not skipped.
   */
  bool PushImageMemoryBarrier(VkImage image, const VkImageSubresourceRange& subresource_range,
                              VkPipelineStageFlags src_stage_mask,
                              VkPipelineStageFlags dst_stage_mask, VkAccessFlags src_access_mask,
                              VkAccessFlags dst_access_mask, VkImageLayout old_layout,
                              VkImageLayout new_layout,
                              u32 src_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                              u32 dst_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                              bool skip_if_equal = true,
                              const VkSampleLocationsInfoEXT* sample_locations = nullptr);
  /**
   * @param force_end_render_pass Whether to end the render pass even without barriers.
   * @return True when barriers were submitted, which closes the render pass.
   */
  bool SubmitBarriers(bool force_end_render_pass);

  /**
   * Begins a render pass from the render target cache if not started yet. The submission must be
   * open.
   */
  void SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      VkRenderPass render_pass, const VulkanRenderTargetCache::Framebuffer* framebuffer);
  void SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      VkRenderPass render_pass, const VulkanRenderTargetCache::Framebuffer* framebuffer,
      VkImageView transfer_dest_view, bool transfer_dest_is_depth);
  /**
   * Ends the render pass. Needed before anything outside the render pass scope, including
   * pipeline barriers that are not part of it. The submission must be open.
   */
  void EndRenderPass();

  VkDescriptorSetLayout GetSingleTransientDescriptorLayout(
      SingleTransientDescriptorLayout transient_descriptor_layout) const {
    return descriptor_set_layouts_single_transient_[static_cast<size_t>(
        transient_descriptor_layout)];
  }
  /**
   * Destroys an image, its view and its memory once the current submission completes. Any may be
   * null.
   */
  void DestroyImageWhenIdle(VkImage image, VkImageView image_view, VkDeviceMemory memory);

  // A frame must be open.
  VkDescriptorSet AllocateSingleTransientDescriptor(
      SingleTransientDescriptorLayout transient_descriptor_layout);

  // The returned reference is valid until a cache clear. pipeline_layouts_mutex_ must be held.
  VkDescriptorSetLayout GetTextureDescriptorSetLayout(bool is_vertex, size_t texture_count,
                                                      size_t sampler_count);
  // The returned reference is valid until a cache clear. Callable from pipeline creation threads.
  const VulkanPipelineCache::IPipelineLayoutProvider* GetPipelineLayout(
      size_t texture_count_pixel, size_t sampler_count_pixel, size_t texture_count_vertex,
      size_t sampler_count_vertex);

  /**
   * Returns a temporary GPU side buffer within a submission for tasks like texture untiling and
   * resolving, with a null buffer on failure. May push a buffer memory barrier into the initial
   * usage. The submission must be open.
   *
   * @param size Buffer size in bytes.
   * @param initial_stage_mask Pipeline stages of the initial usage.
   * @param initial_access_mask Access of the initial usage.
   */
  ScratchBufferAcquisition AcquireScratchGPUBuffer(VkDeviceSize size,
                                                   VkPipelineStageFlags initial_stage_mask,
                                                   VkAccessFlags initial_access_mask);

  bool CanDispatchResolveDownscale() const { return resolve_downscale_pipeline_ != VK_NULL_HANDLE; }
  /**
   * Records downscale dispatches writing tile_count tiles of 1x data at dest_offset in dest_buffer
   * from the scaled resolve data at scaled_offset. The caller orders the accesses to both buffers.
   *
   * @param dest_offset A multiple of minStorageBufferOffsetAlignment.
   */
  bool DispatchResolveDownscale(const ResolveDownscaleSetup& setup, u64 scaled_offset,
                                u32 tile_count, VkBuffer dest_buffer, VkDeviceSize dest_offset);

  /**
   * Binds a graphics pipeline for host specific purposes, invalidating the affected state.
   * Keep flags are false after binding a pipeline with static state or when the caller bypasses
   * VulkanCommandProcessor tracking, and true only when the caller modifies the dynamic state
   * through that tracking.
   *
   * @param keep_dynamic_depth_bias True to keep the tracked dynamic depth bias.
   * @param keep_dynamic_blend_constants True to keep the tracked dynamic blend constants.
   * @param keep_dynamic_stencil_mask_ref True to keep the tracked stencil masks and references.
   */
  void BindExternalGraphicsPipeline(VkPipeline pipeline, bool keep_dynamic_depth_bias = false,
                                    bool keep_dynamic_blend_constants = false,
                                    bool keep_dynamic_stencil_mask_ref = false);
  void BindExternalComputePipeline(VkPipeline pipeline);
  void SetViewport(const VkViewport& viewport);
  void SetScissor(const VkRect2D& scissor);

 protected:
  bool SetupContext() override;
  void ShutdownContext() override;

  u64 GetGpuSubmissionOfRecordedWork() const override {
    return submission_open_ ? GetCurrentSubmission() : GetCurrentSubmission() - 1;
  }
  u64 GetGpuCompletedSubmission() const override { return submission_completed_; }
  void PollGpuCompletions() override;
  void AwaitGpuCompletions() override;

  void WriteRegister(u32 index, u32 value) override;
  void WriteRegistersFromMem(u32 start_index, u32* base, u32 num_registers) override;
  bool ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader, u32 packet,
                                          u32 count) override;

  bool IsVizPredicationAvailable() const override { return viz_query_pool_ != VK_NULL_HANDLE; }
  bool OpenVizSurvey(u32 id) override;
  bool CloseVizSurvey(u32 id, bool keep) override;
  bool IsZpdHostQueryOpen() const override {
    return active_occlusion_query_.valid || zpd_lifecycle_.IsActive();
  }

  void OnGammaRamp256EntryTableValueWritten() override;
  void OnGammaRampPWLValueWritten() override;
  void OnPrimaryBufferEnd() override;
  void OnGuestSync(readback::GuestSync sync) override;
  void SubmitBeforeGuestWrite() override;
  void PrepareForWait(bool is_memory, u32 address, u32 attempt) override;

  void IssueSwap(u32 frontbuffer_ptr, u32 frontbuffer_width, u32 frontbuffer_height) override;

  Shader* LoadShader(xenos::ShaderType shader_type, u32 guest_address, const u32* host_address,
                     u32 dword_count) override;

  /**
   * Issues a draw, running up to 2 iterations of the subsystem updates. A sampler overflow may
   * require awaiting a submission, possibly the current one, and earlier updates may then
   * reference objects destroyed by CompletedSubmissionUpdated.
   *
   * @param index_buffer_info Index buffer description, or null for auto indexed draws.
   * @param major_mode_explicit Whether the major mode was set explicitly.
   * @return False when a sampler could not be created, or overflowed twice because of too many
   *         unique samplers in a draw or a failed await.
   */
  bool IssueDraw(xenos::PrimitiveType prim_type, u32 index_count, IndexBuffer* index_buffer_info,
                 bool major_mode_explicit) override;
  bool IssueCopy() override;

 private:
  struct CommandBuffer {
    VkCommandPool pool;
    VkCommandBuffer buffer;
  };

  struct SparseBufferBind {
    VkBuffer buffer;
    size_t bind_offset;
    u32 bind_count;
  };

  union TextureDescriptorSetLayoutKey {
    u32 key;
    struct {
      /**
       * With both counts 0, descriptor_set_layout_empty_ is used instead. The key owns the layout
       * references.
       */
      u32 texture_count : 16;
      u32 sampler_count : 15;
      u32 is_vertex : 1;
    };

    TextureDescriptorSetLayoutKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<TextureDescriptorSetLayoutKey>;
    bool operator==(const TextureDescriptorSetLayoutKey& other_key) const {
      return key == other_key.key;
    }
    bool operator!=(const TextureDescriptorSetLayoutKey& other_key) const {
      return !(*this == other_key);
    }
  };

  union PipelineLayoutKey {
    u64 key;
    struct {
      // Pixel textures occupy the low bits because they vary more often.
      u16 texture_count_pixel;
      u16 sampler_count_pixel;
      u16 texture_count_vertex;
      u16 sampler_count_vertex;
    };

    PipelineLayoutKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<PipelineLayoutKey>;
    bool operator==(const PipelineLayoutKey& other_key) const { return key == other_key.key; }
    bool operator!=(const PipelineLayoutKey& other_key) const { return !(*this == other_key); }
  };

  class PipelineLayout : public VulkanPipelineCache::IPipelineLayoutProvider {
   public:
    explicit PipelineLayout(VkPipelineLayout pipeline_layout,
                            VkDescriptorSetLayout descriptor_set_layout_textures_vertex_ref,
                            VkDescriptorSetLayout descriptor_set_layout_textures_pixel_ref)
        : pipeline_layout_(pipeline_layout),
          descriptor_set_layout_textures_vertex_ref_(descriptor_set_layout_textures_vertex_ref),
          descriptor_set_layout_textures_pixel_ref_(descriptor_set_layout_textures_pixel_ref) {}
    VkPipelineLayout GetPipelineLayout() const override { return pipeline_layout_; }
    VkDescriptorSetLayout GetDescriptorSetLayoutTexturesVertexRef() const {
      return descriptor_set_layout_textures_vertex_ref_;
    }
    VkDescriptorSetLayout GetDescriptorSetLayoutTexturesPixelRef() const {
      return descriptor_set_layout_textures_pixel_ref_;
    }

   private:
    VkPipelineLayout pipeline_layout_;
    VkDescriptorSetLayout descriptor_set_layout_textures_vertex_ref_;
    VkDescriptorSetLayout descriptor_set_layout_textures_pixel_ref_;
  };

  struct UsedSingleTransientDescriptor {
    u64 frame;
    SingleTransientDescriptorLayout layout;
    VkDescriptorSet set;
  };

  struct UsedTextureTransientDescriptorSet {
    u64 frame;
    TextureDescriptorSetLayoutKey layout;
    VkDescriptorSet set;
  };

  enum SwapApplyGammaDescriptorSet : u8 {
    kSwapApplyGammaDescriptorSetRamp,
    kSwapApplyGammaDescriptorSetSource,

    kSwapApplyGammaDescriptorSetCount,
  };
  enum SwapApplyGammaComputeDescriptorSet : u8 {
    kSwapApplyGammaComputeDescriptorSetRamp,
    kSwapApplyGammaComputeDescriptorSetSource,
    kSwapApplyGammaComputeDescriptorSetDestination,

    kSwapApplyGammaComputeDescriptorSetCount,
  };
  struct SwapApplyGammaConstants {
    u32 size[2];
  };
  enum SwapFxaaDescriptorSet : u8 {
    kSwapFXAADescriptorSetSource,
    kSwapFXAADescriptorSetDestination,

    kSwapFXAADescriptorSetCount,
  };
  struct SwapFXAAConstants {
    u32 size[2];
    f32 size_inv[2];
  };

  /** Framebuffer for the current guest output image, with usage tracking. */
  struct SwapFramebuffer {
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    u64 version = UINT64_MAX;
    u64 last_submission = 0;
  };

  /**
   * Rechecks the submission number and reclaims per submission resources.
   *
   * @param await_submission Submission to await, 0 only checks status.
   */
  void CheckSubmissionFenceAndDeviceLoss(u64 await_submission);
  /**
   * Opens a submission. An open non frame submission is promoted to a frame when is_guest_command
   * is true. Unlike Direct3D 12, submission boundaries imply no memory barriers aside from an
   * incoming host write dependency (outgoing host reads are not covered). A guest command opens a
   * new full frame with resource cleanup and a pending capture start.
   *
   * @return True when a submission is open and the device is not lost.
   */
  bool BeginSubmission(bool is_guest_command);
  /**
   * Closes a submission. A swap closes the full frame with cache clearing and a pending capture
   * stop, whether or not the submission is closed.
   *
   * @return True when the submission completed, otherwise it stays open.
   */
  bool EndSubmission(bool is_swap);
  /** Ends the submission early by gpu.vulkan.early_submission_draws when the GPU is about to idle.
   */
  void EndSubmissionIfGpuAboutToIdle();
  /** Draws issued in the submission being recorded. */
  u32 submission_draw_count_ = 0;
  bool AwaitAllQueueOperationsCompletion() {
    CheckSubmissionFenceAndDeviceLoss(GetCurrentSubmission());
    return !submission_open_ && submissions_in_flight_fences_.empty();
  }
  /** Reports whether a submission can end immediately at the primary buffer end. */
  bool CanEndSubmissionImmediately() const;

  void ClearTransientDescriptorPools();
  /** IssueCopy within the debug marker of the resolve. */
  bool IssueResolve();
  bool IssueCopyReadbackResolvePath();
  /**
   * Reads a resolve back with gpu.vulkan.readback_transfer_queue. A read of the previous slot
   * leaves the copy of the new output into host memory to the transfer queue, from a device local
   * snapshot the graphics queue writes, once the graphics submission is submitted.
   */
  bool ReadBackResolveWithTransferQueue(ReadbackResolveMode readback_mode, u64 resolve_key,
                                        u32 written_address, u32 written_length,
                                        bool written_scaled);
  /** Resolves into imported guest memory and awaits the output as the readback mode says. */
  bool IssueCopyZeroCopyPath(ReadbackResolveMode readback_mode);
  /**
   * Resolves into the shared memory buffer and leaves the output there until the CPU accesses its
   * destination, a scaled resolve after its downscale.
   */
  bool IssueCopyOnAccessPath();
  /** Records a resolve for ResolveReadWatch and arms the read watch over its destination. */
  void NoteResolveForAccess(u32 address, u32 length, bool copyable);
  /** Submits recorded resolve output, so an access can copy it. */
  void SubmitResolveOutput();
  /**
   * Copies ranges of the shared memory buffer into guest memory from the accessing thread and
   * waits for it, through a readback buffer, or only waits with zero copy. Called one copy at a
   * time by resolve_read_watch_.
   */
  bool CopyResolveOutputToGuest(std::span<const PhysicalRange> ranges);
  void DestroyResolveFaultCopy();
  /**
   * Makes GPU output that lands in guest memory reach it as the await says, and before the next
   * sync point unless gpu.xenos.zero_copy_unordered_output is on.
   */
  void AwaitZeroCopyOutput(zero_copy::OutputAwait await);
  /**
   * Tells the primitive processor that recorded commands write a range of imported guest memory,
   * now and again once they complete, as no write watch sees those writes.
   */
  void NoteZeroCopyGuestWrite(u32 address, u32 length);
  bool IssueDrawMemexportReadbackFullPath(u32 total_size);
  bool IssueDrawMemexportReadbackFastPath(u32 total_size);
  /**
   * Before a draw, copies its export ranges into a changed bytes slot, or the slot staged for a
   * guest sync point when deferred. False when it did not.
   */
  bool SnapshotMemexportForReadback(u32 total_size, bool deferred);
  /** After a draw snapshotted for readback, writes back only the bytes exports changed. */
  void IssueDrawMemexportReadbackChangedBytes(u32 total_size, bool fast);
  /** Writes the oldest count pending changed bytes slots to guest memory. */
  void WritePendingChangedBytes(size_t count);
  /** Writes every pending changed bytes slot, awaiting the queue when a copy is in flight. */
  void FlushPendingChangedBytes();
  /** The draw's export ranges as staged readback ranges. */
  std::vector<readback::DeferredRange> GetMemexportDeferredRanges() const;
  /** After a draw, copies its export output into a slot written at the next guest sync point. */
  void StageMemexportReadback(u32 total_size, bool changed_bytes, bool awaited);
  /** Awaits the newest staged copy and writes every staged slot to guest memory. */
  void FlushDeferredMemexportReadback();
  /**
   * Before a draw or copy, writes the staged output if the draw's indices overlap it or a CPU write
   * invalidated a staged range, which a request would upload from guest memory.
   */
  void FlushDeferredMemexportBeforeGuestRead(const IndexBuffer* index_buffer_info);

  void SplitPendingBarrier();

  void DestroyScratchBuffer();
  bool InitializeOcclusionQueryResources();
  void ShutdownOcclusionQueryResources();
  /** Creates the visibility survey query pool and predicate buffer with conditional rendering. */
  void InitializeVizQueryResources();
  void ShutdownVizQueryResources();
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  /** Creates the timestamp query pool when perf.gpu_timing is set and the queue has timestamps. */
  void InitializeGPUTiming();
  void ShutdownGPUTiming();
  /** Reads the timestamps of the submissions after first_submission up to last_submission. */
  void CollectGPUTimestamps(u64 first_submission, u64 last_submission);
#endif
  bool BeginGuestOcclusionQuery(u32 sample_count_address);
  bool EndGuestOcclusionQuery(u32 sample_count_address);
  void DisableHostOcclusionQueries();
  void WriteGuestOcclusionResult(u32 sample_count_address, u32 samples);
  /** Makes the occlusion query readback visible to the host on non-coherent memory. */
  void InvalidateOcclusionQueryReadback();
  /** Bytes of the occlusion query readback buffer. */
  VkDeviceSize GetOcclusionQueryReadbackSize() const {
    return VkDeviceSize{IsZpdInterlockCounterUsed() ? zpd_interlock_counter::kReadbackSlotBytes
                                                    : static_cast<u32>(sizeof(u64))} *
           kMaxOcclusionQueries;
  }
  /**
   * Begins a host occlusion query outside a render pass: the query of the pool, or with the
   * interlock counter, the cleared counter slot that the following draws add to.
   *
   * @param reset_on_host Whether the pool query was reset on the host.
   */
  void BeginZpdHostQuery(u32 host_index, bool reset_on_host);
  /** Ends a host occlusion query outside a render pass, with copy copying its result back. */
  void EndZpdHostQuery(u32 host_index, bool copy);
  /** The samples of a host occlusion query copied back, after its submission completed. */
  u64 GetZpdHostQueryResult(u32 host_index) const;
  /** Adapts host queries to ZpdQueryLifecycle. */
  class ZpdHost;
  /** Runs one EVENT_WRITE_ZPD through zpd_lifecycle_. */
  bool ExecuteZpdLifecycleEvent(memory::RingBuffer* reader, u32 count);
  /** Ends the per-address query without a result, when the ZPD model switches. */
  void AbandonGuestOcclusionQuery();
  /**
   * Ends the lifecycle query without a result. With drop, for a switch to the per-address model,
   * also writes its queued reports and forgets its open queries.
   */
  void AbandonZpdLifecycleQuery(bool drop = false);
  /**
   * Takes a host occlusion query slot, waiting for a deferred retire that still reads it.
   *
   * @param reset_on_host Receives whether the slot was reset on the host, needing no reset.
   * @return False when the slot cannot be freed without ending the open submission.
   */
  bool AcquireHostOcclusionQuery(u32& host_index, bool& reset_on_host);
  /** A lifecycle END result written once its submission completes. */
  struct ZpdRetire {
    std::vector<u32> host_indices;
    u32 address = 0;
    u32 scale_x = 1;
    u32 scale_y = 1;
    u64 sequence = 0;
    // Nonzero for a running counter interval, which goes back to zpd_lifecycle_.
    u64 running_ticket = 0;
  };
  void RetireZpdResult(const ZpdRetire& retire, bool completed);
  /** Whether lifecycle queries keep their segments inside guest render passes. */
  bool ZpdInPassSegmentsEnabled() const;
  /** Resets slots for segments that begin inside a render pass. Outside a render pass only. */
  void PrepareZpdPassSlots();
  /** Begins a segment inside a guest render pass, or defers it to the next one. */
  bool OpenZpdPassSegment(u32& host_index);
  /** Lets the rest of a query that used its in-pass budget span render passes. */
  void LeaveZpdPassSegmentsIfExhausted();
  /** Opens the deferred segment of an active query once a guest render pass has begun. */
  void BeginZpdPassSegment();
  /** Ends the segment begun inside the render pass, before the render pass ends. */
  void EndZpdPassSegment();
  /** Copies the results of segments ended inside render passes. Outside a render pass only. */
  void FlushZpdSegmentCopies();
  struct ReadbackBuffer {
    VkBuffer buffers[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory memories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    void* mapped_data[2] = {nullptr, nullptr};
    u32 sizes[2] = {0, 0};
    u64 submission_written[2] = {0, 0};
    u32 written_size[2] = {0, 0};
    /** Device local copies of resolve output that the transfer queue copies into the slots. */
    VkBuffer snapshot_buffers[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory snapshot_memories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    u32 snapshot_sizes[2] = {0, 0};
    /**
     * Transfer submission of the copy filling a slot, readback::kTransferCopyPending before it is
     * submitted, or 0 when the graphics queue wrote the slot.
     */
    u64 transfer_submission[2] = {0, 0};
    u32 current_index = 0;
    u64 last_used_frame = 0;
  };
  /** Orders a new copy into a slot after the slot's previous copy. */
  void OrderReadbackSlotWrite(const ReadbackBuffer& readback, u32 index);
  /** Orders a new copy into a slot's snapshot after the snapshot's previous copy. */
  void OrderReadbackSnapshotWrite(const ReadbackBuffer& readback, u32 index);
  /** Makes a resolve readback slot mapped and at least size bytes large. */
  bool AcquireResolveReadbackSlot(ReadbackBuffer& readback, u32 index, u32 size);
  /** Makes a resolve readback slot's snapshot at least size bytes large. */
  bool AcquireReadbackSnapshot(ReadbackBuffer& readback, u32 index, u32 size);
  /** Unmaps a slot and destroys its buffers now or after its last write completes. */
  void RetireReadbackSlot(ReadbackBuffer& readback, u32 index);
  /** Destroys a slot's snapshot now or after its last write completes. */
  void RetireReadbackSnapshot(ReadbackBuffer& readback, u32 index);
  /** Whether gpu.vulkan.readback_transfer_queue copies resolve readback on its own queue. */
  bool IsReadbackTransferQueueUsed() const { return readback_transfer_tracker_ != nullptr; }
  /** Updates the completed readback transfer submission and reclaims what completed copies used. */
  u64 UpdateReadbackTransferCompleted();
  /** Awaits a readback transfer submission. Returns whether it completed. */
  bool AwaitReadbackTransfer(u64 submission);
  /**
   * Lets a slot be written or destroyed: drops its transfer copy that is not submitted, or awaits
   * the one running. Returns false when the await failed.
   */
  bool ReleaseReadbackSlotTransfer(ReadbackBuffer& readback, u64 key, u32 index);
  /** Forgets the transfer copies not submitted, leaving their slots without a write. */
  void DropReadbackTransferCopies();
  /** Returns an unsignaled semaphore for a graphics submission to signal to the transfer queue. */
  VkSemaphore AcquireReadbackTransferSemaphore();
  /**
   * Submits the recorded slot copies to the transfer queue, waiting for the graphics submission
   * that signals semaphore.
   */
  void SubmitReadbackTransferCopies(VkSemaphore semaphore, u64 graphics_submission);
  void ShutdownReadbackTransfer();
  /**
   * Records the downscale of the scaled resolve just done into resolve_downscale_buffer_, ready
   * for transfer reads.
   *
   * @param readback_slot The slot the downscale is copied into next, ordered after its last copy,
   *                      or null.
   * @param downscaled_length_out The bytes of the whole 1x tiles written.
   */
  bool RecordResolveDownscale(u32 written_address, u32 written_length,
                              const ReadbackBuffer* readback_slot, u32 slot_index,
                              u32& downscaled_length_out);
  /**
   * Copies a recorded downscale into shared memory, where an unscaled resolve writes.
   *
   * @return Whether the copy was recorded.
   */
  bool MirrorResolveDownscale(u32 written_address, u32 length);
  /** Makes a memexport readback slot mapped and at least size bytes large. */
  bool AcquireMemexportReadbackSlot(ReadbackBuffer& readback, u32 index, u32 size);
  void EvictOldReadbackBuffers(std::unordered_map<u64, ReadbackBuffer>& buffer_map);
  struct ResolveDownscaleConstants {
    u32 scale_x;
    u32 scale_y;
    u32 pixel_size_log2;
    u32 tile_count;
    u32 source_offset_bytes;
    u32 half_pixel_offset;
  };
  bool EnsureSwapFXAASourceImage(u32 width, u32 height);
  void DestroySwapFXAASourceImage();

  /**
   * @param window_offset_in_edram_base True when the render target cache put the window offset in
   *        the EDRAM bases, for the scissor at window offset 0.
   * @param rasterizer_discard True when the bound guest pipeline discards the primitives.
   */
  void UpdateDynamicState(const draw_state::HostViewport& viewport_info, bool primitive_polygonal,
                          xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                          u32 normalized_color_mask, bool window_offset_in_edram_base,
                          bool rasterizer_discard);
  /**
   * Updates the system constants. W0 division follows PA_CL_VTE_CNTL. Bit 8 VTX_XY_FMT true
   * means incoming XY are already multiplied by 1/W0, false means multiply. Bit 9 VTX_Z_FMT is
   * the same for Z. Bit 10 VTX_W0_FMT true means the incoming W0 is not 1/W0, so take the
   * reciprocal.
   *
   * @param shader_32bit_index_dma True when the shader fetches 32 bit indices by DMA.
   * @param compute_memexport_vertex_count The vertex count of the memexport compute fallback.
   * @param used_texture_mask The mask of the used texture fetch constants.
   * @param normalized_depth_control The depth control with the guest quirks applied.
   * @param normalized_color_mask The color write mask with the guest quirks applied.
   * @param window_offset_tiles RenderTargetCache::GetLastUpdateWindowOffsetTiles.
   */
  void UpdateSystemConstantValues(
      bool primitive_polygonal,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      bool shader_32bit_index_dma, u32 compute_memexport_vertex_count,
      const draw_state::HostViewport& viewport_info, u32 used_texture_mask,
      xenos::reg::RB_DEPTHCONTROL normalized_depth_control, u32 normalized_color_mask,
      i32 window_offset_tiles);
  bool UpdateBindings(const VulkanShader* vertex_shader, const VulkanShader* pixel_shader);
  /**
   * Allocates a descriptor set and fills one or two VkWriteDescriptorSet entries for images and
   * samplers.
   *
   * @param descriptor_set_writes_out Receives the writes.
   * @return The number of writes, or 0 on allocation failure or when no bindings were requested.
   */
  u32 WriteTransientTextureBindings(bool is_vertex, u32 texture_count, u32 sampler_count,
                                    VkDescriptorSetLayout descriptor_set_layout,
                                    const VkDescriptorImageInfo* texture_image_info,
                                    const VkDescriptorImageInfo* sampler_image_info,
                                    VkWriteDescriptorSet* descriptor_set_writes_out);

  bool device_lost_ = false;

  bool cache_clear_requested_ = false;

  VkPipelineStageFlags guest_shader_pipeline_stages_ = 0;
  VkShaderStageFlags guest_shader_vertex_stages_ = 0;

  std::vector<VkFence> fences_free_;
  std::vector<VkSemaphore> semaphores_free_;

  bool submission_open_ = false;
  u64 submission_completed_ = 0;
  /** Kept so the next attempt waits correctly when vkQueueSubmit fails after a bind succeeded. */
  std::vector<VkSemaphore> current_submission_wait_semaphores_;
  std::vector<VkPipelineStageFlags> current_submission_wait_stage_masks_;
  std::vector<VkFence> submissions_in_flight_fences_;
  std::deque<std::pair<u64, VkSemaphore>> submissions_in_flight_semaphores_;

  static constexpr u32 kMaxFramesInFlight = 3;
  bool frame_open_ = false;
  bool frame_used_async_placeholder_pipeline_ = false;
  /** Set while a draw is issued again to translate its shaders instead of deferring them. */
  bool draw_translation_deferral_blocked_ = false;
  u64 frame_current_ = 1;

  /**
   * Command buffer labels for frame capture tools, with gpu.vulkan.debug_markers or under
   * RenderDoc, when the instance has VK_EXT_debug_utils.
   */
  bool debug_markers_enabled_ = false;
  void PushDebugMarker(std::string_view label);
  void PopDebugMarker();
  void InsertDebugMarker(std::string_view label);

  /** The last submissions, logged when the device is lost, kept with gpu.vulkan.device_fault. */
  SubmissionHistory submission_history_;
  bool submission_history_enabled_ = false;
  void LogSubmissionHistory();
  u64 frame_completed_ = 0;
  u64 closed_frame_submissions_[kMaxFramesInFlight] = {};

  /** Pairs of last used submission and resource, sorted by submission. */
  std::deque<std::pair<u64, VkDeviceMemory>> destroy_memory_;
  std::deque<std::pair<u64, VkBuffer>> destroy_buffers_;
  std::deque<std::pair<u64, VkImageView>> destroy_image_views_;
  std::deque<std::pair<u64, VkImage>> destroy_images_;
  std::deque<std::pair<u64, VkFramebuffer>> destroy_framebuffers_;

  std::vector<CommandBuffer> command_buffers_writable_;
  std::deque<std::pair<u64, CommandBuffer>> command_buffers_submitted_;
  DeferredCommandBuffer deferred_command_buffer_;

  std::vector<VkSparseMemoryBind> sparse_memory_binds_;
  std::vector<SparseBufferBind> sparse_buffer_binds_;
  /** Filled from SparseBufferBind on submission because pBinds must point into a stable vector. */
  std::vector<VkSparseBufferMemoryBindInfo> sparse_buffer_bind_infos_temp_;
  VkPipelineStageFlags sparse_bind_wait_stage_mask_ = 0;

  std::vector<VkDescriptorSetLayoutBinding> descriptor_set_layout_bindings_;
  std::vector<VkDescriptorImageInfo> descriptor_write_image_info_;

  std::unique_ptr<gpu::vulkan::VulkanUploadBufferPool> uniform_buffer_pool_;

  VkDescriptorSetLayout descriptor_set_layout_empty_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_set_layout_constants_ = VK_NULL_HANDLE;
  std::array<VkDescriptorSetLayout, static_cast<size_t>(SingleTransientDescriptorLayout::kCount)>
      descriptor_set_layouts_single_transient_{};
  VkDescriptorSetLayout descriptor_set_layout_shared_memory_and_edram_ = VK_NULL_HANDLE;

  /** Guards the texture descriptor set layouts and the pipeline layouts. */
  std::mutex pipeline_layouts_mutex_;
  /** Referenced by pipeline_layouts_. */
  std::unordered_map<TextureDescriptorSetLayoutKey, VkDescriptorSetLayout,
                     TextureDescriptorSetLayoutKey::Hasher>
      descriptor_set_layouts_textures_;
  /** Referenced by VulkanPipelineCache. */
  std::unordered_map<PipelineLayoutKey, PipelineLayout, PipelineLayoutKey::Hasher>
      pipeline_layouts_;

  static constexpr u32 kLinkedTypeDescriptorPoolSetCount = 32768;
  static const VkDescriptorPoolSize kDescriptorPoolSizeUniformBufferDynamic;
  static const VkDescriptorPoolSize kDescriptorPoolSizeStorageBuffer;
  static const VkDescriptorPoolSize kDescriptorPoolSizeTextures[2];
  static const VkDescriptorPoolSize kDescriptorPoolSizeStorageBufferAndImage[2];
  gpu::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_uniform_buffer_;
  gpu::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_storage_buffer_;
  gpu::vulkan::LinkedTypeDescriptorSetAllocator
      transient_descriptor_allocator_storage_buffer_and_image_;
  std::deque<UsedSingleTransientDescriptor> single_transient_descriptors_used_;
  std::array<std::vector<VkDescriptorSet>,
             static_cast<size_t>(SingleTransientDescriptorLayout::kCount)>
      single_transient_descriptors_free_;
  /** Pairs of usage frame and set. */
  std::deque<std::pair<u64, VkDescriptorSet>> constants_transient_descriptors_used_;
  std::vector<VkDescriptorSet> constants_transient_descriptors_free_;

  gpu::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_textures_;
  std::deque<UsedTextureTransientDescriptorSet> texture_transient_descriptor_sets_used_;
  std::unordered_map<TextureDescriptorSetLayoutKey, std::vector<VkDescriptorSet>,
                     TextureDescriptorSetLayoutKey::Hasher>
      texture_transient_descriptor_sets_free_;

  std::unique_ptr<VulkanSharedMemory> shared_memory_;

  std::unique_ptr<VulkanPrimitiveProcessor> primitive_processor_;
  // GPU writes to imported guest memory that the primitive processor is told of on completion.
  zero_copy::PendingGuestWrites zero_copy_pending_writes_;

  std::unique_ptr<VulkanRenderTargetCache> render_target_cache_;

  std::unique_ptr<VulkanPipelineCache> pipeline_cache_;

  std::unique_ptr<VulkanTextureCache> texture_cache_;

  VkDescriptorPool shared_memory_and_edram_descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet shared_memory_and_edram_descriptor_set_;

  /**
   * Bytes 0x0 to 0x3FF hold the 256 entry gamma ramp table as B10G10R10X2 data read as R10G10B10X2
   * with swizzle. Bytes 0x400 to 0x9FF hold the 128 entry PWL R16G16 ramp (R base, G delta, low 6
   * bits of each zero, 3 elements per entry). kMaxFramesInFlight pairs of ramps when host visible
   * and uploaded directly, otherwise 1.
   */
  VkDeviceMemory gamma_ramp_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer gamma_ramp_buffer_ = VK_NULL_HANDLE;
  /** kMaxFramesInFlight pairs, only when the gamma ramp buffer is not host visible. */
  VkDeviceMemory gamma_ramp_upload_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer gamma_ramp_upload_buffer_ = VK_NULL_HANDLE;
  VkDeviceSize gamma_ramp_upload_memory_size_;
  u32 gamma_ramp_upload_memory_type_;
  /** Maps gamma_ramp_buffer_memory_ when host visible, else gamma_ramp_upload_buffer_memory_. */
  void* gamma_ramp_upload_mapping_;
  std::array<VkBufferView, size_t{2} * kMaxFramesInFlight> gamma_ramp_buffer_views_{};
  /** UINT32_MAX when outdated. */
  u32 gamma_ramp_256_entry_table_current_frame_ = UINT32_MAX;
  u32 gamma_ramp_pwl_current_frame_ = UINT32_MAX;

  VkDescriptorSetLayout swap_descriptor_set_layout_sampled_image_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_combined_image_sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_storage_image_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_uniform_texel_buffer_ = VK_NULL_HANDLE;

  VkDescriptorPool swap_descriptor_pool_ = VK_NULL_HANDLE;
  /**
   * Interleaved 256 entry table and PWL texel buffer descriptors, kMaxFramesInFlight pairs when
   * the ramps are host visible and uploaded directly, otherwise 1.
   */
  std::array<VkDescriptorSet, size_t{2} * kMaxFramesInFlight> swap_descriptors_gamma_ramp_;
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_source_;
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_fxaa_source_;
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_destination_storage_;
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_fxaa_destination_storage_;

  VkSampler swap_sampler_linear_clamp_ = VK_NULL_HANDLE;

  VkPipelineLayout swap_apply_gamma_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout swap_apply_gamma_compute_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout swap_fxaa_pipeline_layout_ = VK_NULL_HANDLE;
  /** No stage dependencies at either end, synchronize with explicit barriers. */
  VkRenderPass swap_apply_gamma_render_pass_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_fxaa_luma_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_fxaa_luma_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_fxaa_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_fxaa_extreme_pipeline_ = VK_NULL_HANDLE;
  VkPipelineLayout resolve_downscale_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipeline resolve_downscale_pipeline_ = VK_NULL_HANDLE;
  VkBuffer resolve_downscale_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory resolve_downscale_buffer_memory_ = VK_NULL_HANDLE;
  u32 resolve_downscale_buffer_size_ = 0;

  /** Forwards read watch accesses to resolve_read_watch_. */
  class ResolveReadListener final : public IPhysicalReadListener {
   public:
    void OnPhysicalRead(PhysicalRange range, PhysicalReadAccess access) override {
      watch->OnAccess(range, access);
    }
    ResolveReadWatch* watch = nullptr;
  };
  /** Output of on_access resolves, created by the first one. */
  std::unique_ptr<ResolveReadWatch> resolve_read_watch_;
  ResolveReadListener resolve_read_listener_;
  ScopeGuard resolve_read_listener_guard_;
  /** Used by CopyResolveOutputToGuest only. */
  VkCommandPool resolve_fault_command_pool_ = VK_NULL_HANDLE;
  VkCommandBuffer resolve_fault_command_buffer_ = VK_NULL_HANDLE;
  VkFence resolve_fault_fence_ = VK_NULL_HANDLE;
  VkBuffer resolve_fault_readback_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory resolve_fault_readback_memory_ = VK_NULL_HANDLE;
  void* resolve_fault_readback_mapping_ = nullptr;
  u32 resolve_fault_readback_size_ = 0;
  std::vector<VkBufferCopy> resolve_fault_copy_regions_;

  VkImage swap_fxaa_source_image_ = VK_NULL_HANDLE;
  VkDeviceMemory swap_fxaa_source_image_memory_ = VK_NULL_HANDLE;
  VkImageView swap_fxaa_source_image_view_ = VK_NULL_HANDLE;
  u32 swap_fxaa_source_image_width_ = 0;
  u32 swap_fxaa_source_image_height_ = 0;
  u64 swap_fxaa_source_image_submission_ = 0;
  VkPipelineStageFlags swap_fxaa_source_stage_mask_ = 0;
  VkAccessFlags swap_fxaa_source_access_mask_ = 0;
  VkImageLayout swap_fxaa_source_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;

  std::array<SwapFramebuffer, gpu::vulkan::VulkanPresenter::kMaxActiveGuestOutputImageVersions>
      swap_framebuffers_;

  std::vector<VkBufferMemoryBarrier> pending_barriers_buffer_memory_barriers_;
  std::vector<VkImageMemoryBarrier> pending_barriers_image_memory_barriers_;
  struct PendingBarrier {
    VkPipelineStageFlags src_stage_mask = 0;
    VkPipelineStageFlags dst_stage_mask = 0;
    size_t buffer_memory_barriers_offset = 0;
    size_t image_memory_barriers_offset = 0;
  };
  std::vector<PendingBarrier> pending_barriers_;
  PendingBarrier current_pending_barrier_;

  static constexpr VkDeviceSize kScratchBufferSizeIncrement = VkDeviceSize{16} * 1024 * 1024;
  VkDeviceMemory scratch_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer scratch_buffer_ = VK_NULL_HANDLE;
  VkDeviceSize scratch_buffer_size_ = 0;
  VkPipelineStageFlags scratch_buffer_last_stage_mask_ = 0;
  VkAccessFlags scratch_buffer_last_access_mask_ = 0;
  u64 scratch_buffer_last_usage_submission_ = 0;
  bool scratch_buffer_used_ = false;

  // A query per visibility ID, and a 32-bit predicate per ID for conditional rendering.
  VkQueryPool viz_query_pool_ = VK_NULL_HANDLE;
  VkBuffer viz_predicate_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory viz_predicate_memory_ = VK_NULL_HANDLE;

  VkQueryPool occlusion_query_pool_ = VK_NULL_HANDLE;
  VkBuffer occlusion_query_readback_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory occlusion_query_readback_memory_ = VK_NULL_HANDLE;
  u32 occlusion_query_readback_memory_type_ = UINT32_MAX;
  VkDeviceSize occlusion_query_readback_memory_size_ = 0;
  u8* occlusion_query_readback_mapping_ = nullptr;
  bool occlusion_query_resources_available_ = false;
  // With gpu.xenos.zpd_interlock_counter on the interlock path, the zpd_interlock_counter slots.
  VkBuffer zpd_counter_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory zpd_counter_memory_ = VK_NULL_HANDLE;
  // The slot the draws add to now, zpd_interlock_counter::kNoSlot for none.
  u32 zpd_counter_slot_ = UINT32_MAX;
  struct ActiveOcclusionQuery {
    u32 sample_count_address = 0;
    u32 host_index = UINT32_MAX;
    bool valid = false;
  } active_occlusion_query_;
  ZpdQueryLifecycle zpd_lifecycle_;
  ZpdQuerySlots zpd_query_slots_;
  ZpdReportRetires zpd_report_retires_;
  ZpdResetSlotPool zpd_reset_slots_;
  ZpdSegmentCopies zpd_segment_copies_;
  // The active lifecycle query keeps its segments inside guest render passes.
  bool zpd_in_pass_query_ = false;
  // The open segment began inside the current render pass and must end in it.
  bool zpd_segment_in_pass_ = false;
  // The current render pass draws guest geometry, not an EDRAM transfer.
  bool in_guest_render_pass_ = false;
  // A segment opens as a guest render pass begins, so the pass must not end.
  bool zpd_pass_beginning_ = false;
  std::unordered_map<u64, ReadbackBuffer> readback_buffers_;
  std::unordered_map<u64, ReadbackBuffer> memexport_readback_buffers_;
  /** Submissions of resolve readback copies with gpu.vulkan.readback_transfer_queue, or null. */
  std::unique_ptr<gpu::vulkan::VulkanSubmissionTracker> readback_transfer_tracker_;
  /** Slot copies the transfer queue runs after the open graphics submission. */
  readback::TransferCopyQueue readback_transfer_copies_;
  std::vector<CommandBuffer> readback_transfer_command_buffers_writable_;
  /** Pairs of transfer submission and what it uses, sorted by submission. */
  std::deque<std::pair<u64, CommandBuffer>> readback_transfer_command_buffers_submitted_;
  std::vector<VkSemaphore> readback_transfer_semaphores_free_;
  std::deque<std::pair<u64, VkSemaphore>> readback_transfer_semaphores_submitted_;
  /** Memexport readback slots copied at draws and written at the next guest sync point. */
  readback::DeferredReadbackQueue memexport_deferred_;
  /** Changed bytes slots of draws not yet written to guest memory, in draw order. */
  readback::ChangedBytesQueue memexport_changed_bytes_pending_;

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  /** perf.gpu_timing state, a begin and an end timestamp per ring slot. */
  bool gpu_timing_ = false;
  VkQueryPool gpu_timestamp_pool_ = VK_NULL_HANDLE;
  GPUTimestampRing gpu_timestamp_ring_;
  GPUTimeCounters gpu_time_counters_;
#endif

  /** Binding any pipeline with static state invalidates the dynamic state, even unused values. */
  VkViewport dynamic_viewport_;
  VkRect2D dynamic_scissor_;
  f32 dynamic_depth_bias_constant_factor_;
  f32 dynamic_depth_bias_slope_factor_;
  /** Whether the last depth bias used vkCmdSetDepthBias2EXT with force UNORM. */
  bool dynamic_depth_bias_force_unorm_ = false;
  f32 dynamic_blend_constants_[4];
  /**
   * Front and back stencil values start equal, for portability subset hosts.
   */
  u32 dynamic_stencil_compare_mask_front_ = UINT8_MAX;
  u32 dynamic_stencil_compare_mask_back_ = UINT8_MAX;
  u32 dynamic_stencil_write_mask_front_ = UINT8_MAX;
  u32 dynamic_stencil_write_mask_back_ = UINT8_MAX;
  u32 dynamic_stencil_reference_front_ = 0;
  u32 dynamic_stencil_reference_back_ = 0;
  bool dynamic_viewport_update_needed_;
  bool dynamic_scissor_update_needed_;
  bool dynamic_depth_bias_update_needed_;
  bool dynamic_blend_constants_update_needed_;
  bool dynamic_stencil_compare_mask_front_update_needed_;
  bool dynamic_stencil_compare_mask_back_update_needed_;
  bool dynamic_stencil_write_mask_front_update_needed_;
  bool dynamic_stencil_write_mask_back_update_needed_;
  bool dynamic_stencil_reference_front_update_needed_;
  bool dynamic_stencil_reference_back_update_needed_;

  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>> current_samplers_vertex_;
  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>> current_samplers_pixel_;
  /** Submission in which each stage's samplers were last obtained, 0 = vertex, 1 = pixel. */
  u64 current_samplers_submission_[2] = {};

  /** VK_NULL_HANDLE with dynamic rendering, where in_render_pass_ is still true. */
  VkRenderPass current_render_pass_;
  const VulkanRenderTargetCache::Framebuffer* current_framebuffer_;

  /**
   * The destination view of the open ownership transfer pass with dynamic rendering, VK_NULL_HANDLE
   * for a draw pass. A transfer pass and a draw pass into one framebuffer share
   * current_framebuffer_.
   */
  VkImageView current_transfer_dest_view_ = VK_NULL_HANDLE;
  bool in_render_pass_ = false;

  /**
   * Exactly one of the title and external graphics pipelines is bound, the other is null. A title
   * pipeline bound late is current_guest_graphics_pipeline_late_ instead, with both null.
   */
  VkPipeline current_guest_graphics_pipeline_;
  /** Pipeline cache handle of the late bound title pipeline. */
  void* current_guest_graphics_pipeline_late_ = nullptr;
  VkPipeline current_external_graphics_pipeline_;
  VkPipeline current_external_compute_pipeline_;

  const PipelineLayout* current_guest_graphics_pipeline_layout_;
  /** Page and size of each constant buffer, the offsets are in constant_bindings_. */
  VkDescriptorBufferInfo
      current_constant_buffer_infos_[SPIRVShaderTranslator::kConstantBufferCount];
  /** Mask of constant buffers with up to date data that current_constant_buffer_infos_ cover. */
  u32 current_constant_buffers_up_to_date_;
  /** Dynamic offsets of the constant buffers and the buffers and sizes the set was written with. */
  DynamicConstantBindings<VkBuffer, SPIRVShaderTranslator::kConstantBufferCount> constant_bindings_;
  VkDescriptorSet current_graphics_descriptor_sets_[SPIRVShaderTranslator::kDescriptorSetCount];
  /** Mask of sets in current_graphics_descriptor_sets_ that point to up to date data. */
  u32 current_graphics_descriptor_set_values_up_to_date_ = 0;
  /**
   * Mask of sets bound to the command buffer. A pipeline layout change keeps only the low bits of
   * unchanged set layouts. May differ from current_graphics_descriptor_set_values_up_to_date_ and
   * may hold bits for nonexistent set layouts, which readers ignore.
   */
  u32 current_graphics_descriptor_sets_bound_up_to_date_;
  static_assert(SPIRVShaderTranslator::kDescriptorSetCount <=
                    sizeof(current_graphics_descriptor_set_values_up_to_date_) * CHAR_BIT,
                "Bit fields storing descriptor set validity must be large enough");
  static_assert(SPIRVShaderTranslator::kDescriptorSetCount <=
                    sizeof(current_graphics_descriptor_sets_bound_up_to_date_) * CHAR_BIT,
                "Bit fields storing descriptor set validity must be large enough");
  /** Infos of the texture sets written in this submission, 0 = vertex, 1 = pixel. */
  KeptTextureDescriptors<VkDescriptorImageInfo> kept_texture_descriptors_[2];

  u64 current_float_constant_map_vertex_[4];
  u64 current_float_constant_map_pixel_[4];

  SPIRVShaderTranslator::SystemConstants system_constants_;

  draw_state::HostViewportCache host_viewport_cache_;

  std::vector<draw_state::MemExportRange> memexport_ranges_;
  /** The vertex fetch and memexport ranges of a draw, requested in one call. */
  std::vector<std::pair<u32, u32>> draw_request_ranges_;
};

}  // namespace rex::gpu::vulkan
