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
#include <bit>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "xenos/shader/translator.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/bit.h>
#include "gpu/xenos/host/vulkan/vulkan_device.h"

namespace rex::gpu {

class SPIRVShaderTranslator : public ShaderTranslator {
 public:
  union Modification {
    /**
     * Added to PipelineDescription::kVersion for the pipeline storage version. Only ever increase
     * it, on incompatible layout changes.
     */
    static constexpr u32 kVersion = 19;

    // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
    enum class DepthStencilMode : u32 {
      kNoModifiers,
      /**
       * Early fragment tests, enabled when alpha test and alpha to coverage are disabled.
       * Ignored when the shader blocks early Z writes.
       */
      kEarlyHint,
      /**
       * Remaps the guest [0, 1] depth range to the host [0, 0.5] range, as in DXBC float24
       * conversion.
       */
      kFloat24Truncating,
      kFloat24Rounding,
    };

    struct {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      /**
       * Outputs the point coordinates for kPointListAsTriangleStrip and the point size for other
       * host vertex shader types.
       */
      u32 output_point_parameters : 1;
      /** From SQ_PROGRAM_CNTL. */
      u32 dynamic_addressable_register_count : 8;
      u32 user_clip_plane_count : 3;
      u32 user_clip_plane_cull : 1;
      u32 vertex_kill_and : 1;
      /** PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives. */
      u32 point_ps_ucp_mode : 2;
      Shader::HostVertexShaderType host_vertex_shader_type : Shader::kHostVertexShaderTypeBitCount;
      /** Domain host vertex shader types only. */
      u32 tessellation_mode : 2;
      /**
       * Writes the cull distances as clip distances after the user clip plane ones, -1 for outside
       * and kCullAsClipDistanceInside otherwise, for hosts without cull distances.
       */
      u32 cull_distances_as_clip : 1;
      /**
       * Writes a copy of every interpolator after the other outputs, for the Flat inputs of
       * PixelShaderModification::interpolators_flat. Rectangle lists copy the first guest vertex to
       * all four host vertices.
       */
      u32 flat_interpolator_copies : 1;
      /**
       * SQ_PROGRAM_CNTL::gen_index_vtx. Vertex shaders and memory export compute shaders write the
       * vertex index before the base offset, masked to 24 bits, to r2.x.
       */
      u32 gen_index_vtx : 1;
      /**
       * PA_SU_SC_MODE_CNTL::persp_corr_dis. Divides the position and the clip distances by |W|, so
       * the host interpolates in screen space and clips in the same place.
       */
      u32 persp_corr_dis : 1;
    } vertex;
    struct PixelShaderModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      /** From SQ_PROGRAM_CNTL. */
      u32 dynamic_addressable_register_count : 7;
      /** Host render targets. draw_state::Alpha2BitOutputs::is_cut. */
      u32 alpha_2bit_is_cut : 1;
      u32 param_gen_enable : 1;
      u32 param_gen_interpolator : 4;
      /** Set for point primitives and clear for others when param_gen_enable is set. */
      u32 param_gen_point : 1;
      DepthStencilMode depth_stencil_mode : 3;
      /**
       * Host render targets, a bit per render target, from
       * draw_state::GetMinMaxSourceAlphaPremultiplyMasks.
       */
      u32 premultiply_color_by_source_alpha : xenos::kMaxColorRenderTargets;
      u32 premultiply_alpha_by_source_alpha : xenos::kMaxColorRenderTargets;
      /**
       * Host render targets. RT0 outputs the source of its blend factors at index 1 unless this is
       * kNone.
       */
      draw_state::RT0DualSource rt0_dual_source : 2;
      /**
       * Host render targets, a bit per render target, from
       * draw_state::GetMinMaxSourceAlphaPremultiplyMasks. The pre-multiply takes 32 times the
       * source alpha, undoing the 16-bit fixed divide by 32. Without a pre-multiply, the bit is the
       * one of draw_state::Alpha2BitOutputs::targets.
       */
      u32 premultiply_source_alpha_fixed16_scaled : xenos::kMaxColorRenderTargets;
      /**
       * Host render targets only. Reads a Flat copy of every interpolator after the other inputs,
       * and takes it for the interpolators in SystemConstants::interpolators_flat.
       */
      u32 interpolators_flat : 1;
    } pixel;
    /**
     * Pixel modification on the fragment shader interlock. The fields after param_gen_point reuse
     * host render target fields of pixel, and 0 in them selects the generic shader.
     */
    struct PixelShaderInterlockModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      u32 dynamic_addressable_register_count : 7;
      /** draw_state::InterlockPixelShaderSpecialization::alpha_2bit. */
      u32 alpha_2bit : 1;
      u32 param_gen_enable : 1;
      u32 param_gen_interpolator : 4;
      u32 param_gen_point : 1;
      /** Begins the interlock after the shader and has no depth and stencil test. */
      u32 depth_stencil_off : 1;
      /** From EncodeInterlockMSAASamples, 0 to read the guest sample count from the flags. */
      u32 msaa_samples : 2;
      /** No render target written by the draw blends. */
      u32 no_rt_blending : 1;
      /** RT0 to RT2 written by the draw take the formats below rather than the system constants. */
      u32 rt_formats_baked : 1;
      /** xenos::ColorRenderTargetFormat values. */
      u32 rt0_format : xenos::kColorRenderTargetFormatBits;
      u32 rt1_format : xenos::kColorRenderTargetFormatBits;
      u32 rt2_format : xenos::kColorRenderTargetFormatBits;
      /** As in pixel. */
      u32 interpolators_flat : 1;
    } pixel_interlock;
    u64 value = 0;

    explicit Modification(u64 modification_value = 0) : value(modification_value) {
      REX_STATIC_ASSERT_SIZE(*this, sizeof(value));
    }

    /** On host render targets, draw_state::Alpha2BitOutputs::targets. */
    u32 GetAlpha2BitTargets() const {
      return pixel.premultiply_source_alpha_fixed16_scaled &
             ~(pixel.premultiply_color_by_source_alpha | pixel.premultiply_alpha_by_source_alpha);
    }
    /** To be set after the pre-multiply fields and rt0_dual_source. */
    void SetAlpha2BitOutputs(const draw_state::Alpha2BitOutputs& outputs) {
      pixel.premultiply_source_alpha_fixed16_scaled |=
          outputs.targets &
          ~(pixel.premultiply_color_by_source_alpha | pixel.premultiply_alpha_by_source_alpha);
      pixel.alpha_2bit_is_cut = static_cast<u32>(outputs.is_cut);
      if (outputs.rt0_dual_source != draw_state::RT0DualSource::kNone) {
        pixel.rt0_dual_source = outputs.rt0_dual_source;
      }
    }

