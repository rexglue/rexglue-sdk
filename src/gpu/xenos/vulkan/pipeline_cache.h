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

#ifndef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#endif
#include <xxhash.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/late_bound_pipeline.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/shader/translation_claims.h"
#include "gpu/xenos/pipeline_creation_queue.h"
#include <rex/hash.h>
#include <rex/platform.h>
#include "gpu/xenos/host/shader_storage.h"
#include "gpu/xenos/pipeline_creation_failure.h"
#include "gpu/xenos/pipeline_storage_warmup.h"
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include "gpu/xenos/primitive_processor.h"
#include <rex/xenos/register.h>
#include "gpu/xenos/vulkan/blend_factor_map.h"
#include "gpu/xenos/vulkan/render_target_cache.h"
#include "gpu/xenos/vulkan/shader.h"
#include <rex/xenos/packet.h>
#include <rex/xenos/state.h>
#include <rex/utility.h>
#include "gpu/xenos/host/vulkan/api.h"

namespace rex::gpu::vulkan {

class VulkanCommandProcessor;

class VulkanPipelineCache {
 public:
  static constexpr size_t kLayoutUIDEmpty = 0;

  class IPipelineLayoutProvider : public NonCopyable {
   public:
    virtual ~IPipelineLayoutProvider() = default;

    virtual VkPipelineLayout GetPipelineLayout() const = 0;

   protected:
    IPipelineLayoutProvider() = default;
  };

  VulkanPipelineCache(VulkanCommandProcessor& command_processor,
                      const xenos::RegisterFile& register_file,
                      VulkanRenderTargetCache& render_target_cache,
                      VkShaderStageFlags guest_shader_vertex_stages);
  ~VulkanPipelineCache();

  bool Initialize();
  void Shutdown();
  void InitializeShaderStorage(const std::filesystem::path& cache_root, u32 title_id,
                               bool blocking);
  void ShutdownShaderStorage();
  void EndSubmission();

  VulkanShader* LoadShader(xenos::ShaderType shader_type, const u32* host_address, u32 dword_count);
  // Analyze shader microcode on the translator thread.
  void AnalyzeShaderUCode(Shader& shader);
  /** Whether translated shaders store eA writes without a stream constant addend. */
  bool AreUnknownMemExportStreamsWritten() const { return unknown_memexport_streams_written_; }
  /** Whether translated shaders may take the guest pixel's position when they round it. */
  bool IsResolutionScaleParamGenGuestPixel() const {
    return resolution_scale_param_gen_guest_pixel_;
  }

  /** Host features the guard band clipping of draws may use, for the viewport and the shaders. */
  draw_state::DrawClippingHost GetDrawClippingHost() const;

  /**
   * Returns the interpolators of interpolator_mask the draw flat shades from their Flat copies with
   * gpu.vulkan.flat_interpolation, 0 for none. Draws with any pass true to the shader
   * modifications.
   */
  u32 GetCurrentFlatInterpolators(
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      u32 interpolator_mask) const;
  /** Whether translated shaders of the type fetch 3D textures of 2D fetches as 3D. */
  bool IsFetch2DAs3DPossible(bool is_pixel_shader) const {
    return shader_translator_->IsFetch2DAs3DPossible(is_pixel_shader);
  }

  // The shader must have microcode analyzed.
  SPIRVShaderTranslator::Modification GetCurrentVertexShaderModification(
      const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
      u32 interpolator_mask, bool ps_param_gen_used, bool flat_interpolator_copies) const;
  SPIRVShaderTranslator::Modification GetCurrentPixelShaderModification(
      const Shader& shader, u32 interpolator_mask, u32 param_gen_pos,
      xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool interpolators_flat) const;

