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
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/pipeline/texture/upload_blit.h"
#include "gpu/xenos/vulkan/shader.h"
#include "gpu/xenos/vulkan/shared_memory.h"
#include "gpu/xenos/vulkan/texture_host_formats.h"
#include <rex/hash.h>
#include "gpu/xenos/host/vulkan/vulkan_mem_alloc.h"

namespace rex::gpu::vulkan {

class VulkanCommandProcessor;

class VulkanTextureCache final : public TextureCache {
  struct Key {};

 public:
  explicit VulkanTextureCache(Key, const xenos::RegisterFile& register_file,
                              const XenosSettings& settings, VulkanSharedMemory& shared_memory,
                              u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
                              VulkanCommandProcessor& command_processor,
                              VkPipelineStageFlags guest_shader_pipeline_stages);

  union SamplerParameters {
    u32 value;
    struct {
      xenos::ClampMode clamp_x : 3;
      xenos::ClampMode clamp_y : 3;
      xenos::ClampMode clamp_z : 3;
      xenos::BorderColor border_color : 2;
      u32 mag_linear : 1;
      u32 min_linear : 1;
      u32 mip_linear : 1;
      xenos::AnisoFilter aniso_filter : 3;
      u32 mip_min_level : 4;
      u32 mip_base_map : 1; /**< True when fetching is limited to mip_min_level. */
      /** Border W is 1, only set with a border clamp mode. */
      u32 force_bc_w_to_max : 1;
    };

    SamplerParameters() : value(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(value)); }
    struct Hasher {
      size_t operator()(const SamplerParameters& parameters) const {
        return std::hash<u32>{}(parameters.value);
      }
    };
    bool operator==(const SamplerParameters& parameters) const { return value == parameters.value; }
    bool operator!=(const SamplerParameters& parameters) const { return value != parameters.value; }
  };

  static std::unique_ptr<VulkanTextureCache> Create(
      const xenos::RegisterFile& register_file, const XenosSettings& settings,
      VulkanSharedMemory& shared_memory, u32 draw_resolution_scale_x, u32 draw_resolution_scale_y,
      VulkanCommandProcessor& command_processor,
      VkPipelineStageFlags guest_shader_pipeline_stages) {
    auto texture_cache = std::make_unique<VulkanTextureCache>(
        Key{}, register_file, settings, shared_memory, draw_resolution_scale_x,
        draw_resolution_scale_y, command_processor, guest_shader_pipeline_stages);
    if (!texture_cache->Initialize()) {
      return nullptr;
    }
    return texture_cache;
  }

  ~VulkanTextureCache();

  void BeginSubmission(u64 new_submission_index) override;
  void BeginFrame() override;
  void EndFrame();

  /**
   * Creates and untiles the textures shaders need and enqueues their transition to the sampled
   * usage. Runs within a frame and may bind compute pipelines.
   *
   * @param used_texture_mask Mask of used fetch constants.
   */
  void RequestTextures(u32 used_texture_mask) override {
    RequestTextures(used_texture_mask, used_texture_mask);
  }
  /**
   * @param textures_3d_as_2d_mask Fetch constants whose 3D textures shaders may sample through 1D
   *     and 2D bindings, which take the slice 0 copy of texture_3d_to_2d. 1D and 2D bindings of the
   *     3D textures of other fetch constants are null.
   */
  void RequestTextures(u32 used_texture_mask, u32 textures_3d_as_2d_mask);

  VkImageView GetActiveBindingOrNullImageView(u32 fetch_constant_index,
                                              xenos::FetchOpDimension dimension, bool is_signed);

  SamplerParameters GetSamplerParameters(const VulkanShader::SamplerBinding& binding) const;

  /**
   * A kStorageBufferCompute set over all of shared memory, or VK_NULL_HANDLE if the device cannot
   * bind it whole.
   */
  VkDescriptorSet GetSharedMemoryDescriptorSet() const { return shared_memory_descriptor_set_; }

