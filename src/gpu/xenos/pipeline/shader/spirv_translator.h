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
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gpu/xenos/pipeline/shader/alu_precision.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/pipeline/shader/translator.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/bit.h>
#include "gpu/xenos/host/vulkan/vulkan_device.h"

namespace rex::gpu {

namespace draw_state {
struct InterlockPixelShaderSpecialization;
}  // namespace draw_state

class SPIRVShaderTranslator : public ShaderTranslator {
 public:
  union Modification {
    /**
     * Added to PipelineDescription::kVersion for the pipeline storage version. Only ever increase
     * it, on incompatible layout changes.
     */
    static constexpr u32 kVersion = 18;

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
      /** draw_state::DrawClipping fields, clip and cull distances from the raw position. */
      u32 z_clip_distances : 1;
      u32 z_clip_near_at_minus_w : 1;
      u32 guard_band_clip_distances : 1;
      u32 discard_band_cull_distances : 1;
      /**
       * kRectangleListAsTriangleStrip only, moves the edges of screen-aligned rectangles to guest
       * pixel boundaries with the snap system constants.
       */
      u32 guest_pixel_snap : 1;
      /**
       * Writes a copy of every interpolator after the other outputs, for the Flat inputs of
       * PixelShaderModification::interpolators_flat. Rectangle lists copy the first guest vertex to
       * all four host vertices.
       */
      u32 flat_interpolator_copies : 1;
      /**
       * With SetFetch2DAs3D, a 2D fetch of the shader reads a 3D or stacked texture, so the 2D
       * fetches are 3D ones with Z from the third source component.
       */
      u32 fetch_2d_as_3d : 1;
      /**
       * Bit 46, SQ_PROGRAM_CNTL::gen_index_vtx. Vertex shaders and memory export compute shaders
       * write the vertex index before the base offset, masked to 24 bits, to r2.x.
       */
      u32 gen_index_vtx : 1;
      /**
       * Bit 47, PA_SU_SC_MODE_CNTL::persp_corr_dis. Divides the position and the clip distances
       * by |W|, so the host interpolates in screen space and clips in the same place.
       */
      u32 persp_corr_dis : 1;
    } vertex;
    struct PixelShaderModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      /**
       * The interpolators of interpolator_mask sampled at the centroid, and the one bit outside
       * interpolator_mask of the PsParamGen register, if any, as in GetParamGenInterpolator.
       */
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      /** From SQ_PROGRAM_CNTL. */
      u32 dynamic_addressable_register_count : 8;
      /**
       * Bits 40:42, host render targets only, GetTextureFetchVariant for all textures that tfetch
       * instructions use. The interlock modification has formats here.
       */
      u32 texture_fetch_variant : kTextureFetchVariantBits;
      u32 : 2;
      /** Set for point primitives and clear for others with a PsParamGen register. */
      u32 param_gen_point : 1;
      DepthStencilMode depth_stencil_mode : 2;
      /**
       * Host render targets, a bit per render target, from
       * draw_state::GetMinMaxSourceAlphaPremultiplyMasks.
       */
      u32 premultiply_color_by_source_alpha : xenos::kMaxColorRenderTargets;
      u32 premultiply_alpha_by_source_alpha : xenos::kMaxColorRenderTargets;
      /**
       * Host render targets, from draw_state::IsRT0DualSourceBlendNeeded. RT0 also outputs its
       * source without the 16-bit fixed divide by 32 at index 1 for SRC1 blend factors.
       */
      u32 rt0_dual_source_blend : 1;
      /**
       * Host render targets, a bit per render target, from
       * draw_state::GetMinMaxSourceAlphaPremultiplyMasks. The pre-multiply takes 32 times the
       * source alpha, undoing the 16-bit fixed divide by 32.
       */
      u32 premultiply_source_alpha_fixed16_scaled : xenos::kMaxColorRenderTargets;
      /** Bit 61, host render targets only, as vertex.fetch_2d_as_3d. */
      u32 fetch_2d_as_3d : 1;
      /**
       * Bit 62, host render targets only. Reads a Flat copy of every interpolator after the other
       * inputs, and takes it for the interpolators in SystemConstants::interpolators_flat.
       */
      u32 interpolators_flat : 1;
      /**
       * Bit 63 on both render target paths. Interpolates the non-centroid interpolators from their
       * per-vertex values with the barycentric coordinates, needs
       * Features::fragment_shader_barycentric. Filled triangles only.
       */
      u32 precise_interpolation : 1;
    } pixel;
    /**
     * Pixel modification on the fragment shader interlock. The fields after param_gen_point reuse
     * host render target fields of pixel, and 0 in them and rt3_format selects the generic shader.
     */
    struct PixelShaderInterlockModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      u32 dynamic_addressable_register_count : 8;
      /** As the formats below. */
      u32 rt3_format : xenos::kColorRenderTargetFormatBits;
      /** As in pixel. */
      u32 interpolators_flat : 1;
      u32 param_gen_point : 1;
      /** Begins the interlock after the shader and has no depth and stencil test. */
      u32 depth_stencil_off : 1;
      /** From EncodeInterlockMSAASamples, 0 to read the guest sample count from the flags. */
      u32 msaa_samples : 2;
      /** No render target written by the draw blends. */
      u32 no_rt_blending : 1;
      /** Written render targets take the formats here rather than in the system constants. */
      u32 rt_formats_baked : 1;
      /** xenos::ColorRenderTargetFormat values. */
      u32 rt0_format : xenos::kColorRenderTargetFormatBits;
      u32 rt1_format : xenos::kColorRenderTargetFormatBits;
      u32 rt2_format : xenos::kColorRenderTargetFormatBits;
      /** As in pixel. */
      u32 precise_interpolation : 1;
    } pixel_interlock;
    u64 value = 0;

    explicit Modification(u64 modification_value = 0) : value(modification_value) {
      REX_STATIC_ASSERT_SIZE(*this, sizeof(value));
    }

    /**
     * The interpolator register that PsParamGen is written to instead of an interpolant, UINT32_MAX
     * for none.
     */
    u32 GetParamGenInterpolator() const {
      const u32 param_gen = pixel.interpolators_centroid & ~u32{pixel.interpolator_mask};
      return param_gen ? static_cast<u32>(std::countr_zero(param_gen)) : UINT32_MAX;
    }
    /** Takes the register from interpolator_mask, so to be set after it. */
    void SetParamGenInterpolator(u32 interpolator) {
      REX_ASSERT(interpolator < xenos::kMaxInterpolators);
      const u32 param_gen = UINT32_C(1) << interpolator;
      pixel.interpolator_mask &= ~param_gen;
      pixel.interpolators_centroid =
          (pixel.interpolators_centroid & pixel.interpolator_mask) | param_gen;
    }

    /** User clip planes in clip mode, the first clipping distances. */
    u32 GetVertexUserClipDistanceCount() const {
      return vertex.user_clip_plane_cull ? 0 : vertex.user_clip_plane_count;
    }
    /** Raw position Z, then guard band, clip distances after the user clip plane ones. */
    u32 GetVertexRawClipDistanceCount() const {
      return (vertex.z_clip_distances ? 2 : 0) + (vertex.guard_band_clip_distances ? 4 : 0);
    }
    /** Distances that clip: the user clip planes in clip mode, then the raw position ones. */
    u32 GetVertexClippingDistanceCount() const {
      return GetVertexUserClipDistanceCount() + GetVertexRawClipDistanceCount();
    }
    /**
     * Distances that cull: the user clip planes in cull mode, the vertex kill one, then the
     * discard band ones.
     */
    u32 GetVertexCullingDistanceCount() const {
      return (vertex.user_clip_plane_cull ? vertex.user_clip_plane_count : 0) +
             vertex.vertex_kill_and + (vertex.discard_band_cull_distances ? 4 : 0);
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
    /** Bit 0 is AreIndexHalvesSwapped. */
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
     * 1 bit per texture fetch constant that references a 2D draw resolution scaled resolve texture
     * the guest size of the scissor, for fetches at the guest pixel restoring the host pixel's
     * place.
     */
    u32 textures_scissor_sized;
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

    /** PA_CL_GB_HORZ_CLIP_ADJ, PA_CL_GB_VERT_CLIP_ADJ, PA_CL_GB_HORZ_DISC_ADJ, VERT_DISC_ADJ. */
    alignas(16) f32 guard_band_adj[4];

    /**
     * Host render targets with SetFloat16RenderTargetBits, a bit per 16-bit float render target
     * that the draw writes as float16 bits through its 16-bit unorm view.
     */
    u32 color_float16_bits;

    /**
     * Host render targets with SetFixed16RemapPerChannel, color_exp_bias of the alpha, which a
     * 16-bit fixed render target may take without the remap.
     */
    alignas(16) f32 color_alpha_exp_bias[4];

    /** GuestPixelSnapConstants, all zero when the draw is not snapped. */
    alignas(16) f32 snap_ndc_to_guest_scale[2];
    f32 snap_ndc_to_guest_offset[2];
    f32 snap_quantization;
    f32 snap_center_offset;

    /**
     * With SetInterlockZpdCounter, the zpd_interlock_counter slot the draw adds its samples to,
     * zpd_interlock_counter::kNoSlot for none.
     */
    u32 zpd_counter_index;
    /**
     * With SetResolutionScaleNativeDraws, 1 for a draw at 1x, kept there by
     * draw_resolution_scale_threshold, whose positions are in guest pixels.
     */
    u32 draw_resolution_scale_native;
    /** With SetHostRenderTargetExactColor, host_render_target_color::GetColorConversion per RT. */
    alignas(16) u32 color_conversion[4];

    /**
     * PA_SC_WINDOW_OFFSET added to the PsParamGen position, with the window offset in the EDRAM
     * bases, 0 with it in the viewport. Declared only with SetWindowOffsetInEDRAMBase.
     */
    f32 param_gen_window_offset[2];
  };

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

    /** SPIRVBuilder::SetContractsOnlyDirectProducts. */
    bool contracts_only_direct_products;

    bool fragment_shader_sample_interlock;

    bool demote_to_helper_invocation;
    bool sample_rate_shading;

    bool fragment_shader_barycentric;

    /**
     * Keeps whole quads executing after the early interlock depth test with quad swaps rather than
     * fine derivatives. Configuration, off in both constructors.
     */
    bool interlock_quad_swaps;
    /** Host shader stages with subgroup votes, from GetSubgroupVoteStages. */
    VkShaderStageFlags subgroup_vote_stages;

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
   * Filters 2D texture fetches with register gradients and a computed LOD with the console's
   * anisotropic taps, each sampled with an explicit LOD, as GetRegisterGradientAnisoTaps in
   * gpu/xenos/texture_register_gradient_aniso.h. Off, the host filters them with the gradients.
   */
  void SetRegisterGradientAniso(bool enabled) { register_gradient_aniso_ = enabled; }
  bool IsRegisterGradientAniso() const { return register_gradient_aniso_; }

  /**
   * Gives pixel shaders whose PsParamGen position X or Y may reach a rounding-sensitive use the
   * guest pixel's position at resolution scale, and 2D fetches at coordinates only from that
   * position the host pixel's place within the guest texel when the texture is in
   * SystemConstants::textures_scissor_sized. Off, only memory exporting shaders get the guest
   * pixel's position.
   */
  void SetResolutionScaleParamGenGuestPixel(bool enabled) {
    resolution_scale_param_gen_guest_pixel_ = enabled;
  }
  bool IsResolutionScaleParamGenGuestPixel() const {
    return resolution_scale_param_gen_guest_pixel_;
  }

  /**
   * Keeps a fraction of a guest texel added to the PsParamGen position at the host pixel within the
   * host texel, for 2D fetches at coordinates only from the position that step by one host texel
   * per host pixel at resolution scale.
   */
  void SetResolutionScaleParamGenTexelFraction(bool enabled) {
    resolution_scale_param_gen_texel_fraction_ = enabled;
  }
  bool IsResolutionScaleParamGenTexelFraction() const {
    return resolution_scale_param_gen_texel_fraction_;
  }

  /**
   * Takes the pixel shader interpolant components that may reach a vertex fetch address at the
   * guest pixel center through their derivatives at resolution scale, rather than at the host
   * pixel.
   */
  void SetResolutionScaleVertexFetchGuestCenter(bool enabled) {
    resolution_scale_vertex_fetch_guest_center_ = enabled;
  }
  bool IsResolutionScaleVertexFetchGuestCenter() const {
    return resolution_scale_vertex_fetch_guest_center_;
  }

  /**
   * With resolution scaling, lets host render target pixel shaders take the positions of draws at
   * 1x, which SystemConstants::draw_resolution_scale_native flags, in guest pixels: the PsParamGen
   * position, the memory export host pixel, the guest pixel center of vertex fetch interpolants,
   * the PsParamGen fetch adjustments and the alpha to coverage dither.
   */
  void SetResolutionScaleNativeDraws(bool enabled) { resolution_scale_native_draws_ = enabled; }
  bool IsResolutionScaleNativeDraws() const { return resolution_scale_native_draws_; }

  /**
   * Host render targets: the pixel shader writes the float16 bits of the color, divided by 65535,
   * to the 16-bit float render targets that SystemConstants::color_float16_bits selects, which are
   * attached through a 16-bit unorm view. They are converted as on the fragment shader interlock.
   */
  void SetFloat16RenderTargetBits(bool enabled) { float16_render_target_bits_ = enabled; }
  bool IsFloat16RenderTargetBitsUsed() const { return float16_render_target_bits_; }
  /**
   * 16-bit fixed render target components have 10 fraction bits, as in
   * gpu/xenos/pipeline/render_target/fixed16_edram.h: the fragment shader interlock packs and
   * unpacks them so, and host render targets undo the s5.10 remap for the blend inputs.
   */
  void SetFixed16S5Point10(bool enabled) { fixed16_s5_10_ = enabled; }
  bool IsFixed16S5Point10() const { return fixed16_s5_10_; }
  /**
   * Host render targets: the alpha takes SystemConstants::color_alpha_exp_bias, so 16-bit fixed
   * targets can remap the color and the alpha separately.
   */
  void SetFixed16RemapPerChannel(bool enabled) { fixed16_remap_per_channel_ = enabled; }
  bool IsFixed16RemapPerChannel() const { return fixed16_remap_per_channel_; }

  /**
   * Decides predicated execs, calls, jumps and loop breaks for the whole subgroup with subgroup
   * votes, as the console decides them for each vector of 64 invocations, in the stages of
   * Features::subgroup_vote_stages. Off, each invocation decides them alone.
   */
  void SetSubgroupVoteControlFlow(bool enabled) { subgroup_vote_control_flow_ = enabled; }
  bool IsSubgroupVoteControlFlow() const { return subgroup_vote_control_flow_; }

  /** Host shader stages with subgroup votes, none below SPIR-V 1.3 or without vote operations. */
  static constexpr VkShaderStageFlags GetSubgroupVoteStages(
      unsigned int spirv_version, VkSubgroupFeatureFlags supported_operations,
      VkShaderStageFlags supported_stages) {
    return (spirv_version >= spv::Spv_1_3 && (supported_operations & VK_SUBGROUP_FEATURE_VOTE_BIT))
               ? supported_stages
               : 0;
  }

  /**
   * Adds the param_gen_window_offset system constant to the PsParamGen position, for draws with
   * the window offset in the render target EDRAM bases. Off, the constant isn't declared.
   */
  void SetWindowOffsetInEDRAMBase(bool enabled) { window_offset_in_edram_base_ = enabled; }
  bool IsWindowOffsetInEDRAMBase() const { return window_offset_in_edram_base_; }

  /**
   * On the interlock path, blends and writes 8_8_8_8, 8_8_8_8_GAMMA, 2_10_10_10 and
   * 2_10_10_10_AS_10_10_10_10 in 10-bit integers, as gpu/xenos/interlock_fixed_blend.h. Off, they
   * blend in floats.
   */
  void SetInterlockFixedPointBlend(bool enabled) { interlock_fixed_point_blend_ = enabled; }
  bool IsInterlockFixedPointBlend() const { return interlock_fixed_point_blend_; }

  /**
   * On the interlock path, adds the samples that pass the depth and stencil test to the slot of
   * the zpd_counter_index system constant, as gpu/xenos/zpd_interlock_counter.h lays out the
   * counter buffer at binding 2 of the shared memory and EDRAM set.
   */
  void SetInterlockZpdCounter(bool enabled) { interlock_zpd_counter_ = enabled; }
  bool IsInterlockZpdCounter() const { return interlock_zpd_counter_; }

  /**
   * On the host render target path, rounds the color of a render target with a nonzero
   * color_conversion system constant to a value of its format, as host_render_target_color.h does,
   * before the host converts it.
   */
  void SetHostRenderTargetExactColor(bool enabled) { host_render_target_exact_color_ = enabled; }
  bool IsHostRenderTargetExactColor() const { return host_render_target_exact_color_; }

  /**
   * Binds 3D textures for the 2D fetches and getCompTexLOD2D of every shader, and in the
   * modifications with fetch_2d_as_3d, fetches them as 3D with Z from the third source component.
   * Not for pixel shaders on the fragment shader interlock, which have no modification bit for it.
   */
  void SetFetch2DAs3D(bool enabled) { fetch_2d_as_3d_ = enabled; }
  bool IsFetch2DAs3D() const { return fetch_2d_as_3d_; }
  /**
   * Sets whether the translated shaders truncate the coordinates of texture fetches to
   * kTextureCoordinateFractions of a texel like the console instead of only adding
   * kTextureCoordinateRoundingOffset. A resolution scaled texture has the fractions of host texels.
   */
  void SetTextureCoordinateSnap(bool enabled) { texture_coordinate_snap_ = enabled; }
  bool IsTextureCoordinateSnap() const { return texture_coordinate_snap_; }
  /** The interlock path takes depth at the Xenos sample positions, which the pipelines set. */
  void SetInterlockXenosSamplePositions(bool enabled) {
    interlock_xenos_sample_positions_ = enabled;
  }
  /**
   * Applies the trilinear threshold of the fetch constant's tri_clamp, as GetTriClampLOD in
   * gpu/xenos/texture_tri_clamp.h, to tfetch instructions whose mip filter may be linear: to an
   * explicit LOD, and to the host's LOD of the gradients of a computed one by scaling them as
   * GetTriClampGradientScale.
   */
  void SetTextureTriClamp(bool enabled) { texture_tri_clamp_ = enabled; }
  bool IsTextureTriClamp() const { return texture_tri_clamp_; }
  /**
   * With draw resolution scaling, fetches of resolution scaled textures take their offsets in host
   * texels and getWeights its weights between host texels, as GetTextureResolutionScaleAxes. On by
   * default.
   */
  void SetScaledTextureOffsets(bool enabled) { scaled_texture_offsets_ = enabled; }
  bool IsScaledTextureOffsets() const { return scaled_texture_offsets_; }
  /** Whether SetFetch2DAs3D applies to shaders of the type on this render target path. */
  bool IsFetch2DAs3DPossible(bool is_pixel_shader) const {
    return fetch_2d_as_3d_ && (!is_pixel_shader || !edram_fragment_shader_interlock_);
  }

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
   * Converts a color value clamped to [0, 31.875] to 7e3 float with zeros in bits 10:31,
   * rounding to nearest even.
   *
   * @param f32_scalar Clamped 32 bit float scalar.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the 7e3 value as a uint.
   */
  static spv::Id PreClampedFloat32To7e3(SPIRVBuilder& builder, spv::Id f32_scalar,
                                        spv::Id ext_inst_glsl_std_450);
  /**
   * As PreClampedFloat32To7e3, but clamps the input to [0, 31.875].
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
   * Packs two floats as Xenos float16, as PackHalf2x16 but with the extended range, where exponent
   * 31 holds finite values up to 131008. NaN becomes 0 and larger magnitudes saturate. See
   * float16_extended_range.h.
   *
   * @param float2 32 bit float2 to pack, x in the low half.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the packed uint.
   */
  static spv::Id Float32x2ToFloat16x2ExtendedRange(SPIRVBuilder& builder, spv::Id float2,
                                                   spv::Id ext_inst_glsl_std_450);
  /**
   * Rounds two floats to the nearest float16 values, ties to even, for PackHalf2x16. Magnitudes
   * from 65536 up, infinity and NaN are left unchanged.
   *
   * @param float2 32 bit float2 to round.
   * @return ID of the rounded float2.
   */
  static spv::Id RoundFloat32x2ToFloat16(SPIRVBuilder& builder, spv::Id float2);
  /**
   * Unpacks two Xenos float16 values with the extended range, as UnpackHalf2x16 but with exponent
   * 31 read as finite values.
   *
   * @param packed_uint Uint holding x in the low half and y in the high half.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the float2.
   */
  static spv::Id Float16x2ExtendedRangeToFloat32x2(SPIRVBuilder& builder, spv::Id packed_uint,
                                                   spv::Id ext_inst_glsl_std_450);
  /**
   * Converts a depth value clamped to [0, 2) to 20e4 float with zeros in bits 24:31, rounding to
   * nearest even or towards zero.
   *
   * @param f32_scalar Clamped 32 bit float scalar.
   * @param round_to_nearest_even True to round to nearest even, false to round towards zero.
   * @param remap_from_0_to_0_5 True when the input range 0...1 is pre remapped to 0...0.5.
   * @param ext_inst_glsl_std_450 ID of the imported GLSL.std.450 instruction set.
   * @return ID of the 20e4 value as a uint.
   */
  static spv::Id PreClampedDepthTo20e4(SPIRVBuilder& builder, spv::Id f32_scalar,
                                       bool round_to_nearest_even, bool remap_from_0_to_0_5,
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
   * converted as floor(index + 0.5). Words outside the buffer are not bound checked. Float16 is
   * converted as GLSL float16, or with the Xenos extended range with float16_extended_range. Signed
   * normalized values map both -(2^(n-1)) and -(2^(n-1)-1) to -1.
   */
  void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& instr) override;
  /**
   * Floating point arithmetic carries the NoContraction decoration (glslang does not apply it to
   * OpDot) and outputs the Invariant one, so results are identical across shaders for multipass
   * rendering.
   *
   * @param memexport_em_potentially_written_before Bit mask of eM# elements possibly written.
   */
  void ProcessALUInstruction(const ParsedALUInstruction& instr,
                             u8 memexport_em_potentially_written_before) override;

 private:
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

  spv::Id SPIRVSmearScalarResultOrConstant(spv::Id scalar, spv::Id vector_type);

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
  /** From GetTextureFetchVariant, for the tfetch instructions of the translation. */
  u32 GetFetchVariant() const {
    return IsPixelShader() && !edram_fragment_shader_interlock_
               ? GetSPIRVShaderModification().pixel.texture_fetch_variant
               : 0;
  }
  /** Whether the 2D fetches of the translation are 3D ones. */
  bool AreFetches2DAs3D() const {
    if (!IsFetch2DAs3DPossible(IsPixelShader())) {
      return false;
    }
    Modification modification = GetSPIRVShaderModification();
    return IsPixelShader() ? modification.pixel.fetch_2d_as_3d != 0
                           : modification.vertex.fetch_2d_as_3d != 0;
  }
  bool IsSampleRate() const {
    REX_ASSERT(IsPixelShader());
    return IsSampleRateShading(GetSPIRVShaderModification(), edram_fragment_shader_interlock_,
                               GetCurrentShader().IsDepthWritten());
  }

  /** Whether the shader may be of a draw at 1x, with SetResolutionScaleNativeDraws. */
  bool IsResolutionScaleNativeDrawPossible() const {
    return resolution_scale_native_draws_ && IsPixelShader() && !edram_fragment_shader_interlock_ &&
           !is_depth_only_fragment_shader_ &&
           (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1);
  }
  /** native_value in draws at 1x with SetResolutionScaleNativeDraws, scaled_value otherwise. */
  spv::Id SelectResolutionScaleNative(spv::Id type, spv::Id native_value,
                                      spv::Id scaled_value) const {
    if (main_draw_resolution_scale_native_ == spv::NoResult) {
      return scaled_value;
    }
    return builder_->createTriOp(spv::OpSelect, type, main_draw_resolution_scale_native_,
                                 native_value, scaled_value);
  }

  u32 GetModificationInterpolatorMask() const {
    Modification modification = GetSPIRVShaderModification();
    return IsVertexShader() ? modification.vertex.interpolator_mask
                            : modification.pixel.interpolator_mask;
  }

  /**
   * Returns the PS interpolators read as float4[3] PerVertexKHR arrays and interpolated with the
   * barycentric coordinates. Centroid interpolators keep the fixed-function interpolation.
   */
  u32 GetPerVertexInterpolatorMask() const {
    if (!IsPixelShader() || is_depth_only_fragment_shader_ ||
        !features_.fragment_shader_barycentric) {
      return 0;
    }
    Modification modification = GetSPIRVShaderModification();
    if (!modification.pixel.precise_interpolation) {
      return 0;
    }
    return modification.pixel.interpolator_mask & ~modification.pixel.interpolators_centroid;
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
  /**
   * Whether the PsParamGen position is the guest pixel's, rather than keeping the host pixel's
   * place within the guest pixel.
   */
  bool IsPSParamGenPositionGuestPixel() const;
  /**
   * Returns the axes, bit 0 for X and bit 1 for Y, of the coordinates of a 2D texture fetch that
   * may be calculated only from the PsParamGen position, on axes with resolution scale.
   */
  u32 GetParamGenTextureFetchAxes(const ParsedTextureFetchInstruction& instr) const;
  /** Whether interpolants that may reach a vertex fetch address are taken at the guest center. */
  bool IsGuestPixelCenterVertexFetchNeeded() const;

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
   * Returns whether the shader is for a triangle list in discrete mode, where the host tessellates
   * a quad.
   */
  bool IsDiscreteTriangleTessEvalShader() const {
    const auto& modification = GetSPIRVShaderModification().vertex;
    return IsSPIRVTessEvalShader() &&
           modification.host_vertex_shader_type ==
               Shader::HostVertexShaderType::kTriangleDomainCPIndexed &&
           modification.tessellation_mode == std::to_underlying(xenos::TessellationMode::kDiscrete);
  }
  /**
   * Writes the registers a tessellation evaluation shader starts with in the continuous and
   * discrete modes. As from the guest tessellator, the coordinates are from the nearest corner,
   * with the guest's spacing, and the control point indices or the order of the patch vertices say
   * which corner that is. In continuous mode, the host gives evenly spaced points. A triangle list
   * in discrete mode is a quad for the host, folded here into the even grid of the guest's
   * triangles, as the host has rings of triangles instead.
   */
  void StartGuestTessEvalShader(Shader::HostVertexShaderType host_vertex_shader_type);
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

  /**
   * Updates the current flow control condition at the start of exec and in jumps, closing the
   * previous conditionals when needed. Does not close the instruction level predicate conditional
   * when the condition is unchanged, so callers such as jumps must check separately.
   *
   * @param bool_constant_index Index of the bool constant for a bool conditional.
   * @param condition Condition the exec requires.
   * @param is_jump With subgroup votes, a predicated jump is taken only if all lanes pass, and
   * other predicated control flow runs if any lane passes.
   */
  void UpdateExecConditionals(ParsedExecInstruction::Type type, u32 bool_constant_index,
                              bool condition, bool is_jump = false);
  /** Which lanes pass a predicate check. */
  enum class PredicateVote : u8 {
    /** Each lane where the predicate matches. */
    kPerLane,
    /** The whole subgroup if the predicate matches in any lane. */
    kAny,
    /** The whole subgroup only if the predicate matches in all lanes. */
    kAll,
  };
  /**
   * Opens or reopens the predicate check conditional that a non control flow instruction is
   * emitted in.
   *
   * @param condition Predicate value the instruction requires.
   */
  void UpdateInstructionPredication(bool predicated, bool condition,
                                    PredicateVote vote = PredicateVote::kPerLane);
  /** Whether predicated control flow of the current shader is decided for the whole subgroup. */
  bool UsesSubgroupVotes() const;
  /** Whether the predicate equals the condition in any or in all lanes of the subgroup. */
  spv::Id SubgroupVotePredicate(bool condition, bool all);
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
   * @param can_store_memexport_address Whether an eA write is stored, see CanStoreMemExportAddress
   * and CanStoreScalarMemExportAddress.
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
   * Rounds a finite result of a host approximation to fewer mantissa bits. The exact precision
   * and midpoint rounding of Xenos are not known.
   *
   * @param value The float result.
   * @param mantissa_bits The mantissa bits to keep, 1 to 22.
   * @return The rounded result. Infinity, NaN and signed zero are unchanged.
   */
  spv::Id ReduceFloatPrecision(spv::Id value, u32 mantissa_bits);

  /** Emits the shared ALU precision code steps, see alu_precision_code.h. */
  class ALUCodeEmitter;
  /** Whether the alu_precision settings apply to the result of the current ALU operation. */
  bool UsesALUPrecision() const {
    return IsVertexShader() ? alu_precision_.all_vertex_results || alu_result_rounding_sensitive_
                            : alu_precision_.pixel_shaders;
  }
  /**
   * Whether sums and products of the current ALU operation are the console's. Not the toward zero
   * rounding mode, which would also round the host's own math such as fetch normalization and the
   * viewport transform.
   */
  bool StepsTowardZero() const { return alu_precision_.round_toward_zero && UsesALUPrecision(); }
  /** Guest ALU sums and products of floats or float vectors, see StepsTowardZero. */
  spv::Id ALUAdd(spv::Id a, spv::Id b);
  spv::Id ALUSubtract(spv::Id a, spv::Id b);
  spv::Id ALUMultiply(spv::Id a, spv::Id b);
  /** Sign changes, of NaNs too with StepsTowardZero. */
  spv::Id ALUNegate(spv::Id value);
  spv::Id ALUAbsolute(spv::Id value);
  /** Compares with the OpF* op, with denormals as zeros with StepsTowardZero. */
  spv::Id ALUCompare(spv::Op op, spv::Id a, spv::Id b);
  /** FRC, TRUNC or FLOOR. */
  spv::Id ALUFraction(spv::Id value);
  spv::Id ALUTruncate(spv::Id value);
  spv::Id ALUFloor(spv::Id value);
  /** The saturate modifier, which keeps NaN with StepsTowardZero and gives 0 for it otherwise. */
  spv::Id ALUSaturate(spv::Id value);
  /** Only if StepsTowardZero. */
  spv::Id ALUMultiplyAdd(spv::Id a, spv::Id b, spv::Id c);
  /**
   * RCP, RSQ, SQRT, EXP, LOG, SIN or COS of a float: the console's estimate with
   * alu_exact_scalar_estimates for vertex shader results it applies to, otherwise the host result,
   * rounded to 21 mantissa bits except for SIN and COS.
   */
  spv::Id ScalarEstimate(alu::ScalarEstimateOp op, spv::Id value);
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
  /** Returns the 16 bit index at an address based on vertex_index_load_address. */
  spv::Id ExtractVertexIndex16(spv::Id dword, spv::Id address);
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
  spv::Id LinearToPWLGamma(spv::Id linear, bool linear_pre_saturated);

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
   * @param is_any_signed Bool ID that is true when any component is signed, NoResult to sample only
   *     the unsigned texture.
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
   * Returns the float ID of the LOD the host computes from the implicit derivatives of the
   * coordinates of a fetch of the dimension: of the 3D image or the stacked one by data_is_3d.
   */
  spv::Id QueryTextureFetchLOD(xenos::FetchOpDimension dimension, const spv::Id (&coordinates)[3],
                               spv::Id image_2d_array_unsigned, spv::Id image_2d_array_signed,
                               spv::Id image_3d_unsigned, spv::Id image_3d_signed, spv::Id sampler,
                               spv::Id data_is_3d, spv::Id is_all_signed);
  /** Reports whether a texture fetch takes its LOD from implicit or register gradients. */
  bool TextureFetchUsesComputedLOD(const ParsedTextureFetchInstruction& instr) const {
    return instr.attributes.use_computed_lod &&
           (IsPixelShader() || instr.attributes.use_register_gradients);
  }
  /**
   * With subgroup votes, whether a predicated pixel shader texture fetch taking gradients runs for
   * the whole subgroup if any lane passes, so the gradients come from the whole quad.
   */
  bool IsTextureFetchRunForSubgroup(const ParsedTextureFetchInstruction& instr) const {
    return instr.is_predicated && IsPixelShader() && UsesSubgroupVotes() &&
           (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureGradients ||
            ((instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch ||
              instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD ||
              instr.opcode == xenos::ucode::FetchOpcode::kGetTextureBorderColorFrac) &&
             TextureFetchUsesComputedLOD(instr)));
  }
  /** Stores a texture fetch result, only where the predicate passes when run for the subgroup. */
  void StoreTextureFetchResult(const ParsedTextureFetchInstruction& instr, spv::Id value,
                               bool run_for_subgroup);
  /**
   * Returns the explicit LOD, or the bias of a computed one: the LOD bias of the fetch constant,
   * the register LOD and the LOD bias of the instruction.
   *
   * @param fetch_constant_word_4_signed Word 4 of the fetch constant as a signed integer ID.
   */
  /**
   * Decodes an unsigned-biased component of a fetch, as DecodeTextureUnsignedBiased.
   *
   * @param conversion_bits The fetch constant's GetTextureConversionBits.
   */
  spv::Id DecodeTextureUnsignedBiased(spv::Id value, spv::Id conversion_bits, u32 component);
  /** Converts a component of a fetch, as gpu::ConvertTextureGamma. */
  spv::Id ConvertTextureGamma(spv::Id value, spv::Id is_point_sampled);
  /**
   * Converts the result components of a fetch after the signs, as ConvertTextureFraction and
   * ConvertTextureInteger.
   *
   * @param conversion_bits The fetch constant's GetTextureConversionBits.
   * @param result_components The components of result to replace.
   */
  void ConvertTextureFixedPoint(spv::Id conversion_bits, spv::Id is_point_sampled,
                                bool point_sampling_possible, u32 result_components,
                                spv::Id (&result)[4]);
  spv::Id TextureFetchLOD(const ParsedTextureFetchInstruction& instr,
                          spv::Id fetch_constant_word_4_signed);
  /** Whether SetTextureTriClamp may change a fetch: a tfetch whose mip filter may be linear. */
  bool IsTextureTriClampPossible(const ParsedTextureFetchInstruction& instr) const {
    return texture_tri_clamp_ && instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
           (instr.attributes.mip_filter == xenos::TextureFilter::kLinear ||
            instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst);
  }
  /** The trilinear threshold of a fetch, as GetTextureFetchTriClamp. */
  struct TextureTriClamp {
    /** Bool ID, true with a linear mip filter and a nonzero tri_clamp. */
    spv::Id active = spv::NoResult;
    /** Float IDs of the scale and offset of the fraction in GetTriClampLOD. */
    spv::Id scale = spv::NoResult;
    spv::Id offset = spv::NoResult;
  };
  /**
   * Loads the tri_clamp of the fetch constant with SetTextureTriClamp, leaving it inactive without
   * the setting or when the instruction's mip filter is neither linear nor the fetch constant's.
   *
   * @param fetch_constant_word_3 Word 3 of the fetch constant as an unsigned integer ID.
   */
  TextureTriClamp LoadTextureTriClamp(const ParsedTextureFetchInstruction& instr,
                                      spv::Id fetch_constant_word_3);
  /** Returns the float ID of the LOD with the threshold where it is active, as GetTriClampLOD. */
  spv::Id TextureTriClampLOD(const TextureTriClamp& tri_clamp, spv::Id lod);
  /**
   * Computes getBCF from the coordinates, filters, clamp modes and size, like
   * GetTextureBorderColorFrac in gpu/xenos/texture_border_color_frac.h.
   *
   * @param lane_0_out Receives the float ID of X.
   * @param lanes_1_3_out Receives the float ID of Y, Z and W.
   */
  void TextureBorderColorFrac(const ParsedTextureFetchInstruction& instr, spv::Id& lane_0_out,
                              spv::Id& lanes_1_3_out);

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
  /** The format built into an interlock pixel shader for a render target it writes, if any. */
  std::optional<xenos::ColorRenderTargetFormat> FSIBakedRTFormat(u32 rt) const {
    if (!edram_fragment_shader_interlock_ || !IsPixelShader() ||
        !(GetCurrentShader().GetWritesColorTargets() & (UINT32_C(1) << rt))) {
      return std::nullopt;
    }
    const Modification::PixelShaderInterlockModification modification =
        GetSPIRVShaderModification().pixel_interlock;
    if (!modification.rt_formats_baked) {
      return std::nullopt;
    }
    const u32 formats[xenos::kMaxColorRenderTargets] = {
        modification.rt0_format, modification.rt1_format, modification.rt2_format,
        modification.rt3_format};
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
   * On the Xenos 2x MSAA doubles the storage height and 4x MSAA doubles the storage width. Vulkan
   * 2x samples are bottom, top and 4x samples are TL, TR, BL, BR, remapped to T, B for 2x and to
   * TL, BL, TR, BR for 4x. 2x corresponds to Vulkan samples 1, 0 with native 2x MSAA and 0, 3 with
   * 2x as 4x, and 4x corresponds to 0, 2, 1, 3.
   */
  /**
   * Returns whether the alpha passes the xenos::CompareFunction, not kAlways, against the
   * reference. As on the console, denormals are not flushed, and of two different negative numbers,
   * the alpha is always the lesser one.
   */
  spv::Id AlphaTest(spv::Id function, spv::Id alpha, spv::Id reference);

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
   * value. Float16 uses the Xenos extended range only with float16_extended_range_render_targets.
   *
   * @param format_with_flags Uint ID of the color format with flags.
   * @param format The known format, to emit only its code, or empty to switch on the flags.
   */
  std::array<spv::Id, 2> FSIClampAndPackColor(
      spv::Id color_float4, spv::Id format_with_flags,
      std::optional<xenos::ColorRenderTargetFormat> format = std::nullopt);
  /**
   * Packs a float4 color to float16 as two uints, as FSIClampAndPackColor does, with NaN as 0 and
   * clamped to the IEEE or, with float16_extended_range_render_targets, the extended range.
   */
  std::array<spv::Id, 2> PackColorFloat16(spv::Id color_float4);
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

  /**
   * Rounds a float4 color to float16 values as host_render_target_color::GetFloat16. A
   * PackHalf2x16 and an UnpackHalf2x16 would be optimized away by some drivers.
   */
  spv::Id RoundToFloat16(spv::Id color);

  /**
   * With SetHostRenderTargetExactColor, rounds a float4 color to a value of the format in the
   * render target's color_conversion when it is nonzero.
   *
   * @param color color_unbiased times the exponent bias, or times both scales of
   *              fixed16_remap_per_channel.
   */
  spv::Id ConvertHostRenderTargetColor(spv::Id color, spv::Id color_unbiased,
                                       spv::Id color_exp_bias, u32 color_target_index);

  /**
   * Returns the color with the NaN components of color_unbiased, whose sign a host multiplication
   * may lose, replaced by the infinity of their sign, for clamping to a fixed point format.
   *
   * @param condition Bool to only replace them when true, or NoResult.
   */
  spv::Id ReplaceNaNWithInfinity(spv::Id color, spv::Id color_unbiased, spv::Id condition);

  /** With SetInterlockZpdCounter, adds the samples that passed to var_main_fsi_zpd_samples_. */
  void FSICountZpdSamples();
  /**
   * With SetInterlockZpdCounter, adds var_main_fsi_zpd_samples_ to the counter slot, after the
   * interlock ends.
   */
  void FSIAddZpdSamples();

  /** Reports whether a format blends in 10-bit integers with SetInterlockFixedPointBlend. */
  bool FSIBlendsInFixed10(xenos::ColorRenderTargetFormat format) const;
  /**
   * A float scalar or vector to an n-bit unorm uint: clamped, truncated to 23 fraction bits, then
   * rounded half up. NaN converts by its sign like an infinity.
   */
  spv::Id FSIFloatToUnorm(spv::Id value, u32 bits);
  /** A uint or uint3 8-bit unorm widened to 10 bits by bit replication. */
  spv::Id FSIWiden8To10(spv::Id value);
  /** uint3 10-bit linear to 8-bit gamma, the curve of the render target. */
  spv::Id FSILinearToGamma8(spv::Id linear);
  /** uint3 8-bit gamma to 10-bit linear. */
  spv::Id FSIGamma8ToLinear10(spv::Id gamma);
  /** The uint4 10-bit blending operands of an exported color, quantized to the format first. */
  spv::Id FSISourceToFixed10(spv::Id color, xenos::ColorRenderTargetFormat format);
  /** The uint4 10-bit blending operands of a stored pixel. */
  spv::Id FSIUnpackToFixed10(spv::Id packed, xenos::ColorRenderTargetFormat format);
  /** A blend factor of the uint4 10-bit operands, for the color (uint3) or the alpha (uint). */
  spv::Id FSIBlendFactorFixed10(spv::Id factor, bool is_alpha, spv::Id source, spv::Id dest,
                                spv::Id constant);
  /** Blends the uint4 10-bit operands into a uint4 10-bit result. */
  spv::Id FSIBlendFixed10(spv::Id source, spv::Id dest, spv::Id constant, spv::Id color_equation,
                          spv::Id color_source_factor, spv::Id color_dest_factor,
                          spv::Id alpha_equation, spv::Id alpha_source_factor,
                          spv::Id alpha_dest_factor);
  /** Packs uint3 color and uint alpha fields, at the widths the format stores. */
  spv::Id FSIPackFixedFields(spv::Id rgb, spv::Id alpha, xenos::ColorRenderTargetFormat format);
  /** Narrows a uint4 10-bit blend result to the fields of the format and packs it. */
  spv::Id FSIPackFixed10(spv::Id value, xenos::ColorRenderTargetFormat format);
  /** Converts and packs an unblended float4 color into a FSIBlendsInFixed10 format. */
  spv::Id FSIPackUnitColor(spv::Id color, xenos::ColorRenderTargetFormat format);
  /**
   * Switches on a run time format among the FSIBlendsInFixed10 formats, 8_8_8_8 being the default,
   * and returns the phi of what emit returns for each.
   */
  spv::Id FSIFixed10FormatSwitch(
      spv::Id format_with_flags, spv::Id result_type,
      const std::function<spv::Id(xenos::ColorRenderTargetFormat)>& emit);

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
    kSystemConstantTessellationFactorRangeMin,
    kSystemConstantTessellationFactorRangeMax,
    kSystemConstantNDCScale,
    kSystemConstantPointVertexDiameterMin,
    kSystemConstantNDCOffset,
    kSystemConstantPointVertexDiameterMax,
    kSystemConstantPointConstantDiameter,
    kSystemConstantPointScreenDiameterToNDCRadius,
    kSystemConstantTexturesResolutionScaled,
    kSystemConstantTexturesScissorSized,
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
    kSystemConstantGuardBandAdj,
    kSystemConstantColorFloat16Bits,
    kSystemConstantColorAlphaExpBias,
    kSystemConstantSnapNDCToGuestScale,
    kSystemConstantSnapNDCToGuestOffset,
    kSystemConstantSnapQuantization,
    kSystemConstantSnapCenterOffset,
    kSystemConstantZpdCounterIndex,
    kSystemConstantDrawResolutionScaleNative,
    kSystemConstantColorConversion,
    kSystemConstantParamGenWindowOffset,
  };
  spv::Id uniform_system_constants_;
  spv::Id uniform_float_constants_;
  spv::Id uniform_bool_loop_constants_;
  spv::Id uniform_fetch_constants_;

  spv::Id buffers_shared_memory_;
  spv::Id buffer_edram_;
  /** With SetInterlockZpdCounter, the zpd_interlock_counter buffer. */
  spv::Id buffer_zpd_counter_;

  /**
   * Separate images and samplers, as maxPerStageDescriptorSamplers is often lower than
   * maxPerStageDescriptorSampledImages.
   */
  std::vector<TextureBinding> texture_bindings_;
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
  /** float3 gl_BaryCoordKHR, PS only with per-vertex interpolators. */
  spv::Id input_barycentric_coordinates_;

  /**
   * float4 indexed by the guest interpolator index, spv::NoResult for unneeded ones, or float4[3]
   * for the PS interpolators in GetPerVertexInterpolatorMask. Adreno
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
  /** Bool, whether SystemConstants::draw_resolution_scale_native is set, or NoResult. */
  spv::Id main_draw_resolution_scale_native_;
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
  /** uint4[32] coefficients of the console's estimates, created on first use. */
  std::array<spv::Id, alu::kScalarEstimateOpCount> var_main_estimate_coefficients_;
  /** Taken from GetAluPrecision when the translation starts. */
  alu::Precision alu_precision_;
  /** Taken from IsFloat16ExtendedRange when the translation starts. */
  bool float16_extended_range_ = false;
  /** Taken from IsFloat16ExtendedRangeRenderTargets when the translation starts. */
  bool float16_extended_range_render_targets_ = false;
  /** Set by SetRegisterGradientAniso. */
  bool register_gradient_aniso_ = false;
  /** Set by SetResolutionScaleParamGenGuestPixel. */
  bool resolution_scale_param_gen_guest_pixel_ = false;
  /** Set by SetResolutionScaleParamGenTexelFraction. */
  bool resolution_scale_param_gen_texel_fraction_ = false;
  /** Set by SetResolutionScaleVertexFetchGuestCenter. */
  bool resolution_scale_vertex_fetch_guest_center_ = false;
  /** Set by SetResolutionScaleNativeDraws. */
  bool resolution_scale_native_draws_ = false;
  /** Set by SetFloat16RenderTargetBits. */
  bool float16_render_target_bits_ = false;
  /** Set by SetFixed16S5Point10. */
  bool fixed16_s5_10_ = false;
  /** Set by SetFixed16RemapPerChannel. */
  bool fixed16_remap_per_channel_ = false;
  /** Set by SetSubgroupVoteControlFlow. */
  bool subgroup_vote_control_flow_ = false;
  /** Set by SetWindowOffsetInEDRAMBase. */
  bool window_offset_in_edram_base_ = false;
  /** Set by SetInterlockFixedPointBlend. */
  bool interlock_fixed_point_blend_ = false;
  /** Set by SetInterlockZpdCounter. */
  bool interlock_zpd_counter_ = false;
  /** Set by SetHostRenderTargetExactColor. */
  bool host_render_target_exact_color_ = false;
  /** Set by SetFetch2DAs3D. */
  bool fetch_2d_as_3d_ = false;
  /** Set by SetScaledTextureOffsets. */
  bool scaled_texture_offsets_ = true;
  /** Set by SetTextureCoordinateSnap. */
  bool texture_coordinate_snap_ = false;
  /** Set by SetInterlockXenosSamplePositions. */
  bool interlock_xenos_sample_positions_ = false;
  /** Set by SetTextureTriClamp. */
  bool texture_tri_clamp_ = false;
  /** Whether the result of the ALU operation being translated may reach a sensitive use. */
  bool alu_result_rounding_sensitive_ = false;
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
  /** uint, with SetInterlockZpdCounter, the samples that passed, added after the interlock. */
  spv::Id var_main_fsi_zpd_samples_;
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
  /** Which lanes pass the exec conditional when it is based on the predicate. */
  PredicateVote cf_exec_predicate_vote_ = PredicateVote::kPerLane;
  /** With cf_instruction_predicate_merge_ set, the expected predicate value. */
  bool cf_instruction_predicate_condition_;
  /** Which lanes pass the instruction level conditional when it is open. */
  PredicateVote cf_instruction_predicate_vote_ = PredicateVote::kPerLane;
  /**
   * True when a `setp` occurred in the current exec before the current instruction, so the
   * instruction level predicate can differ from the exec level one and two execs with the same
   * predicate condition cannot merge.
   */
  bool cf_exec_predicate_written_;
};

}  // namespace rex::gpu