  /**
   * With translation_deferred_out, shaders not yet translated may be left to the pipeline creation
   * threads (gpu.vulkan.async_shader_translation). A deferred draw must be skipped, and passes
   * true to ConfigurePipeline.
   */
  bool TranslateShaders(VulkanShader::VulkanTranslation* vertex_shader,
                        VulkanShader::VulkanTranslation* pixel_shader,
                        bool* translation_deferred_out = nullptr);
  /** rasterizer_discard_out: the pipeline discards the primitives before rasterization. */
  bool ConfigurePipeline(VulkanShader::VulkanTranslation* vertex_shader,
                         VulkanShader::VulkanTranslation* pixel_shader,
                         const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
                         xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                         u32 normalized_color_mask,
                         VulkanRenderTargetCache::RenderPassKey render_pass_key,
                         VkPipeline& pipeline_out,
                         const IPipelineLayoutProvider*& pipeline_layout_out,
                         void** pipeline_handle_out = nullptr, bool translation_deferred = false,
                         bool skip_allowed = true, bool* rasterizer_discard_out = nullptr);
  /** Waits until the creation and warm-up threads have created every queued pipeline. */
  void AwaitPipelineCreation();
  /** Pending pipelines a draw that could not be skipped created or waited for. */
  u64 GetDrawPipelineAwaitCount() const { return draw_pipeline_awaits_; }
  /** Whether the background storage warm-up still has stored pipelines to create. */
  bool IsStorageWarmUpRunning() const { return storage_warmup_.IsRunning(); }
  /** late_bound_out: the pipeline is still being created, and the draw binds it late. */
  void GetPipelineAndLayoutByHandle(void* handle, VkPipeline& pipeline_out,
                                    const IPipelineLayoutProvider*& pipeline_layout_out,
                                    bool* is_placeholder_out = nullptr,
                                    bool* late_bound_out = nullptr) const;
  /** What a late bound pipeline holds once created, for DeferredCommandBuffer. */
  static const std::atomic<VkPipeline>* GetLateBoundPipelineByHandle(void* handle) {
    return &reinterpret_cast<const Pipeline*>(handle)->pipeline;
  }

 private:
  REX_PACKED_STRUCT(ShaderStoredHeader, {
    u64 ucode_data_hash;

    u32 ucode_dword_count : 31;
    xenos::ShaderType type : 1;

    static constexpr u32 kVersion = 0x20261017;
  });

  // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
  enum class PipelineGeometryShader : u32 {
    kNone,
    kPointList,
    kRectangleList,
    kQuadList,
  };

  // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
  enum class PipelinePrimitiveTopology : u32 {
    kPointList,
    kLineList,
    kLineStrip,
    kTriangleList,
    kTriangleStrip,
    kTriangleFan,
    kLineListWithAdjacency,
    kPatchList,
  };

  // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
  enum class PipelinePolygonMode : u32 {
    kFill,
    kLine,
    kPoint,
  };

  // Update PipelineDescription::kVersion if anything is changed!
  REX_PACKED_STRUCT(PipelineRenderTarget, {
    PipelineBlendFactor src_color_blend_factor : 4;
    PipelineBlendFactor dst_color_blend_factor : 4;
    xenos::BlendOp color_blend_op : 3;
    PipelineBlendFactor src_alpha_blend_factor : 4;
    PipelineBlendFactor dst_alpha_blend_factor : 4;
    xenos::BlendOp alpha_blend_op : 3;
    u32 color_write_mask : 4;
    u32 padding : 6;
  });
  static_assert(std::is_trivially_copyable_v<PipelineRenderTarget> &&
                std::has_unique_object_representations_v<PipelineRenderTarget>);