  /**
   * Returns the sampler and updates its last usage submission index, or VK_NULL_HANDLE on overflow
   * or on failure to create it. Needs an open submission and must run once per submission for every
   * used sampler.
   *
   * @param parameters Sampler configuration to look up or create.
   * @param has_overflown_out Receives true on a sampler overflow in a pending submission.
   */
  VkSampler UseSampler(SamplerParameters parameters, bool& has_overflown_out);
  /**
   * Returns the submission index to await so samplers can be freed after an overflow. It may be
   * the current submission, which then must be ended and a new one started.
   */
  u64 GetSubmissionToAwaitOnSamplerOverflow(u32 overflowed_sampler_count) const;

  /**
   * Returns the 2D view of the front buffer texture for fragment shader reading, or VK_NULL_HANDLE
   * on failure. The red and blue swap flag is set for a guest to host swizzle that swaps red and
   * blue, which devices without imageViewFormatSwizzle need in the presentation fallback.
   *
   * @param width_scaled_out Receives the scaled width.
   * @param height_scaled_out Receives the scaled height.
   * @param format_out Receives the texture format.
   * @param width_unscaled_out Receives the unscaled width when not null.
   * @param height_unscaled_out Receives the unscaled height when not null.
   * @param swap_source_needs_rb_swap_out Receives whether red and blue are swapped, when not null.
   */
  VkImageView RequestSwapTexture(u32& width_scaled_out, u32& height_scaled_out,
                                 xenos::TextureFormat& format_out,
                                 u32* width_unscaled_out = nullptr,
                                 u32* height_unscaled_out = nullptr,
                                 bool* swap_source_needs_rb_swap_out = nullptr);

  bool GetScaledResolveRange(u32 start_unscaled, u32 length_unscaled,
                             u32 length_scaled_alignment_log2, u64& start_scaled_out,
                             u64& length_scaled_out) const;
  bool CommitScaledResolveRange(u32 start_unscaled, u32 length_unscaled,
                                u32 length_scaled_alignment_log2 = 0) {
    return CommitScaledResolveMemory(start_unscaled, length_unscaled, length_scaled_alignment_log2);
  }
  VkBuffer GetScaledResolveBuffer() const { return scaled_resolve_buffer_; }
  u64 GetScaledResolveBufferSize() const { return scaled_resolve_buffer_size_; }
  void UseScaledResolveBufferForRead();
  void UseScaledResolveBufferForWrite(u64 written_start_scaled, u64 written_length_scaled);

 protected:
  bool IsSignedVersionSeparateForFormat(TextureKey key) const override;
  bool IsScaledResolveSupportedForFormat(TextureKey key) const override;
  bool CanLoadScaledResolvesAt1x() const override;
  /** The SPIR-V translator fetches wide 1D textures from their rows. */
  bool IsWide1DTextureSupported() const override { return true; }
  u32 GetHostFormatSwizzle(TextureKey key) const override;

  u32 GetMaxHostTextureWidthHeight(xenos::DataDimension dimension) const override;
  u32 GetMaxHostTextureDepthOrArraySize(xenos::DataDimension dimension) const override;

  std::unique_ptr<Texture> CreateTexture(TextureKey key) override;

  bool CommitScaledResolveMemory(u32 start_unscaled, u32 length_unscaled,
                                 u32 length_scaled_alignment_log2 = 0) override;

  /**
   * When the packed mip tail is level 0, the loop counter counts the base tail and the mips tail
   * instead of the stored level.
   *
   * @return True when the load was queued.
   */
  bool LoadHostTextureDataFromResidentMemory(Texture& texture, bool load_base,
                                             bool load_mips) override;

  void UpdateHostTextureBindings(u32 fetch_constant_mask) override;