    /** Distances that clip: the user clip planes in clip mode. */
    u32 GetVertexClippingDistanceCount() const {
      return vertex.user_clip_plane_cull ? 0 : vertex.user_clip_plane_count;
    }
    /** Distances that cull: the user clip planes in cull mode, then the vertex kill one. */
    u32 GetVertexCullingDistanceCount() const {
      return (vertex.user_clip_plane_cull ? vertex.user_clip_plane_count : 0) +
             vertex.vertex_kill_and;
    }
    /** Host gl_ClipDistance size, the culling distances follow with cull_distances_as_clip. */
    u32 GetVertexClipDistanceCount() const {
      return GetVertexClippingDistanceCount() +
             (vertex.cull_distances_as_clip ? GetVertexCullingDistanceCount() : 0);
    }
    /** Host gl_CullDistance size. */
    u32 GetVertexCullDistanceCount() const {
      return vertex.cull_distances_as_clip ? 0 : GetVertexCullingDistanceCount();
    }
  };

  /**
   * Clip distances of a culling distance with Modification::cull_distances_as_clip. A primitive
   * outside at every vertex is clipped whole, any other keeps all but a 2^-24 sliver at the
   * outside vertices, though points exactly on an edge between two outside vertices are clipped.
   */
  static constexpr f32 kCullAsClipDistanceOutside = -1.0f;
  static constexpr f32 kCullAsClipDistanceInside = 16777216.0f;

  enum : u32 {
    kSysFlagVertexIndexLoadShift,
    kSysFlagComputeOrPrimitiveVertexIndexLoadShift,
    kSysFlagComputeOrPrimitiveVertexIndexLoad32BitShift,
    kSysFlagComputeOrPrimitiveVertexIndexResetShift,
    /** Memexport compute fallback only. */
    kSysFlagComputeMemExportPatchIndexFromInvocationShift,
    /** Memexport compute fallback only. */
    kSysFlagComputeMemExportPatchIndexInRegister1Shift,
    /** Memexport compute fallback only. */
    kSysFlagComputeMemExportTriangleCPIndexedShift,
    /** Memexport compute fallback only. */
    kSysFlagComputeMemExportQuadCPIndexedShift,
    kSysFlagXYDividedByWShift,
    kSysFlagZDividedByWShift,
    kSysFlagWNotReciprocalShift,
    kSysFlagPrimitivePolygonalShift,
    kSysFlagPrimitiveLineShift,
    kSysFlagMSAASamplesShift,
    kSysFlagDepthFloat24Shift = kSysFlagMSAASamplesShift + xenos::kMSAASamplesBits,
    kSysFlagAlphaPassIfLessShift,
    kSysFlagAlphaPassIfEqualShift,
    kSysFlagAlphaPassIfGreaterShift,
    kSysFlagConvertColor0ToGammaShift,
    kSysFlagConvertColor1ToGammaShift,
    kSysFlagConvertColor2ToGammaShift,
    kSysFlagConvertColor3ToGammaShift,

    kSysFlagFSIDepthStencilShift,
    kSysFlagFSIDepthPassIfLessShift,
    kSysFlagFSIDepthPassIfEqualShift,
    kSysFlagFSIDepthPassIfGreaterShift,
    /** 1 writes the new depth when the depth test passes, 0 keeps the old depth. */
    kSysFlagFSIDepthWriteShift,
    kSysFlagFSIStencilTestShift,
    /**
     * Writes a stencil value that differs from the depth buffer after a failed depth and stencil
     * test, skipping the rest of the shader. Ignored by shaders with kill instructions or depth
     * output.
     */
    kSysFlagFSIDepthStencilEarlyWriteShift,
    /**
     * Adaptive tessellation vertex shader only: the host index holds an edge factor encoded by
     * PrimitiveProcessor::TessellationFactorTo24Bit, already endian swapped.
     */
    kSysFlagTessellationFactors24BitShift,

    kSysFlagCount,

    /**
     * kVertex only, when fullDrawIndexUint32 is unsupported. Fetches 32 bit indices manually,
     * 16 bit indices always come from the Vulkan index buffer.
     */
    kSysFlagVertexIndexLoad = 1u << kSysFlagVertexIndexLoadShift,
    /**
     * kMemExportCompute, kPointListAsTriangleStrip and kRectangleListAsTriangleStrip. Loads the
     * vertex index from the index buffer and flags whether it is 32 bit. Separate from
     * kSysFlagVertexIndexLoad.
     */
    kSysFlagComputeOrPrimitiveVertexIndexLoad = 1u
                                                << kSysFlagComputeOrPrimitiveVertexIndexLoadShift,
    kSysFlagComputeOrPrimitiveVertexIndexLoad32Bit =
        1u << kSysFlagComputeOrPrimitiveVertexIndexLoad32BitShift,
    kSysFlagComputeOrPrimitiveVertexIndexReset = 1u
                                                 << kSysFlagComputeOrPrimitiveVertexIndexResetShift,
    kSysFlagComputeMemExportPatchIndexFromInvocation =
        1u << kSysFlagComputeMemExportPatchIndexFromInvocationShift,
    kSysFlagComputeMemExportPatchIndexInRegister1 =
        1u << kSysFlagComputeMemExportPatchIndexInRegister1Shift,
    kSysFlagComputeMemExportTriangleCPIndexed = 1u
                                                << kSysFlagComputeMemExportTriangleCPIndexedShift,
    kSysFlagComputeMemExportQuadCPIndexed = 1u << kSysFlagComputeMemExportQuadCPIndexedShift,
    kSysFlagXYDividedByW = 1u << kSysFlagXYDividedByWShift,
    kSysFlagZDividedByW = 1u << kSysFlagZDividedByWShift,
    kSysFlagWNotReciprocal = 1u << kSysFlagWNotReciprocalShift,
    kSysFlagPrimitivePolygonal = 1u << kSysFlagPrimitivePolygonalShift,
    kSysFlagPrimitiveLine = 1u << kSysFlagPrimitiveLineShift,
    kSysFlagDepthFloat24 = 1u << kSysFlagDepthFloat24Shift,
    kSysFlagAlphaPassIfLess = 1u << kSysFlagAlphaPassIfLessShift,
    kSysFlagAlphaPassIfEqual = 1u << kSysFlagAlphaPassIfEqualShift,
    kSysFlagAlphaPassIfGreater = 1u << kSysFlagAlphaPassIfGreaterShift,
    kSysFlagConvertColor0ToGamma = 1u << kSysFlagConvertColor0ToGammaShift,
    kSysFlagConvertColor1ToGamma = 1u << kSysFlagConvertColor1ToGammaShift,
    kSysFlagConvertColor2ToGamma = 1u << kSysFlagConvertColor2ToGammaShift,
    kSysFlagConvertColor3ToGamma = 1u << kSysFlagConvertColor3ToGammaShift,
    kSysFlagFSIDepthStencil = 1u << kSysFlagFSIDepthStencilShift,
    kSysFlagFSIDepthPassIfLess = 1u << kSysFlagFSIDepthPassIfLessShift,
    kSysFlagFSIDepthPassIfEqual = 1u << kSysFlagFSIDepthPassIfEqualShift,
    kSysFlagFSIDepthPassIfGreater = 1u << kSysFlagFSIDepthPassIfGreaterShift,
    kSysFlagFSIDepthWrite = 1u << kSysFlagFSIDepthWriteShift,
    kSysFlagFSIStencilTest = 1u << kSysFlagFSIStencilTestShift,
    kSysFlagFSIDepthStencilEarlyWrite = 1u << kSysFlagFSIDepthStencilEarlyWriteShift,
    kSysFlagTessellationFactors24Bit = 1u << kSysFlagTessellationFactors24BitShift,
  };
  static_assert(kSysFlagCount <= 32, "Too many flags in the system constants");

  /** Dispatch size for the Vulkan vertex memexport compute fallback. */
  static constexpr u32 kMemExportComputeDispatchX = 65535;
  static constexpr u32 kMemExportComputeDispatchY = 65535;

  /**
   * System constants in the std140 layout, vec2 aligned to 8 bytes and vec3 and vec4 to 16.
   * SystemConstantIndex and the BeginTranslation members must match.
   */
  struct SystemConstants {
    u32 flags;
    u32 vertex_index_load_address;
    xenos::Endian vertex_index_endian;
    /** For non indexed line loop draws, the host vertex index that maps to guest vertex 0. */
    u32 line_loop_closing_index;
    i32 vertex_base_index;
    u32 vertex_index_reset;
    u32 compute_memexport_vertex_count;
    alignas(16) f32 user_clip_planes[6][4];

    f32 ndc_scale[3];
    f32 point_vertex_diameter_min;

    f32 ndc_offset[3];
    f32 point_vertex_diameter_max;

    f32 point_constant_diameter[2];
    /** Diameter in guest screen coordinates to radius in NDC for the host viewport. */
    f32 point_screen_diameter_to_ndc_radius[2];
    /** 1 bit per texture fetch constant that references a draw resolution scaled texture. */
    u32 textures_resolution_scaled;
    /**
     * Interpolators with their SQ_INTERPOLATOR_CNTL::param_shade bit clear, taken from their Flat
     * copy by pixel shaders with Modification::pixel interpolators_flat.
     */
    u32 interpolators_flat;

    /**
     * Post swizzle TextureSign per byte for each needed component of the 32 used texture
     * fetch constants.
     */
    alignas(16) u32 texture_swizzled_signs[8];

    /**
     * Component swizzle applied in the shader when imageViewFormatSwizzle is unsupported,
     * combining guest and host swizzles. 2 texture fetch constants per uint32_t in bits 0:11
     * and 12:23.
     */
    u32 texture_swizzles[16];

    f32 alpha_test_reference;
    /**
     * Bits 0:7 are the alpha to coverage dither offsets from RB_COLORCONTROL bits 24:31, bit 8
     * enables alpha to coverage.
     */
    u32 alpha_to_mask;
    u32 edram_32bpp_tile_pitch_dwords_scaled;
    u32 edram_depth_base_dwords_scaled;

    f32 color_exp_bias[4];

    f32 edram_poly_offset_front_scale;
    f32 edram_poly_offset_back_scale;
    f32 edram_poly_offset_front_offset;
    f32 edram_poly_offset_back_offset;

    union {
      struct {
        u32 edram_stencil_front_reference_masks;
        u32 edram_stencil_front_func_ops;

        u32 edram_stencil_back_reference_masks;
        u32 edram_stencil_back_func_ops;
      };
      struct {
        u32 edram_stencil_front[2];
        u32 edram_stencil_back[2];
      };
    };

    u32 edram_rt_base_dwords_scaled[4];

    /** RT format combined with RenderTargetCache::kPSIColorFormatFlag values. */
    u32 edram_rt_format_flags[4];

    /**
     * RB_BLENDCONTROL factors and operations masked with 0x1FFF1FFF. 0x00010001
     * (1 * src + 0 * dst) disables blending for the render target.
     */
    u32 edram_rt_blend_factors_ops[4];

    /**
     * Mask applied to the old packed RT data and, inverted, to the new packed data before
     * storing. Zero without blending means the old EDRAM data need not be read.
     */
    u32 edram_rt_keep_mask[4][2];

    /**
     * Color clamp bounds before blending or storing, ordered low color, low alpha, high color,
     * high alpha.
     */
    f32 edram_rt_clamp[4][4];

    f32 edram_blend_constant[4];

    u32 vertex_index_min;
    u32 vertex_index_max;
    f32 tessellation_factor_range_min;
    f32 tessellation_factor_range_max;

    /** GetTextureConversionBits of every texture fetch constant, as uint4[8] (std140). */
    alignas(16) u32 texture_conversion_bits[32];

    /**
     * GetTextureLayerBorderColor of every texture fetch constant, in the order of the host
     * channels without image view format swizzle. Set only for the constants that a 3D or stacked
     * fetch of the draw samples with a layer border, and uploaded only for a draw with one. Stays
     * last.
     */
    f32 texture_layer_border_colors[32][4];
  };

  /** The bytes of SystemConstants that a draw without a texture layer border needs. */
  static constexpr size_t kSystemConstantsSizeBeforeLayerBorders =
      offsetof(SystemConstants, texture_layer_border_colors);

  enum ConstantBuffer : u8 {
    kConstantBufferSystem,
    kConstantBufferFloatVertex,
    kConstantBufferFloatPixel,
    kConstantBufferBoolLoop,
    kConstantBufferFetch,

    kConstantBufferCount,
  };

  /**
   * maxPerStageDescriptorStorageBuffers has a minimum of 4 and maxStorageBufferRange a minimum
   * of 128 MB, so SSBOs hold only shared memory and all other storage resources are images or
   * texel buffers. Sets with an immutable layout come first, in reverse frequency of change,
   * followed by sets that vary per pipeline state.
   */
  enum DescriptorSet : u8 {

    kDescriptorSetSharedMemoryAndEDRAM,
    kDescriptorSetConstants,

    kDescriptorSetMutableLayoutsStart,

    kDescriptorSetTexturesVertex = kDescriptorSetMutableLayoutsStart,
    kDescriptorSetTexturesPixel,

    kDescriptorSetCount,
  };
  static_assert(kDescriptorSetCount <= 4,
                "The number of descriptor sets used by translated shaders must be within "
                "the minimum Vulkan maxBoundDescriptorSets requirement of 4, which is "
                "the limit on most GPUs used in Android devices - Arm Mali, Imagination "
                "PowerVR, Qualcomm Adreno 6xx and older, as well as on old PC Nvidia "
                "drivers");

  /** SPIR-V generator magic tool ID of the ReXGlue Emulator Microcode Translator. */
  static constexpr u32 kSPIRVMagicToolID = 26;

  struct Features {
    explicit Features(const gpu::vulkan::VulkanDevice* vulkan_device);
    explicit Features(bool all = false);

    unsigned int spirv_version;

    u32 max_storage_buffer_range;

    /** Between all stages, besides the position and 8 clip and cull distances. */
    u32 max_interpolator_locations;

    bool full_draw_index_uint32;

    bool vertex_pipeline_stores_and_atomics;
    bool fragment_stores_and_atomics;

    bool clip_distance;
    bool cull_distance;

    bool image_view_format_swizzle;

    bool signed_zero_inf_nan_preserve_float32;
    bool denorm_flush_to_zero_float32;
    bool rounding_mode_rte_float32;

    bool fragment_shader_sample_interlock;

    bool demote_to_helper_invocation;
    bool sample_rate_shading;

    /**
     * Keeps whole quads executing after the early interlock depth test with quad swaps rather than
     * fine derivatives. Configuration, off in both constructors.
     */
    bool interlock_quad_swaps;

    /** Returns the lowest interpolators of the mask that have a location for a Flat copy. */
    u32 GetFlatInterpolatorCopyMask(u32 interpolator_mask) const {
      const u32 count = static_cast<u32>(std::popcount(interpolator_mask));
      u32 copied = 0;
      for (u32 i = count; i < max_interpolator_locations && interpolator_mask; ++i) {
        copied |= interpolator_mask & (~interpolator_mask + 1);
        interpolator_mask &= interpolator_mask - 1;
      }
      return copied;
    }
  };

  SPIRVShaderTranslator(const Features& features, bool native_2x_msaa_with_attachments,
                        bool native_2x_msaa_no_attachments, bool edram_fragment_shader_interlock,
                        u32 draw_resolution_scale_x = 1, u32 draw_resolution_scale_y = 1)
      : features_(features),
        native_2x_msaa_with_attachments_(native_2x_msaa_with_attachments),
        native_2x_msaa_no_attachments_(native_2x_msaa_no_attachments),
        edram_fragment_shader_interlock_(edram_fragment_shader_interlock),
        draw_resolution_scale_x_(draw_resolution_scale_x ? draw_resolution_scale_x : 1),
        draw_resolution_scale_y_(draw_resolution_scale_y ? draw_resolution_scale_y : 1) {}

  const Features& GetFeatures() const { return features_; }

  u64 GetDefaultVertexShaderModification(u32 dynamic_addressable_register_count,
                                         Shader::HostVertexShaderType host_vertex_shader_type =
                                             Shader::HostVertexShaderType::kVertex) const override;
  u64 GetDefaultPixelShaderModification(u32 dynamic_addressable_register_count) const override;

  /**
   * With draw resolution scaling, fetches of resolution scaled textures take their offsets in host
   * texels and getWeights its weights between host texels, as GetTextureResolutionScaleAxes. On by
   * default.
   */
  void SetScaledTextureOffsets(bool enabled) { scaled_texture_offsets_ = enabled; }
  bool IsScaledTextureOffsets() const { return scaled_texture_offsets_; }
  /**
   * With kExact, vertex shaders compute sums, products, compares and estimates as the console
   * does, else with the host's float math. kFast by default.
   */
  void SetVertexMath(MathAccuracy accuracy) { vertex_math_ = accuracy; }
  /** SetVertexMath for pixel shaders. */
  void SetPixelMath(MathAccuracy accuracy) { pixel_math_ = accuracy; }
  /**
   * With kExact, tfetch cuts its coordinates and rounds fraction results as the console does, else
   * it leaves both to the host sampler. A tfetch on a fetch constant that a getWeights of the
   * shader reads keeps the coordinate cut with both values. kFast by default.
   */
  void SetTextureFetch(MathAccuracy accuracy) { texture_fetch_ = accuracy; }
  static constexpr u32 GetSharedMemoryStorageBufferCountLog2(u32 max_storage_buffer_range) {
    if (max_storage_buffer_range >= 512 * 1024 * 1024) {
      return 0;
    }
    if (max_storage_buffer_range >= 256 * 1024 * 1024) {
      return 1;
    }
    return 2;
  }
  u32 GetSharedMemoryStorageBufferCountLog2() const {
    return GetSharedMemoryStorageBufferCountLog2(features_.max_storage_buffer_range);
  }

  /** Creates a fragment shader without color outputs and resets the translator state. */
  std::vector<u8> CreateDepthOnlyFragmentShader(Modification::DepthStencilMode depth_stencil_mode =
                                                    Modification::DepthStencilMode::kNoModifiers);

  /**
   * Whether a pixel shader with the modification is executed per sample. The depth mode is read
   * only on host render targets.
   */
  static bool IsSampleRateShading(Modification modification, bool edram_fragment_shader_interlock,
                                  bool depth_written) {
    if (edram_fragment_shader_interlock || depth_written) {
      return false;
    }
    Modification::DepthStencilMode depth_stencil_mode = modification.pixel.depth_stencil_mode;
    return depth_stencil_mode == Modification::DepthStencilMode::kFloat24Truncating ||
           depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding;
  }

  /** Whether a pixel shader with the modification takes flat interpolators from Flat copies. */
  static bool AreInterpolatorsFlat(Modification modification,
                                   bool edram_fragment_shader_interlock) {
    return edram_fragment_shader_interlock ? modification.pixel_interlock.interpolators_flat
                                           : modification.pixel.interpolators_flat;
  }

  /** Returns 0 for a sample count left to run time, otherwise the sample count plus 1. */
  static constexpr u32 EncodeInterlockMSAASamples(std::optional<xenos::MSAASamples> msaa_samples) {
    return msaa_samples ? std::to_underlying(*msaa_samples) + 1 : 0;
  }
  static constexpr std::optional<xenos::MSAASamples> DecodeInterlockMSAASamples(u32 field) {
    if (!field) {
      return std::nullopt;
    }
    return static_cast<xenos::MSAASamples>(field - 1);
  }

  /**
   * Whether interlock draws may still ask for a pixel shader modification. Draws with a valid
   * sample count build it in, so a modification without one is left only by older storage.
   */
  static bool IsInterlockPixelModificationRequested(Modification modification) {
    return modification.pixel_interlock.msaa_samples != 0;
  }

  /**
   * Specializes an interlock pixel shader modification for the draw state.
   *
   * @param modification Receives the interlock fields. The common pixel fields keep their values.
   * @param specialization The draw state from GetInterlockPixelShaderSpecialization.
   */
  static void SetInterlockPixelModification(
      Modification& modification,
      const draw_state::InterlockPixelShaderSpecialization& specialization);

  /**
   * Converts linear to piecewise linear gamma.
   *
   * @param linear Float scalar or vector of up to 3 components.
   * @param linear_pre_saturated True when the linear value is already saturated.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @param no_contraction True to decorate the arithmetic with NoContraction.
   * @return ID of the gamma value, of the type of linear.
   */
  static spv::Id LinearToPWLGamma(SPIRVBuilder& builder, spv::Id linear, bool linear_pre_saturated,
                                  spv::Id ext_inst_glsl_std_450, bool no_contraction);
  /**
   * Converts a color value clamped to [0, 31.875] to 7e3 float with zeros in bits 10:31,
   * rounding to nearest with ties up.
   *
   * @param f32_scalar Clamped 32 bit float scalar.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the 7e3 value as a uint.
   */
  static spv::Id PreClampedFloat32To7e3(SPIRVBuilder& builder, spv::Id f32_scalar,
                                        spv::Id ext_inst_glsl_std_450);
  /**
   * As PreClampedFloat32To7e3, but clamps the input to [0, 31.875] and takes a positive NaN as
   * 31.875.
   *
   * @param f32_scalar 32 bit float scalar.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the 7e3 value as a uint.
   */
  static spv::Id UnclampedFloat32To7e3(SPIRVBuilder& builder, spv::Id f32_scalar,
                                       spv::Id ext_inst_glsl_std_450);
  /**
   * Converts the 7e3 number in bits [f10_shift, f10_shift + 10) to a 32 bit float.
   *
   * @param f10_uint_scalar Uint scalar holding the 7e3 number.
   * @param f10_shift Bit offset of the 7e3 number.
   * @param result_as_uint True to return the float bits as a uint.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the converted value.
   */
  static spv::Id Float7e3To32(SPIRVBuilder& builder, spv::Id f10_uint_scalar, u32 f10_shift,
                              bool result_as_uint, spv::Id ext_inst_glsl_std_450);
  /**
   * Converts two Xenos float16 values of the extended range to float32 with integer operations.
   * Exponent 31 holds finite values, and denormals keep their values.
   *
   * @param packed_uint Uint holding x in the low half and y in the high half.
   * @return ID of the float2.
   */
  spv::Id Float16x2ExtendedRangeToFloat32x2(spv::Id packed_uint);
  /**
   * Converts a depth value clamped to [0, 2) to 20e4 float with zeros in bits 24:31, rounding to
   * nearest with ties up or towards zero.
   *
   * @param f32_scalar Clamped 32 bit float scalar.
   * @param round_half_up True to round to nearest with ties up, false to round towards zero.
   * @param remap_from_0_to_0_5 True when the input range 0...1 is pre remapped to 0...0.5.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the 20e4 value as a uint.
   */
  static spv::Id PreClampedDepthTo20e4(SPIRVBuilder& builder, spv::Id f32_scalar,
                                       bool round_half_up, bool remap_from_0_to_0_5,
                                       spv::Id ext_inst_glsl_std_450);
  /**
   * Converts the 20e4 number in bits [f24_shift, f24_shift + 24) to a 32 bit float.
   *
   * @param f24_uint_scalar Uint scalar holding the 20e4 number.
   * @param f24_shift Bit offset of the 20e4 number.
   * @param remap_to_0_to_0_5 True to remap the result range 0...1 to 0...0.5.
   * @param result_as_uint True to return the float bits as a uint.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the converted value.
   */
  static spv::Id Depth20e4To32(SPIRVBuilder& builder, spv::Id f24_uint_scalar, u32 f24_shift,
                               bool remap_to_0_to_0_5, bool result_as_uint,
                               spv::Id ext_inst_glsl_std_450);

 protected:
  void Reset() override;

  u32 GetModificationRegisterCount() const override;

  void StartTranslation() override;

  /**
   * The rectangle list fallback without geometry shaders runs the guest vertex shader three times,
   * once per source vertex, for each host strip vertex. Denormals flush to zero like the hardware.
   * Signed zero is preserved as it yields VFACE from ps_param_gen, and infinity as logarithm,
   * reciprocal and muls_prev2 treat it specially.
   */
  std::vector<u8> CompleteTranslation() override;

  void PostTranslation() override;

  void ProcessLabel(u32 cf_index) override;

  void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override;
  void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override;
  /**
   * The loop constant holds the count in bits 0:7 and the initial aL in bits 8:15, both unsigned.
   * The loop is skipped when the count is 0.
   */
  void ProcessLoopStartInstruction(const ParsedLoopStartInstruction& instr) override;
  /**
   * The signed value added to aL is in bits 16:23 of the loop constant. A predicated break is a
   * break if (loop_count == 0 || [!]p0).
   */
  void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) override;
  void ProcessCallInstruction(const ParsedCallInstruction& instr) override;
  void ProcessReturnInstruction(const ParsedReturnInstruction& instr) override;
  /** Creates the call stack variables of main on the first call or return. */
  void CreateCallStackVariables();
  void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override;
  void ProcessAllocInstruction(const ParsedAllocInstruction& instr, u8 export_em) override;

  /**
   * Vfetch_full computes `base + index * stride` in dwords for the following vfetch_mini. The base
   * is bits 2:31 of fetch constant word 0 and the endianness is bits 0:1 of word 1. The index is
   * converted as floor(index + 0.5). Words outside the buffer are not bound checked. The extended
   * range Xenos float16 is converted as GLSL float16. Signed normalized values map both -(2^(n-1))
   * and -(2^(n-1)-1) to -1.
   */
  void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& instr) override;
  /**
   * Floating point arithmetic carries the NoContraction decoration and outputs the Invariant one,
   * so results are identical across shaders for multipass rendering.
   *
   * @param memexport_em_potentially_written_before Bit mask of eM# elements possibly written.
   */
  void ProcessALUInstruction(const ParsedALUInstruction& instr,
                             u8 memexport_em_potentially_written_before) override;

 private:
  /**
   * Returns the mip level that the sampler reads for a base map fetch, when the instruction or the
   * fetch constant makes it one, and the given level otherwise. That is level 0 with a base
   * address, and the lowest level of the fetch constant, at least 1, without one.
   *
   * @param level An unsigned integer.
   */
  spv::Id SelectBaseMapLevel(const ParsedTextureFetchInstruction& instr, spv::Id level);

  struct TextureBinding {
    u32 fetch_constant;
    xenos::FetchOpDimension dimension;
    bool is_signed;

    spv::Id variable;
  };

  struct SamplerBinding {
    u32 fetch_constant;
    xenos::TextureFilter mag_filter;
    xenos::TextureFilter min_filter;
    xenos::TextureFilter mip_filter;
    xenos::AnisoFilter aniso_filter;

    spv::Id variable;
  };

  static spv::Id SPIRVSmearScalarResultOrConstant(SPIRVBuilder& builder, spv::Id scalar,
                                                  spv::Id vector_type);

  Modification GetSPIRVShaderModification() const {
    return Modification(GetCurrentTranslation().GetModification());
  }

  bool IsSPIRVVertexShader() const {
    return IsVertexShader() && !Shader::IsHostVertexShaderTypeDomain(
                                   GetSPIRVShaderModification().vertex.host_vertex_shader_type);
  }
  bool IsSPIRVTessEvalShader() const {
    return IsVertexShader() && Shader::IsHostVertexShaderTypeDomain(
                                   GetSPIRVShaderModification().vertex.host_vertex_shader_type);
  }
  bool IsSPIRVComputeShader() const {
    return IsVertexShader() && GetSPIRVShaderModification().vertex.host_vertex_shader_type ==
                                   Shader::HostVertexShaderType::kMemExportCompute;
  }
  bool IsSPIRVRectangleListVertexLoopEnabled() const {
    return IsSPIRVVertexShader() && GetSPIRVShaderModification().vertex.host_vertex_shader_type ==
                                        Shader::HostVertexShaderType::kRectangleListAsTriangleStrip;
  }

  bool IsExecutionModeEarlyFragmentTests() const {
    return IsPixelShader() &&
           GetSPIRVShaderModification().pixel.depth_stencil_mode ==
               Modification::DepthStencilMode::kEarlyHint &&
           !edram_fragment_shader_interlock_ && GetCurrentShader().IsImplicitEarlyZWriteAllowed();
  }
  bool IsWritingFloat24Depth() const {
    REX_ASSERT(IsPixelShader());
    if (edram_fragment_shader_interlock_) {
      return false;
    }
    Modification::DepthStencilMode depth_stencil_mode =
        GetSPIRVShaderModification().pixel.depth_stencil_mode;
    return depth_stencil_mode == Modification::DepthStencilMode::kFloat24Truncating ||
           depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding;
  }
  bool IsSampleRate() const {
    REX_ASSERT(IsPixelShader());
    return IsSampleRateShading(GetSPIRVShaderModification(), edram_fragment_shader_interlock_,
                               GetCurrentShader().IsDepthWritten());
  }

  u32 GetModificationInterpolatorMask() const {
    Modification modification = GetSPIRVShaderModification();
    return IsVertexShader() ? modification.vertex.interpolator_mask
                            : modification.pixel.interpolator_mask;
  }

  /**
   * Returns the interpolators the VS writes a copy of, or the PS reads a Flat copy of, after its
   * other interpolator locations.
   */
  u32 GetFlatInterpolatorCopyMask() const {
    Modification modification = GetSPIRVShaderModification();
    if (IsVertexShader()) {
      return (modification.vertex.flat_interpolator_copies && !IsSPIRVComputeShader())
                 ? features_.GetFlatInterpolatorCopyMask(modification.vertex.interpolator_mask)
                 : 0;
    }
    if (is_depth_only_fragment_shader_ ||
        !AreInterpolatorsFlat(modification, edram_fragment_shader_interlock_)) {
      return 0;
    }
    return features_.GetFlatInterpolatorCopyMask(modification.pixel.interpolator_mask);
  }

  /**
   * Returns the index of the interpolator that PsParamGen is written to, or UINT32_MAX when
   * PsParamGen need not be written.
   */
  u32 GetPSParamGenInterpolator() const;

  /** Starts a new block when the last instruction, such as OpBranch, terminated the current one. */
  void StartNewBlockIfTerminated();

  /**
   * For the memexport fallback each invocation processes one guest vertex index. The point size
   * output is a separate variable, as gl_PointSize depends on the
   * shaderTessellationAndGeometryPointSize feature and must be written greater than zero.
   */
  void StartVertexOrTessEvalShaderBeforeMain();
  /**
   * Initializes the point size negative so point sprite expansion uses the default size unless the
   * vertex shader overrides it, and the kill bits 0:30 to zero. General purpose registers are
   * zeroed as titles read registers they initialized only conditionally. Memory export is allowed
   * from only one host vertex per guest vertex, host vertex 0 for points and the rectangle loop
   * mode, and every host vertex except the synthetic fourth one otherwise. Rectangle lists consume
   * three guest vertices per primitive and the synthetic fourth host vertex is clamped to guest
   * vertex 2.
   */
  void StartVertexOrTessEvalShaderInMain();
  /**
   * Vertex killing in the AND mode uses a cull distance so the primitive is culled only if all
   * vertices request it, and in the OR mode sets W to NaN. Point sprite corners are emitted as top
   * left, bottom left, top right, bottom right.
   */
  void CompleteVertexOrTessEvalShaderInMain();
  /** Writes r2.x with Modification::gen_index_vtx from the uint vertex index before the base. */
  void StoreVertexGenIndex(spv::Id vertex_index);
  /** Clip distance of a culling distance with Modification::cull_distances_as_clip. */
  spv::Id MakeCullingDistanceAsClip(spv::Id is_outside);
  /** gl_PerVertex member and first component of the culling distances, or UINT32_MAX. */
  u32 GetOutputPerVertexMemberCullingDistance() const;
  u32 GetOutputCullingDistanceFirst() const;

  void StartFragmentShaderBeforeMain();
  /**
   * Pixel killing does not affect control flow, unlike OpKill, as on the Xenos, and keeps a single
   * critical section exit and return with fragment shader interlock. The rest of the shader is
   * skipped when the whole quad failed the depth and stencil test with no late writes pending,
   * detected from zero derivatives of the covered flag. gl_SampleMaskIn on Vulkan may omit the
   * coverage bits of other sample invocations, unlike Direct3D SV_Coverage, so the sample closest
   * to the half pixel offset is used.
   */
  void StartFragmentShaderInMain();
  /**
   * Without oDepth the guest [0, 1] depth is rebuilt from the host [0, 0.5] range by doubling
   * gl_FragCoord.z and saturating, and written depth is converted to float24 and back to host
   * [0, 0.5]. The alpha test comparison "always" passes even for NaN and "not equal" is true for
   * NaN. The exponent bias is applied after the alpha test and alpha to coverage, which need the
   * unbiased alpha. Guest MSAA samples map to Vulkan samples with 2x top and bottom as 1 and 0
   * (0 and 3 in the 4x fallback) and 4x TL, BL, TR, BR as TL, TR, BL, BR. Gamma conversion in the
   * host render target path happens before blending, while the Xenos converts after blending.
   */
  void CompleteFragmentShaderInMain();
  /** Emits draw_state::GetAlpha2Bit. */
  spv::Id EmitAlpha2Bit(bool is_cut, spv::Id alpha);
  /** Emits draw_state::GetAlphaSquare2Bit. */
  spv::Id EmitAlphaSquare2Bit(bool is_cut, spv::Id alpha);

  /**
   * Updates the current flow control condition at the start of exec and in jumps, closing the
   * previous conditionals when needed. Does not close the instruction level predicate conditional
   * when the condition is unchanged, so callers such as jumps must check separately.
   *
   * @param bool_constant_index Index of the bool constant for a bool conditional.
   * @param condition Condition the exec requires.
   */
  void UpdateExecConditionals(ParsedExecInstruction::Type type, u32 bool_constant_index,
                              bool condition);
  /**
   * Opens or reopens the predicate check conditional that a non control flow instruction is
   * emitted in.
   *
   * @param condition Predicate value the instruction requires.
   */
  void UpdateInstructionPredication(bool predicated, bool condition);
  /** Closes the instruction level predicate conditional so control flow code is not predicated. */
  void CloseInstructionPredication();
  /** Closes conditionals opened by exec and the instructions within it, but not by labels. */
  void CloseExecConditionals();

  spv::Id GetStorageAddressingIndex(InstructionStorageAddressingMode addressing_mode,
                                    u32 storage_index, bool is_float_constant = false);
  /** Loads the unswizzled operand without sign modifiers as float4. */
  spv::Id LoadOperandStorage(const InstructionOperand& operand);
  spv::Id ApplyOperandModifiers(spv::Id operand_value, const InstructionOperand& original_operand,
                                bool invert_negate = false, bool force_absolute = false);
  /**
   * Returns the requested components with the operand swizzle applied and without negation or
   * absolute value. The storage is float4 whatever the component count.
   *
   * @param operand_storage ID of the loaded float4 operand.
   * @param original_operand Operand providing the swizzle.
   * @param components Number of components to return.
   */
  spv::Id GetUnmodifiedOperandComponents(spv::Id operand_storage,
                                         const InstructionOperand& original_operand,
                                         u32 components);
  spv::Id GetOperandComponents(spv::Id operand_storage, const InstructionOperand& original_operand,
                               u32 components, bool invert_negate = false,
                               bool force_absolute = false) {
    return ApplyOperandModifiers(
        GetUnmodifiedOperandComponents(operand_storage, original_operand, components),
        original_operand, invert_negate, force_absolute);
  }
  /**
   * Writes the same ID to both outputs when the components are identical.
   *
   * @param operand_storage ID of the loaded float4 operand.
   * @param original_operand Operand providing the swizzle.
   * @param a_out Receives the first component.
   * @param b_out Receives the second component.
   * @param invert_negate True to invert the operand negation.
   * @param force_absolute True to apply the absolute value.
   */
  void GetOperandScalarXY(spv::Id operand_storage, const InstructionOperand& original_operand,
                          spv::Id& a_out, spv::Id& b_out, bool invert_negate = false,
                          bool force_absolute = false);
  /**
   * Returns the absolute value of the loaded operand, or the operand itself when absolute.
   *
   * @param operand_storage ID of the loaded float4 operand.
   * @param original_operand Operand providing the modifiers.
   */
  spv::Id GetAbsoluteOperand(spv::Id operand_storage, const InstructionOperand& original_operand);
  /**
   * Stores a value to the result. A point size is made non negative, since negative selects the
   * default size, and clamped like the R400 hardware, as a signed 32 bit integer with -NaN and
   * -Infinity...-0 mapping to the minimum and +NaN to the maximum.
   *
   * @param value Float vector or scalar for the used components, or spv::NoResult for no store.
   * @param can_store_memexport_address Whether an eA write is stored.
   */
  void StoreResult(const InstructionResult& result, spv::Id value,
                   bool can_store_memexport_address = false);

  /**
   * Shader Model 3 multiplication yields +0 for +-0 or denormal times anything. Replaces the value
   * with +0 when the minimum of the operands is 0.
   *
   * @param value Product to replace when needed.
   * @param operand_0_abs Absolute value of the first operand, see GetAbsoluteOperand.
   * @param operand_1_abs Absolute value of the second operand.
   * @return ID of the product, or +0 when an operand is 0.
   */
  spv::Id ZeroIfAnyOperandIsZero(spv::Id value, spv::Id operand_0_abs, spv::Id operand_1_abs);

  /** Emits the shared ALU code steps, see alu_precision_code.h. */
  class ALUCodeEmitter;
  /**
   * Guest ALU sums and products of floats or float vectors. Where UsesExactMath is true,
   * they are cut toward zero as the console does, with the steps of alu_precision_code.h, else they
   * are the host's.
   */
  spv::Id ALUAdd(spv::Id a, spv::Id b);
  spv::Id ALUSubtract(spv::Id a, spv::Id b);
  spv::Id ALUMultiply(spv::Id a, spv::Id b);
  /** Only where UsesExactMath is true. */
  spv::Id ALUMultiplyAdd(spv::Id a, spv::Id b, spv::Id c);
  /** True when the math accuracy of the stage is kExact. */
  bool UsesExactMath() const {
    return (IsVertexShader() ? vertex_math_ : pixel_math_) == MathAccuracy::kExact;
  }
  /**
   * Returns the value a compare reads for a float or a float vector. Where UsesExactMath is
   * true, a denormal reads as a zero of its sign, as on the console, with the steps of
   * alu_flush_code.h. A constant is returned unchanged.
   */
  spv::Id ALUFlushCompareOperand(spv::Id value);
  /** Compares floats or float vectors with a float comparison op on the flushed operands. */
  spv::Id ALUCompare(spv::Op op, spv::Id a, spv::Id b);
  /**
   * Conditionally discards the current fragment and changes the build point. Outstanding memory
   * exports are performed first.
   *
   * @param condition Bool ID that is true when the fragment is discarded.
   * @param memexport_em_potentially_written_before Bit mask of eM# elements possibly written.
   */
  void KillPixel(spv::Id condition, u8 memexport_em_potentially_written_before);
  /**
   * Returns a float vector of rex::BitCount(result.GetUsedResultComponents()) components or a
   * single float for a reduction instruction, or spv::NoResult when there is nothing to store. The
   * result is a SPIR-V ID.
   *
   * Max and min follow Shader Model 3 NaN behavior (`a op b ? a : b`), unlike SPIR-V FMax and FMin
   * that are undefined for NaN and NMax and NMin that return the non NaN operand. Max4 uses NMax.
   * Cube takes operands[0] as .z_xy and returns the T coordinate, S coordinate, 2 * major axis and
   * face ID. For major axis Z, tc = -y, `sc = z < 0 ? -x : x` and `id = z < 0 ? 5 : 4`. For Y,
   * sc = x, `tc = y < 0 ? -z : z` and `id = y < 0 ? 3 : 2`. For X, tc = -y,
   * `sc = x < 0 ? z : -z` and `id = x < 0 ? 1 : 0`. The setp push opcodes set
   * p0 = src0.w == 0 && src1.w op 0 and return `(src0.x == 0 && src1.x op 0) ? 0 : src0.x + 1`.
   * Dst returns x = 1, y = src0.y * src1.y, z = src0.z and w = src1.w. Maxa sets
   * a0 = (int)clamp(floor(src0.w + 0.5), -256, 255).
   *
   * @param memexport_em_potentially_written_before Bit mask of eM# elements possibly written.
   * @param predicate_written Set when the operation writes the predicate.
   */
  spv::Id ProcessVectorALUOperation(const ParsedALUInstruction& instr,
                                    u8 memexport_em_potentially_written_before,
                                    bool& predicate_written);
  /**
   * Where UsesExactMath is true, rounds a finite result of a host approximation to fewer
   * mantissa bits. The exact precision and midpoint rounding of Xenos are not known.
   *
   * @param value The float result.
   * @param mantissa_bits The mantissa bits to keep, 1 to 22.
   * @return The rounded result, with infinity, NaN and signed zero unchanged, or value where
   *     UsesExactMath is false.
   */
  spv::Id ReduceFloatPrecision(spv::Id value, u32 mantissa_bits);
  /**
   * Returns the float to write to the previous scalar register and the destination, or
   * spv::NoResult when it is ps itself in the retain_prev case. The result is a SPIR-V ID.
   *
   * Max and min use the Shader Model 3 NaN behavior as in the vector operations. Maxas sets
   * a0 = (int)clamp(floor(src0.a + 0.5), -256, 255) and maxasf uses floor(src0.a). Muls_prev2
   * multiplies src0.a by ps only when ps is finite and not -FLT_MAX, src0.b is finite and
   * src0.b > 0, otherwise it returns -FLT_MAX.
   *
   * @param memexport_em_potentially_written_before Bit mask of eM# elements possibly written.
   * @param predicate_written Set when the operation writes the predicate.
   */
  spv::Id ProcessScalarALUOperation(const ParsedALUInstruction& instr,
                                    u8 memexport_em_potentially_written_before,
                                    bool& predicate_written);

  spv::Id EndianSwap32Uint(spv::Id value, spv::Id endian);
  spv::Id EndianSwap128Uint4(spv::Id value, spv::Id endian);

  /**
   * Loads a uint32 from shared memory, zero when out of bounds. With multiple bindings the binding
   * is chosen without indexing the array by a variable, as that needs non uniform storage buffer
   * indexing. The binding split is by log2(512 MB) = 29 in bytes, addressing in dwords.
   *
   * @param address_dwords_int Signed int address in dwords.
   */
  spv::Id LoadUint32FromSharedMemory(spv::Id address_dwords_int);
  /**
   * @param address_dwords_int Signed int address in dwords.
   * @param replace_mask Bits to replace via OpAtomicAnd and OpAtomicOr, other bits of value are
   * ignored.
   */
  void StoreUint32ToSharedMemory(spv::Id value, spv::Id address_dwords_int,
                                 spv::Id replace_mask = spv::NoResult);

  bool IsMemExportSupported() const {
    if (IsPixelShader()) {
      return features_.fragment_stores_and_atomics;
    }
    return features_.vertex_pipeline_stores_and_atomics || IsSPIRVComputeShader();
  }

  bool IsMemoryExportUsed() const {
    return GetCurrentShader().GetMemExportEMWritten() && IsMemExportSupported();
  }

  /**
   * Emits the memory export writes for the written eM# elements. Writes only when the address in
   * eA has sign and exponent bits 0x1 and 0x96 (an index within the mantissa bits) and the index
   * stays inside the 23 bit limited stream. The stream base is converted from dwords to bytes by a
   * left shift of 2 that discards the upper bits. Color format packing follows the Direct3D
   * conversion rules, rounding by adding plus or minus 0.5 before truncation, and requires widths
   * without holes that add up to the texel size of 8, 16 or 32 bits and are at most 23 bits so
   * max + 0.5 is exact.
   */
  void ExportToMemory(u8 export_em);

  /**
   * Converts piecewise linear gamma to linear. The source may be a float scalar or vector.
   *
   * @param gamma_pre_saturated True when the gamma value is already saturated.
   */
  spv::Id PWLGammaToLinear(spv::Id gamma, bool gamma_pre_saturated);

  /**
   * Binds 1D and 2D textures, including stacked ones, as 2D arrays.
   *
   * @param is_signed True for the signed texture version.
   */
  size_t FindOrAddTextureBinding(u32 fetch_constant, xenos::FetchOpDimension dimension,
                                 bool is_signed);
  /**
   * Sampler binding indices are assigned after all textures are added, as samplers follow images in
   * the descriptor set.
   */
  size_t FindOrAddSamplerBinding(u32 fetch_constant, xenos::TextureFilter mag_filter,
                                 xenos::TextureFilter min_filter, xenos::TextureFilter mip_filter,
                                 xenos::AnisoFilter aniso_filter);
  /**
   * Samples with texture_parameters set up except for sampler.
   *
   * @param texture_parameters Sampling parameters, with the sampler left unset.
   * @param image_unsigned Unsigned texture ID.
   * @param image_signed Signed texture ID.
   * @param sampler Sampler ID.
   * @param is_any_unsigned Bool ID that is true when any component is unsigned.
   * @param is_any_signed Bool ID that is true when any component is signed.
   * @param result_unsigned_out Receives the unsigned sample.
   * @param result_signed_out Receives the signed sample.
   */
  void SampleTexture(spv::Builder::TextureParameters& texture_parameters,
                     spv::ImageOperandsMask image_operands_mask, spv::Id image_unsigned,
                     spv::Id image_signed, spv::Id sampler, spv::Id is_any_unsigned,
                     spv::Id is_any_signed, spv::Id& result_unsigned_out,
                     spv::Id& result_signed_out);
  /**
   * Returns the LOD queried with texture_parameters set up except for the sampler. The result is a
   * SPIR-V ID.
   *
   * @param texture_parameters Sampling parameters, with the sampler left unset.
   * @param image_unsigned Unsigned texture ID.
   * @param image_signed Signed texture ID.
   * @param sampler Sampler ID.
   * @param is_all_signed Bool ID that is true when all components are signed.
   */
  spv::Id QueryTextureLOD(spv::Builder::TextureParameters& texture_parameters,
                          spv::Id image_unsigned, spv::Id image_signed, spv::Id sampler,
                          spv::Id is_all_signed);
  /** A face of a cube map in the cube space, where the faces are 1 from the center. */
  struct CubeFace {
    spv::Id s_axis;
    spv::Id t_axis;
    spv::Id major_axis;
    /** The coordinates along the axes from -1 to 1. */
    spv::Id s;
    spv::Id t;
    spv::Id direction;
  };
  /**
   * Returns the coordinate of one axis of a cube fetch with HasFaceOffset, 0 to 1 on the face.
   *
   * @param face_coordinate The coordinate from 1 to 2 without the offset.
   * @param offset The offset over the size.
   * @param offset_coordinate The coordinate from 0 to 1 with the offset.
   * @param counts_texels Whether the axis counts texels, or spv::NoResult for a normalized fetch.
   */
  spv::Id GetOffsetFaceCoordinate(spv::Id face_coordinate, spv::Id offset,
                                  spv::Id offset_coordinate, spv::Id counts_texels,
                                  bool coordinate_snap);
  /** Returns the face from its coordinates from 0 to 1 and its index as floats. */
  CubeFace GetCubeFace(const spv::Id (&coordinates)[3]);
  /**
   * Returns the float2 ID of the gradient of the coordinates from 0 to 1 in the plane of a face
   * from the float3 gradient of the direction, which may lead to another face.
   */
  spv::Id GetCubeFaceGradient(const CubeFace& face, spv::Id direction_gradient);
  /**
   * Returns the float ID of the LOD of gradients without anisotropy, with the size in texels in the
   * components of the type of the gradients.
   */
  spv::Id GetIsotropicLOD(spv::Id type_gradient, spv::Id gradient_h, spv::Id gradient_v,
                          spv::Id texel_scale);
  /**
   * Decodes an unsigned-biased component of a fetch, as DecodeTextureUnsignedBiased.
   *
   * @param conversion_bits The fetch constant's GetTextureConversionBits.
   * @param point_sampled Point mag and min filters in the instruction.
   */
  spv::Id DecodeTextureUnsignedBiased(spv::Id value, spv::Id conversion_bits, u32 component,
                                      bool point_sampled);
  /**
   * Calculates the getWeights results of axes of a fetch with the integer steps of
   * fetch::TexelCoordinateCodeEmitter.
   *
   * @param axes The axes to calculate, bits 0 to 2 for X to Z, none with IsWeightAlwaysZero.
   * @param result Receives the results of the axes. The other components are unchanged.
   */
  void LoadTextureWeights(const ParsedTextureFetchInstruction& instr, u32 axes,
                          spv::Id (&result)[4]);
  /** Converts a component of a fetch, as gpu::ConvertTextureGamma. */
  spv::Id ConvertTextureGamma(spv::Id value, spv::Id is_point_sampled);
  /**
   * Converts the result components of a fetch after the signs, as ConvertTextureFraction and
   * ConvertTextureInteger. With a fast texture_fetch a fraction is clamped to -1 and not rounded.
   *
   * @param conversion_bits The fetch constant's GetTextureConversionBits.
   * @param result_components The components of result to replace.
   */
  void ConvertTextureFixedPoint(spv::Id conversion_bits, spv::Id is_point_sampled,
                                bool point_sampling_possible, u32 result_components,
                                spv::Id (&result)[4]);

  spv::Id LoadMSAASamplesFromFlags();
  /** Reports whether the modification has no depth and stencil test. */
  bool FSIIsDepthStencilOff() const {
    REX_ASSERT(edram_fragment_shader_interlock_);
    return GetSPIRVShaderModification().pixel_interlock.depth_stencil_off != 0;
  }
  /** The guest sample count built into an interlock pixel shader, if any. */
  std::optional<xenos::MSAASamples> FSIBakedMSAASamples() const {
    if (!edram_fragment_shader_interlock_ || !IsPixelShader()) {
      return std::nullopt;
    }
    return DecodeInterlockMSAASamples(GetSPIRVShaderModification().pixel_interlock.msaa_samples);
  }
  /** Reports whether the modification leaves the render target blending out. */
  bool FSIIsRTBlendingOff() const {
    REX_ASSERT(edram_fragment_shader_interlock_);
    return GetSPIRVShaderModification().pixel_interlock.no_rt_blending != 0;
  }
  /** Whether the interlock blends and stores the alpha of the format as the console does. */
  bool FSIIsAlpha2Bit(xenos::ColorRenderTargetFormat format) const {
    REX_ASSERT(edram_fragment_shader_interlock_);
    return draw_state::IsAlpha2BitFormat(format) &&
           GetSPIRVShaderModification().pixel_interlock.alpha_2bit != 0;
  }
  /** The format built into an interlock pixel shader for a render target it writes, if any. */
  std::optional<xenos::ColorRenderTargetFormat> FSIBakedRTFormat(u32 rt) const {
    if (!edram_fragment_shader_interlock_ || !IsPixelShader() || rt >= 3 ||
        !(GetCurrentShader().GetWritesColorTargets() & (UINT32_C(1) << rt))) {
      return std::nullopt;
    }
    const Modification::PixelShaderInterlockModification modification =
        GetSPIRVShaderModification().pixel_interlock;
    if (!modification.rt_formats_baked) {
      return std::nullopt;
    }
    const u32 formats[] = {modification.rt0_format, modification.rt1_format,
                           modification.rt2_format};
    return static_cast<xenos::ColorRenderTargetFormat>(formats[rt]);
  }
  /** The number of samples that per sample code handles. */
  u32 FSISampleLoopCount() const {
    std::optional<xenos::MSAASamples> msaa_samples = FSIBakedMSAASamples();
    return msaa_samples ? UINT32_C(1) << std::to_underlying(*msaa_samples) : 4;
  }
  /** Returns the uint ID of the guest sample count, a constant when it is built in. */
  spv::Id FSIMSAASamples() {
    std::optional<xenos::MSAASamples> msaa_samples = FSIBakedMSAASamples();
    return msaa_samples ? builder_->makeUintConstant(std::to_underlying(*msaa_samples))
                        : LoadMSAASamplesFromFlags();
  }
  /** Reports whether the depth and stencil test runs early. */
  bool FSIIsDepthStencilEarly() const {
    REX_ASSERT(edram_fragment_shader_interlock_);
    return !is_depth_only_fragment_shader_ && !GetCurrentShader().IsDepthWritten() &&
           !GetCurrentShader().GetMemExportEMWritten() && !FSIIsDepthStencilOff();
  }
  /**
   * Returns whether the alpha passes the xenos::CompareFunction, not kAlways, against the
   * reference. As on the console, denormals are not flushed, and of two different negative numbers,
   * the alpha is always the lesser one.
   */
  spv::Id AlphaTest(spv::Id function, spv::Id alpha, spv::Id reference);

  /**
   * On the Xenos 2x MSAA doubles the storage height and 4x MSAA doubles the storage width. Vulkan
   * 2x samples are bottom, top and 4x samples are TL, TR, BL, BR, remapped to T, B for 2x and to
   * TL, BL, TR, BR for 4x. 2x corresponds to Vulkan samples 1, 0 with native 2x MSAA and 0, 3 with
   * 2x as 4x, and 4x corresponds to 0, 2, 1, 3.
   */
  void FSILoadSampleMask(spv::Id msaa_samples);
  /**
   * A 32bpp tile is 80x16 samples in 2 half tiles of 40x16 and a 64bpp tile is 40x16. Depth and
   * stencil place samples 40...79 in the first half tile and 0...39 in the second, flipped
   * compared to color. Addresses wrap modulo the EDRAM size.
   */
  void FSILoadEDRAMOffsets(spv::Id msaa_samples);
  /**
   * The address must be a signed int.
   *
   * @param sample_0_address Signed int address of sample 0.
   * @param is_64bpp Bool for a 64bpp render target, or spv::NoResult for 32bpp.
   */
  spv::Id FSIAddSampleOffset(spv::Id sample_0_address, u32 sample_index,
                             spv::Id is_64bpp = spv::NoResult);
  /**
   * Updates main_fsi_sample_mask_. The early test takes the derivatives of the fragment depth
   * itself, so it needs uniform control flow. The late test may run in non-uniform control flow
   * and uses the depth and derivatives taken by FSILoadLateDepthAndSlope.
   *
   * Per sample depths are computed manually since interpolateAtSample(gl_FragCoord) is invalid in
   * GLSL. The polygon offset is applied at the center without clamping so that derivatives scaled
   * by the sample locations added afterwards stay linear. The new depth is converted to 24 bit
   * rounding to nearest even. Stencil increment and decrement with wrap ignore the upper old
   * depth bits. Sample positions are the center for no MSAA, top left for native 2x, 2x as 4x and
   * 4x, and for guest 2x the bottom right, for guest 4x the bottom left.
   *
   * @param msaa_samples Uint ID of the MSAA sample count.
   * @param sample_mask_potentially_narrowed_previously True when the sample mask may be narrowed.
   */
  void FSIDepthStencilTest(spv::Id msaa_samples, bool sample_mask_potentially_narrowed_previously);
  /**
   * For a late depth and stencil test of the raster depth, takes the depth and its derivatives at
   * the start of the shader, before the branches on kill and the sample mask.
   */
  void FSILoadLateDepthAndSlope();
  /**
   * Returns the first and second 32 bits as two uints. NaN is flushed to 0 rather than the minimum
   * value, and the extended range Xenos float16 is unsupported.
   *
   * @param format_with_flags Uint ID of the color format with flags.
   * @param format The known format, to emit only its code, or empty to switch on the flags.
   * @param is_blended Whether the color is the result of a blend.
   */
  std::array<spv::Id, 2> FSIClampAndPackColor(spv::Id color_float4, spv::Id format_with_flags,
                                              std::optional<xenos::ColorRenderTargetFormat> format,
                                              bool is_blended);
  /** As FSIClampAndPackColor, the other way. */
  std::array<spv::Id, 4> FSIUnpackColor(
      std::array<spv::Id, 2> color_packed, spv::Id format_with_flags,
      std::optional<xenos::ColorRenderTargetFormat> format = std::nullopt);
  /**
   * The bounds must have the same component count as the color or alpha.
   *
   * @param is_fixed_point Bool ID that is true for a fixed point format.
   * @param min_value Lower bound.
   * @param max_value Upper bound.
   * @return ID of the flushed and clamped value.
   */
  spv::Id FSIFlushNaNAndClampForBlending(spv::Id color_or_alpha, spv::Id is_fixed_point,
                                         spv::Id min_value, spv::Id max_value);
  /**
   * A zero factor is excluded from the multiplication so infinity and NaN do not take part.
   *
   * @param value Color to scale.
   * @param is_fixed_point Bool ID that is true for a fixed point format.
   * @param clamp_min_value Lower clamp bound.
   * @param clamp_max_value Upper clamp bound.
   * @param factor Blend factor.
   * @param constant_color Blend constant color.
   * @param constant_alpha Blend constant alpha.
   * @return ID of the scaled color.
   */
  spv::Id FSIApplyColorBlendFactor(spv::Id value, spv::Id is_fixed_point, spv::Id clamp_min_value,
                                   spv::Id clamp_max_value, spv::Id factor, spv::Id source_color,
                                   spv::Id source_alpha, spv::Id dest_color, spv::Id dest_alpha,
                                   spv::Id constant_color, spv::Id constant_alpha);
  /**
   * A zero factor is excluded from the multiplication so infinity and NaN do not take part.
   *
   * @param value Alpha to scale.
   * @param is_fixed_point Bool ID that is true for a fixed point format.
   * @param clamp_min_value Lower clamp bound.
   * @param clamp_max_value Upper clamp bound.
   * @param factor Blend factor.
   * @param constant_alpha Blend constant alpha.
   * @return ID of the scaled alpha.
   */
  spv::Id FSIApplyAlphaBlendFactor(spv::Id value, spv::Id is_fixed_point, spv::Id clamp_min_value,
                                   spv::Id clamp_max_value, spv::Id factor, spv::Id source_alpha,
                                   spv::Id dest_alpha, spv::Id constant_alpha);
  /**
   * Blends the alpha when source_color_clamped, dest_color and constant_color_clamped are
   * spv::NoResult, otherwise the color. The result is unclamped, color packing clamps it.
   *
   * @param is_fixed_point Bool ID that is true for a fixed point format.
   * @param clamp_min_value Lower clamp bound.
   * @param clamp_max_value Upper clamp bound.
   * @param constant_color_clamped Clamped blend constant color.
   * @param constant_alpha_clamped Clamped blend constant alpha.
   * @param equation Blend equation.
   * @param source_factor Source blend factor.
   * @param dest_factor Destination blend factor.
   * @return ID of the unclamped blend result.
   */
  spv::Id FSIBlendColorOrAlphaWithUnclampedResult(
      spv::Id is_fixed_point, spv::Id clamp_min_value, spv::Id clamp_max_value,
      spv::Id source_color_clamped, spv::Id source_alpha_clamped, spv::Id dest_color,
      spv::Id dest_alpha, spv::Id constant_color_clamped, spv::Id constant_alpha_clamped,
      spv::Id equation, spv::Id source_factor, spv::Id dest_factor);

  Features features_;
  bool native_2x_msaa_with_attachments_;
  bool native_2x_msaa_no_attachments_;

  /**
   * Interlock begin and end must be called only on the outermost control flow level of main, with
   * no return before either, matching the OpenGL fragment shader interlock limits.
   */
  bool edram_fragment_shader_interlock_;
  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;

  bool is_depth_only_fragment_shader_ = false;

  std::unique_ptr<SPIRVBuilder> builder_;

  std::vector<spv::Id> id_vector_temp_;
  std::vector<spv::Id> id_vector_inner_temp_;
  std::vector<unsigned int> uint_vector_temp_;
  std::vector<unsigned int> uint_vector_inner_temp_;

  spv::Id ext_inst_glsl_std_450_;

  spv::Id type_void_;

  union {
    struct {
      spv::Id type_bool;
      spv::Id type_bool2;
      spv::Id type_bool3;
      spv::Id type_bool4;
    };
    spv::Id type_bool_vectors[4];
  };
  union {
    struct {
      spv::Id type_int;
      spv::Id type_int2;
      spv::Id type_int3;
      spv::Id type_int4;
    };
    spv::Id type_int_vectors[4];
  };
  union {
    struct {
      spv::Id type_uint;
      spv::Id type_uint2;
      spv::Id type_uint3;
      spv::Id type_uint4;
    };
    spv::Id type_uint_vectors[4];
  };
  union {
    struct {
      spv::Id type_float;
      spv::Id type_float2;
      spv::Id type_float3;
      spv::Id type_float4;
    };
    spv::Id type_float_vectors[4];
  };

  spv::Id const_int_0_;
  spv::Id const_int4_0_;
  spv::Id const_uint_0_;
  spv::Id const_uint4_0_;
  union {
    struct {
      spv::Id const_float_0;
      spv::Id const_float2_0;
      spv::Id const_float3_0;
      spv::Id const_float4_0;
    };
    spv::Id const_float_vectors_0[4];
  };
  union {
    struct {
      spv::Id const_float_1;
      spv::Id const_float2_1;
      spv::Id const_float3_1;
      spv::Id const_float4_1;
    };
    spv::Id const_float_vectors_1[4];
  };
  spv::Id const_float2_0_1_;

  enum SystemConstantIndex : u8 {
    kSystemConstantFlags,
    kSystemConstantVertexIndexLoadAddress,
    kSystemConstantVertexIndexEndian,
    kSystemConstantLineLoopClosingIndex,
    kSystemConstantVertexBaseIndex,
    kSystemConstantVertexIndexReset,
    kSystemConstantComputeMemExportVertexCount,
    kSystemConstantUserClipPlanes,
    kSystemConstantVertexIndexMin,
    kSystemConstantVertexIndexMax,
    kSystemConstantNDCScale,
    kSystemConstantPointVertexDiameterMin,
    kSystemConstantNDCOffset,
    kSystemConstantPointVertexDiameterMax,
    kSystemConstantPointConstantDiameter,
    kSystemConstantPointScreenDiameterToNDCRadius,
    kSystemConstantTexturesResolutionScaled,
    kSystemConstantInterpolatorsFlat,
    kSystemConstantTextureSwizzledSigns,
    kSystemConstantTextureSwizzles,
    kSystemConstantAlphaTestReference,
    kSystemConstantAlphaToMask,
    kSystemConstantEDRAM32bppTilePitchDwordsScaled,
    kSystemConstantEDRAMDepthBaseDwordsScaled,
    kSystemConstantColorExpBias,
    kSystemConstantEDRAMPolyOffsetFrontScale,
    kSystemConstantEDRAMPolyOffsetBackScale,
    kSystemConstantEDRAMPolyOffsetFrontOffset,
    kSystemConstantEDRAMPolyOffsetBackOffset,
    kSystemConstantEDRAMStencilFront,
    kSystemConstantEDRAMStencilBack,
    kSystemConstantEDRAMRTBaseDwordsScaled,
    kSystemConstantEDRAMRTFormatFlags,
    kSystemConstantEDRAMRTBlendFactorsOps,
    // Accessed as float4[2], not float2[4], due to std140 array stride alignment.
    kSystemConstantEDRAMRTKeepMask,
    kSystemConstantEDRAMRTClamp,
    kSystemConstantEDRAMBlendConstant,
    kSystemConstantTextureConversionBits,
    kSystemConstantTextureLayerBorderColors,
  };
  spv::Id uniform_system_constants_;
  spv::Id uniform_float_constants_;
  spv::Id uniform_bool_loop_constants_;
  spv::Id uniform_fetch_constants_;

  spv::Id buffers_shared_memory_;
  spv::Id buffer_edram_;

  /**
   * Separate images and samplers, as maxPerStageDescriptorSamplers is often lower than
   * maxPerStageDescriptorSampledImages.
   */
  std::vector<TextureBinding> texture_bindings_;
  /** The fetch constants that a texture fetch of the shader filters, see IsFilteringForced. */
  u32 forced_filtering_texture_mask_;
  /** The fetch constants that a texture fetch of the shader reads with the base map mip filter. */
  u32 base_map_fetch_texture_mask_;
  std::vector<SamplerBinding> sampler_bindings_;

  /** int for VS as VS, uint3 for VS as compute (kMemExportCompute). */
  spv::Id input_vertex_index_;
  /** int, VS as TES only. */
  spv::Id input_primitive_id_;
  /** float3, VS as TES only. */
  spv::Id input_tess_coord_;
  /** patch float4, VS as TES only. */
  spv::Id input_patch_control_point_indices_;
  /** float2, PS only when needed. */
  spv::Id input_point_coordinates_;
  /** float4, PS only when needed. */
  spv::Id input_fragment_coordinates_;
  /** bool, PS only when needed. */
  spv::Id input_front_facing_;
  /** int, PS only when needed. */
  spv::Id input_sample_id_;
  /** int[1], PS only when needed. */
  spv::Id input_sample_mask_;

  /**
   * float4 indexed by the guest interpolator index, spv::NoResult for unneeded ones. Adreno
   * requires separate variables in both stages, including the geometry shader, because it does not
   * link consecutive locations as array elements.
   */
  std::array<spv::Id, xenos::kMaxInterpolators> input_output_interpolators_;
  /** float4 copies of the interpolators in GetFlatInterpolatorCopyMask, Flat in the PS. */
  std::array<spv::Id, xenos::kMaxInterpolators> input_output_interpolators_flat_;

  /** float2, VS kPointListAsTriangleStrip only when the PS needs it. */
  spv::Id output_point_coordinates_;
  /** float, VS only when needed. */
  spv::Id output_point_size_;

  enum OutputPerVertexMember : u8 {
    kOutputPerVertexMemberPosition,
    kOutputPerVertexMemberClipDistance,
    kOutputPerVertexMemberCullDistance,
    kOutputPerVertexMemberCountMax,
  };
  u32 output_per_vertex_member_count_;
  u32 output_per_vertex_member_clip_distance_;
  u32 output_per_vertex_member_cull_distance_;
  spv::Id type_output_per_vertex_;
  spv::Id output_per_vertex_;

  /**
   * Variables in main with fragment shader interlock, framebuffer color attachment outputs
   * otherwise.
   */
  std::array<spv::Id, xenos::kMaxColorRenderTargets> output_or_var_fragment_data_;
  /** Host render targets only: RT0's index 1 output for dual-source blending. */
  spv::Id output_fragment_data_rt0_blend_source_;
  /** float, host render targets only when needed. */
  spv::Id output_fragment_depth_;
  /** int[1], host render targets only when needed. */
  spv::Id output_fragment_sample_mask_;

  std::vector<spv::Id> main_interface_;
  spv::Function* function_main_;
  spv::Id main_system_constant_flags_;
  spv::Id var_main_predicate_;
  spv::Id var_main_loop_count_;
  spv::Id var_main_loop_address_;
  /** int4 return addresses of the calls in progress, created by the first call or return. */
  spv::Id var_main_call_return_addresses_;
  /** int count of the calls in progress, up to 4, created with the return addresses. */
  spv::Id var_main_call_depth_;
  spv::Id var_main_address_register_;
  /** The a0 from before the current instruction if its scalar operation needs it, or NoResult. */
  spv::Id previous_address_register_ = spv::NoResult;
  spv::Id var_main_previous_scalar_;
  /** int, `base + index * stride` in dwords from the last vfetch_full, needed by vfetch_mini. */
  spv::Id var_main_vfetch_address_;
  spv::Id var_main_tfetch_lod_;
  spv::Id var_main_tfetch_gradients_h_;
  spv::Id var_main_tfetch_gradients_v_;
  spv::Id var_main_registers_;
  /** Set by SetScaledTextureOffsets. */
  bool scaled_texture_offsets_ = true;
  /** Set by SetVertexMath. */
  MathAccuracy vertex_math_ = MathAccuracy::kFast;
  /** Set by SetPixelMath. */
  MathAccuracy pixel_math_ = MathAccuracy::kFast;
  /** Set by SetTextureFetch. */
  MathAccuracy texture_fetch_ = MathAccuracy::kFast;
  spv::Id var_main_memexport_address_;
  spv::Id var_main_memexport_data_[xenos::ucode::kMaxMemExportElementCount];
  /** uint bit field of the eM# elements written by the invocation since the last memory write. */
  spv::Id var_main_memexport_data_written_;
  /**
   * bool, whether memory export is allowed in the current execution of the translated code. It is
   * disabled in some invocations when the shader runs several times for the same guest vertex or
   * pixel.
   */
  spv::Id main_memexport_allowed_;
  /** uint, VS rectangle list fallback only. */
  spv::Id var_main_rectangle_guest_vertex_index_;
  /**
   * float4[3] gl_Position, VS rectangle list fallback only. Not the gl_PerVertex block type, whose
   * BuiltIn member decorations are valid only for Input and Output variables.
   */
  spv::Id var_main_rectangle_per_vertex_;
  /** One per user clip plane plus one cull distance for vertex killing. */
  static constexpr size_t kMaxRectanglePerVertexDistances = 8;
  /**
   * float[3] per clip and cull distance, VS rectangle list fallback only. Kept separate from
   * float[3][count] so the ArrayStride decorated gl_PerVertex member type stays out of Function
   * storage.
   */
  std::array<spv::Id, kMaxRectanglePerVertexDistances> var_main_rectangle_clip_distances_;
  std::array<spv::Id, kMaxRectanglePerVertexDistances> var_main_rectangle_cull_distances_;
  /** float4[3] per used interpolator, VS rectangle list fallback only. */
  std::array<spv::Id, xenos::kMaxInterpolators> var_main_rectangle_interpolators_;
  /** float3 special exports, VS only. */
  spv::Id var_main_point_size_edge_flag_kill_vertex_;
  /** bool, PS only when needed. */
  spv::Id var_main_kill_pixel_;
  /** float, PS with fragment shader interlock and depth export. */
  spv::Id var_main_fragment_depth_;
  /**
   * uint, PS writing color render targets with fragment shader interlock only. Tracks which color
   * buffers were written, since Direct3D 9 exports no unwritten color register.
   */
  spv::Id var_main_fsi_color_written_;
  /**
   * Loaded by FSILoadSampleMask, modifiable only on the outermost control flow level of main.
   * Bits 0:3 are the per sample coverage at the current stage, affected by gl_SampleMaskIn, early
   * or late depth and stencil, and alpha to coverage. Bits 4:7 are the depth write deferred mask
   * for samples whose early depth and stencil result must be written after the shader. Early
   * rejection of the pixel is possible when bits 0:3 and 4:7 are both zero.
   */
  spv::Id main_fsi_sample_mask_;
  /** Loaded by FSILoadEDRAMOffsets, including the depth render target base. */
  spv::Id main_fsi_address_depth_;
  /** Excludes the render target base. */
  spv::Id main_fsi_offset_32bpp_;
  spv::Id main_fsi_offset_64bpp_;
  /**
   * Loaded by FSIDepthStencilTest for early depth and stencil, the values to write at the end of
   * the shader for samples in main_fsi_sample_mask_ not discarded after the early test.
   */
  std::array<spv::Id, 4> main_fsi_late_write_depth_stencil_;
  /**
   * Float raster depth and its coarse x and y derivatives for the late depth and stencil test,
   * taken at the start of the shader in uniform control flow, or spv::NoResult when unused.
   */
  spv::Id main_fsi_late_depth_unbiased_;
  std::array<spv::Id, 2> main_fsi_late_depth_dxy_;
  spv::Block* main_fsi_early_depth_stencil_execute_quad_merge_;
  spv::Block* main_loop_header_;
  spv::Block* main_loop_continue_;
  /**
   * Block where loop body exits converge before per iteration finalization in the rectangle list
   * vertex fallback, otherwise the loop merge too.
   */
  spv::Block* main_loop_merge_;
  /** Loop merge for the rectangle list vertex fallback, otherwise the same as main_loop_merge_. */
  spv::Block* main_loop_exit_;
  spv::Id main_loop_pc_next_;
  spv::Block* main_switch_header_;
  std::unique_ptr<spv::Instruction> main_switch_op_;
  spv::Block* main_switch_merge_;
  std::vector<spv::Id> main_switch_next_pc_phi_operands_;

  /** Block after the open exec conditional, not yet added to the function. */
  spv::Block* cf_exec_conditional_merge_;
  /** Block after the open instruction predicate conditional, not yet added to the function. */
  spv::Block* cf_instruction_predicate_merge_;
  /**
   * With cf_exec_conditional_merge_ set, the bool constant number or kCFExecBoolConstantPredicate
   * when based on the predicate value.
   */
  u32 cf_exec_bool_constant_or_predicate_;
  static constexpr u32 kCFExecBoolConstantPredicate = UINT32_MAX;
  /** With cf_exec_conditional_merge_ set, the expected bool constant or predicate value. */
  bool cf_exec_condition_;
  /** With cf_instruction_predicate_merge_ set, the expected predicate value. */
  bool cf_instruction_predicate_condition_;
  /**
   * True when a `setp` occurred in the current exec before the current instruction, so the
   * instruction level predicate can differ from the exec level one and two execs with the same
   * predicate condition cannot merge.
   */
  bool cf_exec_predicate_written_;
};

}  // namespace rex::gpu