  REX_PACKED_STRUCT(PipelineDescription, {
    u64 vertex_shader_hash;
    u64 vertex_shader_modification;
    /** Zero when there is no pixel shader. */
    u64 pixel_shader_hash;
    u64 pixel_shader_modification;
    VulkanRenderTargetCache::RenderPassKey render_pass_key;

    PipelineGeometryShader geometry_shader : 2;
    PipelinePrimitiveTopology primitive_topology : 3;
    u32 primitive_restart : 1;
    xenos::TessellationMode tessellation_mode : 2;
    u32 depth_clamp_enable : 1;
    PipelinePolygonMode polygon_mode : 2;
    u32 cull_front : 1;
    u32 cull_back : 1;
    u32 front_face_clockwise : 1;
    u32 rasterizer_discard : 1;
    u32 depth_write_enable : 1;
    xenos::CompareFunction depth_compare_op : 3;
    u32 stencil_test_enable : 1;
    xenos::StencilOp stencil_front_fail_op : 3;
    xenos::StencilOp stencil_front_pass_op : 3;
    xenos::StencilOp stencil_front_depth_fail_op : 3;
    xenos::CompareFunction stencil_front_compare_op : 3;
    xenos::StencilOp stencil_back_fail_op : 3;

    xenos::StencilOp stencil_back_pass_op : 3;
    xenos::StencilOp stencil_back_depth_fail_op : 3;
    xenos::CompareFunction stencil_back_compare_op : 3;
    u32 sample_rate_shading : 1;
    /** Converts the depth to float24 in the depth-only fragment shader without a pixel shader. */
    u32 depth_float24_convert : 1;
    /** Flat interpolators take the last vertex of each primitive, from VK_EXT_provoking_vertex. */
    u32 provoking_vertex_last : 1;
    /** Every sample at the pixel center, for a clear PA_SU_SC_MODE_CNTL::msaa_enable. */
    u32 center_sample_locations : 1;
    u32 padding : 16;

    /** Filled only for the attachments present in the render pass object. */
    PipelineRenderTarget render_targets[xenos::kMaxColorRenderTargets];

    static constexpr u32 kVersion = 0x20261214;
    PipelineDescription() {
      Reset();
    }
    bool operator==(const PipelineDescription& description) const {
      return std::memcmp(this, &description, sizeof(*this)) == 0;
    }
    void Reset() {
      std::memset(this, 0, sizeof(*this));
    }
    u64 GetHash() const {
      return XXH3_64bits(this, sizeof(*this));
    }
    struct Hasher {
      size_t operator()(const PipelineDescription& description) const {
        return static_cast<size_t>(description.GetHash());
      }
    };
  });
  static_assert(std::is_trivially_copyable_v<PipelineDescription> &&
                std::has_unique_object_representations_v<PipelineDescription>);
  REX_PACKED_STRUCT(PipelineStoredDescription, {
    u64 description_hash;
    PipelineDescription description;
  });
  static_assert(std::is_trivially_copyable_v<PipelineStoredDescription> &&
                std::has_unique_object_representations_v<PipelineStoredDescription>);

  struct Pipeline {
    std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
    /** Owned by VulkanCommandProcessor, which must keep it alive while the cache is active. */
    std::atomic<const IPipelineLayoutProvider*> pipeline_layout{nullptr};
    std::atomic<bool> is_placeholder{false};
    /** Set by the one thread that creates a queued pipeline, cleared when it is queued. */
    std::atomic<bool> creation_taken{false};
    /** Set when creation failed, so draws stop retrying it. */
    PipelineCreationFailure failure;
    /** The submission that binds it late, which waits for it. Draw thread only. */
    u64 late_bound_submission = 0;
    Pipeline() = default;
    Pipeline(const IPipelineLayoutProvider* pipeline_layout_provider)
        : pipeline_layout(pipeline_layout_provider) {}
    Pipeline(const Pipeline& other)
        : pipeline(other.pipeline.load(std::memory_order_acquire)),
          pipeline_layout(other.pipeline_layout.load(std::memory_order_acquire)),
          is_placeholder(other.is_placeholder.load(std::memory_order_acquire)),
          creation_taken(other.creation_taken.load(std::memory_order_acquire)),
          failure(other.failure),
          late_bound_submission(other.late_bound_submission) {}
    Pipeline& operator=(const Pipeline& other) {
      if (this == &other) {
        return *this;
      }
      pipeline.store(other.pipeline.load(std::memory_order_acquire), std::memory_order_release);
      pipeline_layout.store(other.pipeline_layout.load(std::memory_order_acquire),
                            std::memory_order_release);
      is_placeholder.store(other.is_placeholder.load(std::memory_order_acquire),
                           std::memory_order_release);
      creation_taken.store(other.creation_taken.load(std::memory_order_acquire),
                           std::memory_order_release);
      failure = other.failure;
      late_bound_submission = other.late_bound_submission;
      return *this;
    }
  };