 private:
  class VulkanTexture;
  /** Loads levels level_first to level_last, 0 being the base. */
  bool LoadHostTextureLevelsFromResidentMemory(VulkanTexture& texture, u32 level_first,
                                               u32 level_last);
  /** Blits the mips in level_mask from the levels above them, leaving a transfer target. */
  void GenerateScaledMips(VulkanTexture& texture, u32 level_mask);

  /** Creates the upload blit pipelines once, false if the device cannot run them. */
  bool InitializeUploadBlit();
  /**
   * Grows the staging image of a shader to hold the size, false to keep the buffer copy. A replaced
   * image is destroyed when the submission completes.
   */
  bool AcquireUploadBlitStaging(u32 shader_index, u32 width, u32 height, u32 layers);

  enum LoadDescriptorSetIndex : u8 {
    kLoadDescriptorSetIndexDestination,
    kLoadDescriptorSetIndexSource,
    kLoadDescriptorSetCount,
  };

  using HostFormat = VulkanTextureHostFormat;
  using HostFormatPair = VulkanTextureHostFormatPair;

  class VulkanTexture final : public Texture {
   public:
    enum class Usage : u8 {
      kUndefined,
      kTransferDestination,
      kGuestShaderSampled,
      kSwapSampled,
    };

    /**
     * Takes ownership of the image and its memory.
     *
     * @param texture_cache Texture cache supplying the allocator and command processor.
     * @param image Image destroyed with the texture.
     * @param allocation Allocation backing the image.
     * @param track_usage Whether usage transitions are tracked.
     */
    explicit VulkanTexture(VulkanTextureCache& texture_cache, const TextureKey& key, VkImage image,
                           VmaAllocation allocation, bool track_usage = true);
    ~VulkanTexture();

    VkImage GetImage() const { return image_; }

    /**
     * Sets the usage without a transition, the caller inserts the barrier.
     *
     * @return The previous usage.
     */
    Usage SetUsage(Usage new_usage) {
      Usage old_usage = usage_;
      usage_ = new_usage;
      return old_usage;
    }

    /** Whether the image can blit its mips from the base, and the filter for it. */
    bool CanGenerateScaledMips() const { return can_generate_scaled_mips_; }
    VkFilter GetScaledMipFilter() const { return scaled_mip_filter_; }
    void SetScaledMipGeneration(VkFilter filter) {
      can_generate_scaled_mips_ = true;
      scaled_mip_filter_ = filter;
    }

    VkImageView GetView(bool is_signed, u32 host_swizzle, bool is_array = true);
    VkImageView GetOrCreate3DAs2DImageView(bool is_signed, u32 host_swizzle);
    /**
     * Reloads the 3D as 2D wrapper if its guest memory changed since it was loaded, and leaves it
     * sampled. Loading may bind compute pipelines.
     */
    bool Reload3DAs2DIfOutdated();

   private:
    union ViewKey {
      u32 key;
      struct {
        u32 is_signed_separate_view : 1;
        u32 host_swizzle : 12;
        u32 is_array : 1;
      };

      ViewKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

      using Hasher = rex::KeyHasher<ViewKey>;
      bool operator==(const ViewKey& other_key) const { return key == other_key.key; }
      bool operator!=(const ViewKey& other_key) const { return !(*this == other_key); }
    };