  /** Creation request passed from the command processor thread to the creation threads. */
  struct PipelineCreationArguments {
    u8 priority = 0;
    std::pair<const PipelineDescription, Pipeline>* pipeline = nullptr;
    const IPipelineLayoutProvider* pipeline_layout = nullptr;
    VulkanShader::VulkanTranslation* vertex_shader = nullptr;
    VulkanShader::VulkanTranslation* pixel_shader = nullptr;
    /** The creation thread translates the shaders and picks the pipeline layout. */
    bool translate_shaders = false;
    VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
    VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
    u32 tessellation_patch_control_points = 0;
    VkShaderModule geometry_shader = VK_NULL_HANDLE;
    /** VK_NULL_HANDLE when dynamic rendering is used. */
    VkRenderPass render_pass = VK_NULL_HANDLE;
    /** A stored pipeline the warm-up counts until the thread that popped it is done. */
    bool counted_by_storage_warmup = false;
  };
  struct PipelineCreationArgumentsPriorityComparator {
    bool operator()(const PipelineCreationArguments& a, const PipelineCreationArguments& b) const {
      return a.priority < b.priority;
    }
  };

  union TessellationControlShaderKey {
    u32 key;
    struct {
      Shader::HostVertexShaderType host_vertex_shader_type : Shader::kHostVertexShaderTypeBitCount;
      xenos::TessellationMode tessellation_mode : 2;
    };

    TessellationControlShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<TessellationControlShaderKey>;
    bool operator==(const TessellationControlShaderKey& other_key) const {
      return key == other_key.key;
    }
  };

  union GeometryShaderKey {
    u32 key;
    struct {
      PipelineGeometryShader type : 2;
      u32 interpolator_count : 5;
      u32 user_clip_plane_count : 3;
      u32 user_clip_plane_cull : 1;
      u32 has_vertex_kill_and : 1;
      u32 has_point_size : 1;
      u32 has_point_coordinates : 1;
      /** PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives. */
      u32 point_ps_ucp_mode : 2;
      /** The culling distances are input after the clip distances in gl_ClipDistance. */
      u32 cull_distances_as_clip : 1;
      /** Raw position clip and cull distances, see SPIRVShaderTranslator::Modification. */
      u32 z_clip_distances : 1;
      u32 guard_band_clip_distances : 1;
      u32 discard_band_cull_distances : 1;
    };

    GeometryShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<GeometryShaderKey>;
    bool operator==(const GeometryShaderKey& other_key) const { return key == other_key.key; }
    bool operator!=(const GeometryShaderKey& other_key) const { return !(*this == other_key); }
  };

  VulkanShader* LoadShader(xenos::ShaderType shader_type, const u32* host_address, u32 dword_count,
                           u64 data_hash);

  /** Creates a translator for this device and render target path. */
  std::unique_ptr<SPIRVShaderTranslator> CreateShaderTranslator() const;

  // Can be called from multiple threads.
  bool TranslateAnalyzedShader(SPIRVShaderTranslator& translator,
                               VulkanShader::VulkanTranslation& translation);

  void WritePipelineRenderTargetDescription(xenos::reg::RB_BLENDCONTROL blend_control,
                                            u32 write_mask,
                                            PipelineRenderTarget& render_target_out) const;
  bool GetCurrentStateDescription(
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      xenos::reg::RB_DEPTHCONTROL normalized_depth_control, u32 normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key,
      PipelineDescription& description_out) const;

  bool IsPipelineSupported(const PipelineDescription& description) const;