    static constexpr VkComponentSwizzle GetComponentSwizzle(u32 texture_swizzle,
                                                            u32 component_index) {
      xenos::TextureSwizzle texture_component_swizzle =
          static_cast<xenos::TextureSwizzle>((texture_swizzle >> (3 * component_index)) & 0b111);
      if (texture_component_swizzle == static_cast<xenos::TextureSwizzle>(component_index)) {
        // The portability subset requires IDENTITY here, not R, G, B, A.
        return VK_COMPONENT_SWIZZLE_IDENTITY;
      }
      switch (texture_component_swizzle) {
        case xenos::REXGPU_SWIZZLE_R:
          return VK_COMPONENT_SWIZZLE_R;
        case xenos::REXGPU_SWIZZLE_G:
          return VK_COMPONENT_SWIZZLE_G;
        case xenos::REXGPU_SWIZZLE_B:
          return VK_COMPONENT_SWIZZLE_B;
        case xenos::REXGPU_SWIZZLE_A:
          return VK_COMPONENT_SWIZZLE_A;
        case xenos::REXGPU_SWIZZLE_0:
          return VK_COMPONENT_SWIZZLE_ZERO;
        case xenos::REXGPU_SWIZZLE_1:
          return VK_COMPONENT_SWIZZLE_ONE;
        default:
          return VK_COMPONENT_SWIZZLE_IDENTITY;
      }
    }

    VkImage image_;
    VmaAllocation allocation_;

    Usage usage_ = Usage::kUndefined;
    bool can_generate_scaled_mips_ = false;
    VkFilter scaled_mip_filter_ = VK_FILTER_NEAREST;

    std::unordered_map<ViewKey, VkImageView, ViewKey::Hasher> views_;
    std::unique_ptr<VulkanTexture> texture_3d_as_2d_;
    VkImageView image_view_3d_as_2d_unsigned_ = VK_NULL_HANDLE;
    VkImageView image_view_3d_as_2d_signed_ = VK_NULL_HANDLE;
  };

  struct VulkanTextureBinding {
    VkImageView image_view_unsigned;
    VkImageView image_view_signed;

    VulkanTextureBinding() { Reset(); }

    void Reset() {
      image_view_unsigned = VK_NULL_HANDLE;
      image_view_signed = VK_NULL_HANDLE;
    }
  };

  struct Sampler {
    VkSampler sampler;
    bool uses_custom_border_color;
    u64 last_usage_submission;
    std::pair<const SamplerParameters, Sampler>* used_previous;
    std::pair<const SamplerParameters, Sampler>* used_next;
  };

  static constexpr bool AreDimensionsCompatible(xenos::FetchOpDimension binding_dimension,
                                                xenos::DataDimension resource_dimension) {
    switch (binding_dimension) {
      case xenos::FetchOpDimension::k1D:
      case xenos::FetchOpDimension::k2D:
        return resource_dimension == xenos::DataDimension::k1D ||
               resource_dimension == xenos::DataDimension::k2DOrStacked ||
               resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::k3DOrStacked:
        return resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::kCube:
        return resource_dimension == xenos::DataDimension::kCube;
      default:
        return false;
    }
  }

  /**
   * Creates the host formats, load pipelines, null images and sampler limit. Takes every sampler
   * allocation slot of the VkDevice except 16 kept for the overlay and the UI samplers.
   */
  bool Initialize();
  bool InitializeScaledResolveBuffer();
  void ShutdownScaledResolveBuffer();

  /** The formats for decompressing blocks when loading, without a load shader if there are none. */
  HostFormatPair GetDecompressedHostFormatPair(xenos::TextureFormat format) const;
  const HostFormatPair& GetHostFormatPair(TextureKey key) const;

  void GetTextureUsageMasks(VulkanTexture::Usage usage, VkPipelineStageFlags& stage_mask,
                            VkAccessFlags& access_mask, VkImageLayout& layout) const;
  bool AllocateScaledResolveBuffer(u64 start_scaled, u64 length_scaled);
  void GetScaledResolveUsageMasks(VkPipelineStageFlags& stage_mask_out,
                                  VkAccessFlags& access_mask_out, bool write) const;

  xenos::ClampMode NormalizeClampMode(xenos::ClampMode clamp_mode) const;

  VulkanCommandProcessor& command_processor_;
  VkPipelineStageFlags guest_shader_pipeline_stages_;

  // VMA suballocates because some drivers limit allocations to 4096.
  VmaAllocator vma_allocator_ = VK_NULL_HANDLE;

  static constexpr const HostFormatPair (&kBestHostFormats)[64] =
      texture_host_formats::kBestHostFormats;
  static const HostFormatPair kHostFormatGBGRUnaligned;
  static const HostFormatPair kHostFormatBGRGUnaligned;
  HostFormatPair host_formats_[64];
  /** For block compressed formats whose blocks the load shader decompresses. */
  HostFormatPair host_formats_decompressed_[64];
  /** For keys with linear_components of formats without blocks. */
  HostFormatPair host_formats_linear_[64];

  VkPipelineLayout load_pipeline_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, kLoadShaderCount> load_pipelines_{};
  std::array<VkPipeline, kLoadShaderCount> load_pipelines_scaled_{};

  // Upload blit (gpu.vulkan.compute_blit_upload): a shader writes the loaded blocks into an
  // integer staging image and an image copy moves them into the texture, in place of
  // vkCmdCopyBufferToImage, which some drivers run far below copy bandwidth.
  struct UploadBlitStaging {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    UploadBlitStagingSize size;
    /** UNDEFINED until the first upload, GENERAL after it. */
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    /** Size of the last failed allocation, 0 if none. */
    u64 failed_bytes = 0;
  };
  bool upload_blit_initialized_ = false;
  VkPipelineLayout upload_blit_pipeline_layout_ = VK_NULL_HANDLE;
  /** Null where the device cannot store to the staging format. */
  std::array<VkPipeline, kUploadBlitShaderCount> upload_blit_pipelines_{};
  std::array<UploadBlitStaging, kUploadBlitShaderCount> upload_blit_staging_;

  std::array<VkDeviceMemory, 2> null_images_memory_{};
  VkImage null_image_2d_array_cube_ = VK_NULL_HANDLE;
  VkImage null_image_3d_ = VK_NULL_HANDLE;
  VkImageView null_image_view_2d_array_ = VK_NULL_HANDLE;
  VkImageView null_image_view_cube_ = VK_NULL_HANDLE;
  VkImageView null_image_view_3d_ = VK_NULL_HANDLE;
  bool null_images_cleared_ = false;

  std::array<VulkanTextureBinding, xenos::kTextureFetchConstantCount> vulkan_texture_bindings_;
  /** From the latest RequestTextures. */
  u32 textures_3d_as_2d_mask_ = 0;

  enum : u8 {
    kUnsupportedResourceBit = 1,
    kUnsupportedUnormBit = kUnsupportedResourceBit << 1,
    kUnsupportedSnormBit = kUnsupportedUnormBit << 1,
  };
  u8 unsupported_format_features_used_[64] = {};

  u32 sampler_max_count_;

  xenos::AnisoFilter max_anisotropy_;

  std::unordered_map<SamplerParameters, Sampler, SamplerParameters::Hasher> samplers_;
  std::pair<const SamplerParameters, Sampler>* sampler_used_first_ = nullptr;
  std::pair<const SamplerParameters, Sampler>* sampler_used_last_ = nullptr;
  u32 custom_border_color_sampler_count_ = 0;

  VkDescriptorPool shared_memory_descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet shared_memory_descriptor_set_ = VK_NULL_HANDLE;

  VkBuffer scaled_resolve_buffer_ = VK_NULL_HANDLE;
  u64 scaled_resolve_buffer_size_ = 0;
  bool scaled_resolve_buffer_sparse_ = false;
  u32 scaled_resolve_buffer_memory_type_ = UINT32_MAX;
  std::vector<VkDeviceMemory> scaled_resolve_buffer_memory_;
  u32 scaled_resolve_sparse_granularity_log2_ = UINT32_MAX;
  std::vector<u64> scaled_resolve_sparse_allocated_;
  bool scaled_resolve_last_usage_write_ = false;
  std::pair<u64, u64> scaled_resolve_last_written_range_{0, 0};
};

}  // namespace rex::gpu::vulkan