  /** Whether a built-in geometry shader expands the primitives, as GetCurrentStateDescription. */
  static bool IsGeometryShaderUsed(
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result);
  static bool GetGeometryShaderKey(PipelineGeometryShader geometry_shader_type,
                                   SPIRVShaderTranslator::Modification vertex_shader_modification,
                                   SPIRVShaderTranslator::Modification pixel_shader_modification,
                                   GeometryShaderKey& key_out);
  VkShaderModule GetTessellationVertexShader(bool adaptive);
  VkShaderModule GetTessellationControlShader(Shader::HostVertexShaderType host_vertex_shader_type,
                                              xenos::TessellationMode tessellation_mode);
  VkShaderModule GetGeometryShader(GeometryShaderKey key);
  /** With translation_deferred, untranslated shaders are left to a creation thread. */
  bool TryGetPipelineCreationArgumentsForDescription(
      const PipelineDescription& description,
      std::pair<const PipelineDescription, Pipeline>* pipeline,
      PipelineCreationArguments& creation_arguments, bool translation_deferred = false);
  /** The shaders must be translated and valid. */
  const IPipelineLayoutProvider* GetPipelineLayoutForShaders(
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader);
  /** Marks the pipeline pending and queues it for a creation thread. */
  void QueuePipelineCreation(const PipelineCreationArguments& creation_arguments);
  /** Translates under a claim on the shader. Returns whether the translation is valid. */
  bool TranslateClaimed(SPIRVShaderTranslator& translator,
                        VulkanShader::VulkanTranslation& translation);
  /** Translates deferred shaders and picks the pipeline layout on a creation thread. */
  bool PrepareDeferredCreation(PipelineCreationArguments& creation_arguments,
                               SPIRVShaderTranslator& translator);

  /**
   * Creates the pipeline. Callable from creation threads once the shaders are translated and the
   * pipeline layout and render pass object (unless dynamic rendering is used) are available.
   *
   * @return True on success.
   */
  bool CreatePipeline(const PipelineCreationArguments& creation_arguments);
  /**
   * Creates a queued pipeline unless a draw took it, translating its shaders first if deferred.
   * Clears the pending flag either way.
   *
   * @return True if this call took the pipeline.
   */
  bool CreateQueuedPipeline(PipelineCreationArguments& creation_arguments,
                            std::unique_ptr<SPIRVShaderTranslator>& translator);
  /** Pops one queued pipeline and creates it. Returns false when the queue is empty. */
  bool CreateNextQueuedPipeline(std::unique_ptr<SPIRVShaderTranslator>& translator);
  void CreationThread(size_t thread_index);
  /** Whether a draw may skip a pipeline still being created instead of waiting for it. */
  bool MayDrawSkipPendingPipeline() const;
  /** draw_state::AreAsyncPipelineShadersAllowed with gpu.vulkan.async_vertex_only_pipelines. */
  bool AreAsyncPipelineShadersAllowed(const VulkanShader::VulkanTranslation* vertex_shader,
                                      const VulkanShader::VulkanTranslation* pixel_shader) const;
  /**
   * Creates a pending pipeline on the command processor thread if no creation thread took it yet,
   * else waits for that thread. The draw's shaders must be translated.
   *
   * @param count_await Counted in GetDrawPipelineAwaitCount.
   */
  void AwaitPendingPipeline(std::pair<const PipelineDescription, Pipeline>& pipeline,
                            bool count_await = true);
  /** Creation priority of a stored pipeline. The pixel shader ucode must be analyzed. */
  static u8 GetStoredPipelinePriority(const PipelineDescription& description,
                                      const PipelineCreationArguments& creation_arguments);
  /** Threads that create the stored pipelines, from gpu.vulkan.pipeline_creation_threads. */
  size_t GetStorageCreationThreadCount() const;
  /** Queues the stored pipelines for the background warm-up, with their shaders untranslated. */
  void StartStorageWarmUp(std::span<const PipelineStoredDescription> stored_descriptions,
                          const std::set<std::pair<u64, u64>>& shader_translations_needed);

  VulkanCommandProcessor& command_processor_;
  const xenos::RegisterFile& register_file_;
  VulkanRenderTargetCache& render_target_cache_;
  VkShaderStageFlags guest_shader_vertex_stages_;
  // Read once so every translator and draw agree.
  bool unknown_memexport_streams_written_;
  bool memexport_console_conversion_;
  bool register_gradient_aniso_;
  bool resolution_scale_param_gen_guest_pixel_;
  bool resolution_scale_param_gen_texel_fraction_;
  bool resolution_scale_vertex_fetch_guest_center_;
  bool subgroup_vote_control_flow_;
  bool interlock_fixed_point_blend_;
  bool interlock_zpd_counter_;
  bool host_render_target_exact_unorm_;
  bool fetch_2d_as_3d_;
  bool texture_fixed_guest_values_;
  bool texture_point_snap_;
  bool texture_tri_clamp_;
  bool scaled_texture_offsets_;

  string::StringBuffer ucode_disasm_buffer_;
  std::unique_ptr<SPIRVShaderTranslator> shader_translator_;
  /** Draw and creation threads translate through it. */
  ShaderTranslationClaims translation_claims_;

  struct LayoutUID {
    size_t uid;
    size_t vector_span_offset;
    size_t vector_span_length;
  };
  /** Guards the texture binding layouts. Taken once per new shader, not per draw. */
  std::mutex layouts_mutex_;
  std::vector<VulkanShader::TranslatedTextureBinding> texture_binding_layouts_;
  /** Keys are XXH3 hashes of layouts, collisions resolved through texture_binding_layouts_. */
  std::unordered_multimap<u64, LayoutUID, rex::IdentityHasher<u64>> texture_binding_layout_map_;

  std::unordered_map<u64, std::unique_ptr<VulkanShader>, rex::IdentityHasher<u64>> shaders_;

  /** Holds VK_NULL_HANDLE when creation failed. */
  std::unordered_map<GeometryShaderKey, VkShaderModule, GeometryShaderKey::Hasher>
      geometry_shaders_;

  bool tessellation_indexed_vertex_shader_attempted_ = false;
  VkShaderModule tessellation_indexed_vertex_shader_ = VK_NULL_HANDLE;
  bool tessellation_adaptive_vertex_shader_attempted_ = false;
  VkShaderModule tessellation_adaptive_vertex_shader_ = VK_NULL_HANDLE;
  std::unordered_map<TessellationControlShaderKey, VkShaderModule,
                     TessellationControlShaderKey::Hasher>
      tessellation_control_shaders_;

  VkShaderModule depth_only_fragment_shader_ = VK_NULL_HANDLE;
  /** Shared by every thread creating guest pipelines, or null if it could not be created. */
  VkPipelineCache vk_pipeline_cache_ = VK_NULL_HANDLE;
  /** Where gpu.vulkan.pipeline_cache_storage keeps the pipeline cache, empty when not kept. */
  std::filesystem::path pipeline_cache_file_path_;
  /** Replaces the pipeline cache with one from the file, when the creation threads are idle. */
  void LoadPipelineCacheFile();
  void SavePipelineCacheFile();
  VkShaderModule depth_float24_truncate_fragment_shader_ = VK_NULL_HANDLE;
  VkShaderModule depth_float24_round_fragment_shader_ = VK_NULL_HANDLE;

  std::unordered_map<PipelineDescription, Pipeline, PipelineDescription::Hasher> pipelines_;

  const std::pair<const PipelineDescription, Pipeline>* last_pipeline_ = nullptr;
  u64 draw_pipeline_awaits_ = 0;
  /** Bound late by the open submission, which EndSubmission waits for. */
  std::vector<std::pair<const PipelineDescription, Pipeline>*> late_bound_pipelines_;
  /** Has the open submission wait for a pending pipeline, created ahead of the other queued ones.
   */
  void BindPendingPipelineLate(std::pair<const PipelineDescription, Pipeline>& pipeline);

  void StorageWriteThread();
  gpu::ShaderStorage<Shader, PipelineStoredDescription> storage_;

  mutable std::mutex creation_request_lock_;
  std::condition_variable creation_request_cond_;
  PipelineCreationQueue<PipelineCreationArguments, PipelineCreationArgumentsPriorityComparator>
      creation_queue_;
  size_t creation_threads_busy_ = 0;
  std::unique_ptr<rex::platform::Event> creation_completion_event_;
  bool creation_completion_set_event_ = false;
  size_t creation_threads_shutdown_from_ = SIZE_MAX;
  std::vector<std::unique_ptr<rex::platform::Thread>> creation_threads_;

  /** Last, so its threads are joined before the queue and the pipelines go away. */
  pipeline_storage::StorageWarmUp storage_warmup_;
  u64 storage_warmup_start_ = 0;
};

}  // namespace rex::gpu::vulkan
