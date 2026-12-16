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

#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <rex/assert.h>
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/alu_precision.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>
#include "gpu/xenos/pipeline/shader/translator.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include <rex/math.h>
#include <rex/string/text.h>
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::gpu {

/**
 * Generates shader model 5.1 bytecode for Direct3D 12.
 *
 * DXBC restricts operand usage, so emitted sequences must match what FXC produces.
 *
 * Stage linkage must hold between the VS and PS and for everything between them, such as geometry
 * shaders and built in pixel shaders. The head of the parameters must match between producer and
 * consumer, the tail may differ per stage or be cut off.
 * - TEXCOORD interpolators go VS to GS to PS and every used one is referenced in all stages.
 * - XESPRITETEXCOORD point coordinates go GS to PS and are present in none or all when drawing
 * points with PsParamGen.
 * - SV_Position goes VS to GS to PS and is placed last in the PS so it can be removed without
 * affecting linkage.
 * - SV_ClipDistance goes VS to GS or RS.
 * - SV_CullDistance, then the vertex kill AND operator in another SV_CullDistance, go VS to GS or
 * RS.
 * - XEPSIZE point size goes VS to GS only.
 */
/** What the D3D12 driver asks of the translator. */
struct DXBCOptions {
  bool source_map = false;
  bool use_switch = true;
  bool fuzzy_alpha_epsilon = false;
  bool scaled_texture_offsets = true;
  /** XenosSettings::resolution_scale_param_gen_guest_pixel. */
  bool param_gen_guest_pixel = false;
  /** XenosSettings::resolution_scale_param_gen_texel_fraction. */
  bool param_gen_texel_fraction = false;
  /** XenosSettings::resolution_scale_vertex_fetch_guest_center. */
  bool vertex_fetch_guest_center = false;
  /**
   * RenderTargetCache::IsDrawScaleNativePossible: pixel shaders take the positions of draws at 1x,
   * which SystemConstants::draw_resolution_scale_native flags, in guest pixels.
   */
  bool resolution_scale_native_draws = false;
  /** XenosSettings::texture_register_gradient_aniso. */
  bool register_gradient_aniso = false;
  /**
   * XenosSettings::texture_fetch_2d_as_3d: 2D fetches and getCompTexLOD2D of every shader bind 3D
   * textures, and in the modifications with fetch_2d_as_3d, they are 3D fetches with Z from the
   * third source component.
   */
  bool fetch_2d_as_3d = false;
  /** XenosSettings::texture_coordinate_snap. */
  bool texture_coordinate_snap = false;
  /** ROV takes depth at the Xenos sample positions, which the command list sets. */
  bool interlock_xenos_sample_positions = false;
  /** XenosSettings::texture_tri_clamp. */
  bool texture_tri_clamp = false;
  /** XenosSettings::interlock_fixed_point_blend. */
  bool interlock_fixed_point_blend = false;
  /** XenosSettings::host_render_target_exact_color, without ROV. */
  bool host_render_target_exact_color = false;
  /**
   * XenosSettings::fixed16_render_target_s5_10: ROV packs and unpacks 16-bit fixed components with
   * 10 fraction bits, and host render targets undo that remap for the blend inputs.
   */
  bool fixed16_s5_10 = false;
  /**
   * XenosSettings::fixed16_remap_per_channel: the alpha of host render targets takes
   * SystemConstants::color_alpha_exp_bias, so 16-bit fixed ones can remap it apart from the color.
   */
  bool fixed16_remap_per_channel = false;
  /**
   * XenosSettings::float16_render_target_bits: host render targets take the float16 bits of the
   * color, multiplied by float16_bits::kUnorm16Scale, in the 16-bit float targets that
   * SystemConstants::color_float16_bits selects, bound through 16-bit unorm views.
   */
  bool float16_render_target_bits = false;
  /** XenosSettings::zpd_interlock_counter, with ROV. */
  bool interlock_zpd_counter = false;
  /** RenderTargetCache::IsWindowOffsetInEDRAMBase. */
  bool window_offset_in_edram_base = false;
};

class DXBCShaderTranslator : public ShaderTranslator {
 public:
  DXBCShaderTranslator(const XenosSettings& settings, const DXBCOptions& options,
                       gpu::GraphicsProvider::GPUVendorID vendor_id, bool bindless_resources_used,
                       bool edram_rov_used, bool gamma_render_target_as_unorm8 = false,
                       bool msaa_2x_supported = true, u32 draw_resolution_scale_x = 1,
                       u32 draw_resolution_scale_y = 1, bool force_emit_source_map = false);
  ~DXBCShaderTranslator() override;

  const DXBCOptions& GetOptions() const { return options_; }
  void SetOptions(const DXBCOptions& options);

  union Modification {
    /**
     * Layout version in 0xYYYYMMDD form, added to PipelineDescription::kVersion for the pipeline
     * storage version. Only ever increase it, on incompatible layout changes.
     */
    static constexpr u32 kVersion = 0x20261221;

    // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
    enum class DepthStencilMode : u32 {
      kNoModifiers,
      /**
       * Enables [earlydepthstencil] when alpha test and alpha to coverage are disabled, ignored if
       * the shader blocks early Z writes.
       */
      kEarlyHint,
      /**
       * Converts depth to the nearest 32 bit float exactly representable as 20e4, rounding towards
       * zero, for invariance when the guest reuploads a resolved depth buffer to EDRAM.
       *
       * Allows SV_DepthLessEqual for early Z culling. MSAA needs per sample depth, so the pixel
       * shader runs at sample frequency. Viewport depth bounds must be snapped to float24.
       */
      kFloat24Truncating,
      /**
       * Like kFloat24Truncating but rounds to nearest even and always writes SV_Depth, since
       * rounding up gives a bigger value.
       */
      kFloat24Rounding,
    };

    u64 value;
    struct VertexShaderModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      u32 user_clip_plane_count : 3;
      u32 user_clip_plane_cull : 1;
      u32 vertex_kill_and : 1;
      u32 output_point_size : 1;
      /** Value from SQ_PROGRAM_CNTL. */
      u32 dynamic_addressable_register_count : 8;
      /** Value of PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives. */
      u32 point_ps_ucp_mode : 2;
      Shader::HostVertexShaderType host_vertex_shader_type : Shader::kHostVertexShaderTypeBitCount;
      /** draw_state::DrawClipping fields, clip and cull distances from the raw position. */
      u32 z_clip_distances : 1;
      u32 z_clip_near_at_minus_w : 1;
      u32 guard_band_clip_distances : 1;
      u32 discard_band_cull_distances : 1;
      /** Writes a vertex serial number to r2.x, draw_state::IsVertexGenIndexWritten. */
      u32 gen_index_vtx : 1;
      /**
       * Divides the position and the clip and cull distances by |W|,
       * draw_state::IsPerspectiveCorrectionDisabled.
       */
      u32 persp_corr_dis : 1;
      /**
       * With DXBCOptions::fetch_2d_as_3d, a 2D fetch of the shader reads a 3D or stacked texture,
       * so the 2D fetches are 3D ones.
       */
      u32 fetch_2d_as_3d : 1;
      /** Domain shaders only, draw_state::GetTessellationMode. */
      u32 tessellation_mode : 2;
    } vertex;
    struct PixelShaderModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      /**
       * The interpolators of interpolator_mask sampled at the centroid, and the one bit outside
       * interpolator_mask of the PsParamGen register, if any, as in GetParamGenInterpolator.
       */
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      /** With ROV, the format of render target 3, as rov_rt0_format. */
      u32 rov_rt3_format : 4;
      /** As vertex.fetch_2d_as_3d. */
      u32 fetch_2d_as_3d : 1;
      /**
       * Must be set for point primitives and clear otherwise with a PsParamGen register. Enables
       * the point sprite coordinates input and changes the PsParamGen flag bits.
       */
      u32 param_gen_point : 1;
      u32 dynamic_addressable_register_count : 8;
      /**
       * Without ROV, a DepthStencilMode. With ROV, 0 for the run-time sample count, else 1 +
       * xenos::MSAASamples, read through GetROVMSAASamples.
       */
      DepthStencilMode depth_stencil_mode : 2;
      /** With ROV, set when the draw has no depth or stencil test or write. */
      u32 rov_depth_stencil_disabled : 1;
      /** With ROV, 0 for the run-time format, else EncodeROVColorFormat of the format. */
      u32 rov_rt0_format : 4;
      u32 rov_rt1_format : 4;
      u32 rov_rt2_format : 4;
      /** With ROV, set when every render target the draw writes has no blending. */
      u32 rov_no_blend : 1;
      /**
       * Set by SetFlatInterpolators: interpolators_centroid has the interpolators of
       * interpolator_mask that take the value of the first vertex, instead of the ones sampled at
       * the centroid.
       */
      u32 interpolators_flat : 1;
      /** With interpolators_flat, whether the others are sampled at the centroid. */
      u32 interpolators_smooth_centroid : 1;
    } pixel;
    /**
     * Pixel modification without ROV. The fields after depth_stencil_mode reuse the ROV fields of
     * pixel.
     */
    struct PixelShaderRTVModification {
      u32 interpolator_mask : xenos::kMaxInterpolators;
      u32 interpolators_centroid : xenos::kMaxInterpolators;
      /** GetTextureFetchVariant for all textures that tfetch instructions use. */
      u32 texture_fetch_variant : kTextureFetchVariantBits;
      u32 : 1;
      u32 fetch_2d_as_3d : 1;
      u32 param_gen_point : 1;
      u32 dynamic_addressable_register_count : 8;
      DepthStencilMode depth_stencil_mode : 2;
      /** A bit per render target, from draw_state::GetMinMaxSourceAlphaPremultiplyMasks. */
      u32 premultiply_color_by_source_alpha : xenos::kMaxColorRenderTargets;
      u32 premultiply_alpha_by_source_alpha : xenos::kMaxColorRenderTargets;
      /**
       * From draw_state::IsRT0DualSourceBlendNeeded. RT0 also outputs its source without the
       * 16-bit fixed divide by 32 to o1 for SRC1 blend factors.
       */
      u32 rt0_dual_source_blend : 1;
      /**
       * A bit per render target, from draw_state::GetMinMaxSourceAlphaPremultiplyMasks. The
       * pre-multiply takes the source alpha * 32, undoing the 16-bit fixed divide by 32.
       */
      u32 premultiply_source_alpha_fixed16_scaled : xenos::kMaxColorRenderTargets;
      u32 : 1;
      u32 interpolators_flat : 1;
      u32 interpolators_smooth_centroid : 1;
    } pixel_rtv;

    /** Format 8 is not an enumerator, so the codes of the valid formats are never 0. */
    static constexpr u32 EncodeROVColorFormat(xenos::ColorRenderTargetFormat format) {
      REX_ASSERT(xenos::IsColorRenderTargetFormatValid(format));
      return static_cast<u32>(format) ^ 8;
    }
    static constexpr std::optional<xenos::ColorRenderTargetFormat> DecodeROVColorFormat(u32 code) {
      if (!code) {
        return std::nullopt;
      }
      return static_cast<xenos::ColorRenderTargetFormat>(code ^ 8);
    }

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
    /** The interpolators of interpolator_mask sampled at the centroid. */
    u32 GetCentroidInterpolators() const {
      if (pixel.interpolators_flat) {
        return pixel.interpolators_smooth_centroid
                   ? pixel.interpolator_mask & ~u32{pixel.interpolators_centroid}
                   : 0;
      }
      return pixel.interpolators_centroid & pixel.interpolator_mask;
    }
    /** The interpolators of interpolator_mask that take the value of the first vertex. */
    u32 GetFlatInterpolators() const {
      return pixel.interpolators_flat ? pixel.interpolators_centroid & pixel.interpolator_mask : 0;
    }
    /**
     * To be set after the other interpolator fields. Where only a part of the other interpolators
     * is sampled at the centroid, they all are at the center.
     */
    void SetFlatInterpolators(u32 interpolators) {
      interpolators &= pixel.interpolator_mask;
      if (!interpolators) {
        return;
      }
      const u32 smooth = pixel.interpolator_mask & ~interpolators;
      pixel.interpolators_smooth_centroid =
          static_cast<u32>(smooth && (GetCentroidInterpolators() & smooth) == smooth);
      pixel.interpolators_centroid =
          (pixel.interpolators_centroid & ~u32{pixel.interpolator_mask}) | interpolators;
      pixel.interpolators_flat = 1;
    }
    /** Takes the register from interpolator_mask, so to be set after it. */
    void SetParamGenInterpolator(u32 interpolator) {
      REX_ASSERT(interpolator < xenos::kMaxInterpolators);
      const u32 param_gen = UINT32_C(1) << interpolator;
      pixel.interpolator_mask &= ~param_gen;
      pixel.interpolators_centroid =
          (pixel.interpolators_centroid & pixel.interpolator_mask) | param_gen;
    }

    /** With ROV, the guest sample count the pixel shader is for, nullopt for the run-time one. */
    std::optional<xenos::MSAASamples> GetROVMSAASamples() const {
      const u32 mode = static_cast<u32>(pixel.depth_stencil_mode);
      if (!mode) {
        return std::nullopt;
      }
      return static_cast<xenos::MSAASamples>(mode - 1);
    }
    void SetROVMSAASamples(xenos::MSAASamples samples) {
      REX_ASSERT(samples <= xenos::MSAASamples::k4X);
      pixel.depth_stencil_mode = static_cast<DepthStencilMode>(static_cast<u32>(samples) + 1);
    }

    /** With ROV, the format of a render target fixed at translation, nullopt for run time. */
    std::optional<xenos::ColorRenderTargetFormat> GetROVColorFormat(u32 rt_index) const {
      switch (rt_index) {
        case 0:
          return DecodeROVColorFormat(pixel.rov_rt0_format);
        case 1:
          return DecodeROVColorFormat(pixel.rov_rt1_format);
        case 2:
          return DecodeROVColorFormat(pixel.rov_rt2_format);
        case 3:
          return DecodeROVColorFormat(pixel.rov_rt3_format);
        default:
          return std::nullopt;
      }
    }
    void SetROVColorFormat(u32 rt_index, xenos::ColorRenderTargetFormat format) {
      REX_ASSERT(rt_index < xenos::kMaxColorRenderTargets);
      const u32 code = EncodeROVColorFormat(format);
      switch (rt_index) {
        case 0:
          pixel.rov_rt0_format = code;
          break;
        case 1:
          pixel.rov_rt1_format = code;
          break;
        case 2:
          pixel.rov_rt2_format = code;
          break;
        case 3:
          pixel.rov_rt3_format = code;
          break;
        default:
          break;
      }
    }

    /** User clip planes in clip mode, the first clip distances. */
    u32 GetVertexUserClipDistanceCount() const {
      return vertex.user_clip_plane_cull ? 0 : vertex.user_clip_plane_count;
    }
    /** Raw position Z, then guard band, clip distances after the user clip plane ones. */
    u32 GetVertexRawClipDistanceCount() const {
      return (vertex.z_clip_distances ? 2 : 0) + (vertex.guard_band_clip_distances ? 4 : 0);
    }
    u32 GetVertexClipDistanceCount() const {
      return GetVertexUserClipDistanceCount() + GetVertexRawClipDistanceCount();
    }
    /** User clip planes in cull mode, the vertex kill one, then the discard band ones. */
    u32 GetVertexCullDistanceCount() const {
      return (vertex.user_clip_plane_cull ? vertex.user_clip_plane_count : 0) +
             vertex.vertex_kill_and + (vertex.discard_band_cull_distances ? 4 : 0);
    }
  };

  /** Constant buffer registers in space 0. */
  enum class CbufferRegister : u8 {
    kSystemConstants,
    kFloatConstants,
    kBoolLoopConstants,
    kFetchConstants,
    kDescriptorIndices,
  };

  /** Some flags are referenced in xenos_draw.hlsli and must stay in sync with it. */
  enum : u32 {
    kSysFlagSharedMemoryIsUAVShift,
    kSysFlagXYDividedByWShift,
    kSysFlagZDividedByWShift,
    kSysFlagWNotReciprocalShift,
    kSysFlagPrimitivePolygonalShift,
    kSysFlagPrimitiveLineShift,
    kSysFlagDepthFloat24Shift,
    kSysFlagAlphaPassIfLessShift,
    kSysFlagAlphaPassIfEqualShift,
    kSysFlagAlphaPassIfGreaterShift,
    kSysFlagConvertColor0ToGammaShift,
    kSysFlagConvertColor1ToGammaShift,
    kSysFlagConvertColor2ToGammaShift,
    kSysFlagConvertColor3ToGammaShift,

    kSysFlagROVDepthStencilShift,
    kSysFlagROVDepthPassIfLessShift,
    kSysFlagROVDepthPassIfEqualShift,
    kSysFlagROVDepthPassIfGreaterShift,
    /** Set to write the new depth, clear to keep the old one when the depth test passes. */
    kSysFlagROVDepthWriteShift,
    kSysFlagROVStencilTestShift,
    /**
     * Writes a stencil value that differs from the depth buffer even when the depth and stencil
     * test failed, without running the rest of the shader. Used when alpha test and alpha to
     * coverage are disabled. Ignored when the shader has kill instructions or writes depth.
     */
    kSysFlagROVDepthStencilEarlyWriteShift,

    kSysFlagCount,

    kSysFlagSharedMemoryIsUAV = 1u << kSysFlagSharedMemoryIsUAVShift,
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
    kSysFlagROVDepthStencil = 1u << kSysFlagROVDepthStencilShift,
    kSysFlagROVDepthPassIfLess = 1u << kSysFlagROVDepthPassIfLessShift,
    kSysFlagROVDepthPassIfEqual = 1u << kSysFlagROVDepthPassIfEqualShift,
    kSysFlagROVDepthPassIfGreater = 1u << kSysFlagROVDepthPassIfGreaterShift,
    kSysFlagROVDepthWrite = 1u << kSysFlagROVDepthWriteShift,
    kSysFlagROVStencilTest = 1u << kSysFlagROVStencilTestShift,
    kSysFlagROVDepthStencilEarlyWrite = 1u << kSysFlagROVDepthStencilEarlyWriteShift,
  };
  static_assert(kSysFlagCount <= 32, "Too many flags in the system constants");

  /**
   * Layout changes require updating SystemConstants::Index, kSystemConstantRDEF and
   * d3d12/shaders/xenos_draw.hlsli.
   */
  struct SystemConstants {
    u32 flags;
    union {
      struct {
        f32 tessellation_factor_range_min;
        f32 tessellation_factor_range_max;
      };
      f32 tessellation_factor_range[2];
    };
    u32 line_loop_closing_index;

    xenos::Endian vertex_index_endian;
    u32 vertex_index_offset;
    union {
      struct {
        u32 vertex_index_min;
        u32 vertex_index_max;
      };
      u32 vertex_index_min_max[2];
    };

    f32 user_clip_planes[6][4];

    f32 ndc_scale[3];
    f32 point_vertex_diameter_min;

    f32 ndc_offset[3];
    f32 point_vertex_diameter_max;

    f32 point_constant_diameter[2];
    /** Converts diameter in guest screen coordinates to radius in NDC for the host viewport. */
    f32 point_screen_diameter_to_ndc_radius[2];

    /**
     * Post swizzle TextureSign values, 1 byte per needed component of each of the 32 texture
     * fetch constants.
     */
    u32 texture_swizzled_signs[8];

    u32 textures_resolution_scaled;
    /**
     * Log2 of the X and Y sample size, used for alpha to mask and for EDRAM addressing with ROV
     * MSAA.
     */
    u32 sample_count_log2[2];
    f32 alpha_test_reference;

    /**
     * 0 when alpha to mask is disabled. When enabled, bits 0 to 7 are sample offsets and bit 8 is
     * set.
     */
    u32 alpha_to_mask;
    u32 edram_32bpp_tile_pitch_dwords_scaled;
    u32 edram_depth_base_dwords_scaled;
    u32 padding_edram_depth_base_dwords_scaled;

    f32 color_exp_bias[4];

    union {
      struct {
        f32 edram_poly_offset_front_scale;
        f32 edram_poly_offset_front_offset;
      };
      f32 edram_poly_offset_front[2];
    };
    union {
      struct {
        f32 edram_poly_offset_back_scale;
        f32 edram_poly_offset_back_offset;
      };
      f32 edram_poly_offset_back[2];
    };

    /**
     * Stencil function and operations match the RB_DEPTHCONTROL layout.
     *
     * - Bits 0 to 2 are the comparison function (bit 0 less, bit 1 equal, bit 2 greater).
     * - Bits 3 to 5 are the fail operation.
     * - Bits 6 to 8 are the pass operation.
     * - Bits 9 to 11 are the depth fail operation.
     */
    union {
      struct {
        u32 edram_stencil_front_reference;
        u32 edram_stencil_front_read_mask;
        u32 edram_stencil_front_write_mask;
        u32 edram_stencil_front_func_ops;

        u32 edram_stencil_back_reference;
        u32 edram_stencil_back_read_mask;
        u32 edram_stencil_back_write_mask;
        u32 edram_stencil_back_func_ops;
      };
      struct {
        u32 edram_stencil_front[4];
        u32 edram_stencil_back[4];
      };
      u32 edram_stencil[2][4];
    };

    u32 edram_rt_base_dwords_scaled[4];

    /**
     * Render target format combined with RenderTargetCache::kPSIColorFormatFlag values from
     * RenderTargetCache::AddPSIColorFormatFlags.
     */
    u32 edram_rt_format_flags[4];

    /**
     * Color clamp values applied before blending or storing, ordered low color, low alpha, high
     * color, high alpha.
     */
    f32 edram_rt_clamp[4][4];

    /**
     * Mask applied to the old packed render target data and, inverted, to the new packed data
     * before storing. When 0 and not blending, reading the old data from EDRAM is not required.
     */
    u32 edram_rt_keep_mask[4][2];

    /**
     * RB_BLENDCONTROL factors and operations masked with 0x1FFF1FFF. A value of 0x00010001 (1 *
     * src + 0 * dst) disables blending for the render target.
     */
    u32 edram_rt_blend_factors_ops[4];

    f32 edram_blend_constant[4];

    /** GetTextureConversionBits of every texture fetch constant. */
    alignas(16) u32 texture_conversion_bits[32];

    /** PA_CL_GB_HORZ_CLIP_ADJ, PA_CL_GB_VERT_CLIP_ADJ, PA_CL_GB_HORZ_DISC_ADJ, VERT_DISC_ADJ. */
    f32 guard_band_adj[4];

    /**
     * 1 bit per texture fetch constant that references a 2D draw resolution scaled resolve texture
     * the guest size of the scissor, for fetches at the guest pixel restoring the host pixel's
     * place.
     */
    u32 textures_scissor_sized;

    /**
     * Host render targets with DXBCOptions::float16_render_target_bits, a bit per 16-bit float
     * render target that the draw writes as float16 bits.
     */
    u32 color_float16_bits;

    /**
     * With DXBCOptions::resolution_scale_native_draws, 1 for a draw at 1x, kept there by
     * draw_resolution_scale_threshold, whose positions are in guest pixels.
     */
    u32 draw_resolution_scale_native;

    /**
     * host_render_target_color::GetColorConversion of each color render target, 0 to leave the
     * conversion to the host.
     */
    alignas(16) u32 color_conversion[4];

    /**
     * Host render targets with DXBCOptions::fixed16_remap_per_channel, color_exp_bias of the alpha,
     * which a 16-bit fixed render target may take without the remap.
     */
    f32 color_alpha_exp_bias[4];

    /**
     * PA_SC_WINDOW_OFFSET added to the PsParamGen position, with the window offset in the EDRAM
     * bases, 0 with it in the viewport. Only shaders with DXBCOptions::window_offset_in_edram_base
     * or using the occlusion counter declare the constants from here.
     */
    alignas(16) f32 param_gen_window_offset[2];

    /**
     * With DXBCOptions::interlock_zpd_counter, the zpd_interlock_counter slot the draw adds its
     * samples to, zpd_interlock_counter::kNoSlot for none. Only pixel shaders using the counter
     * declare it.
     */
    u32 zpd_counter_index;

    /**
     * GuestPixelSnapConstants, all zero when the draw is not snapped. Only for the geometry
     * shaders, translated shaders do not declare the constants from here.
     */
    alignas(16) f32 snap_ndc_to_guest_scale[2];
    f32 snap_ndc_to_guest_offset[2];
    f32 snap_quantization;
    f32 snap_center_offset;

   private:
    friend class DXBCShaderTranslator;

    enum class Index : u8 {
      kFlags,
      kTessellationFactorRange,
      kLineLoopClosingIndex,

      kVertexIndexEndian,
      kVertexIndexOffset,
      kVertexIndexMinMax,

      kUserClipPlanes,

      kNDCScale,
      kPointVertexDiameterMin,

      kNDCOffset,
      kPointVertexDiameterMax,

      kPointConstantDiameter,
      kPointScreenDiameterToNDCRadius,

      kTextureSwizzledSigns,

      kTexturesResolutionScaled,
      kSampleCountLog2,
      kAlphaTestReference,

      kAlphaToMask,
      kEDRAM32bppTilePitchDwordsScaled,
      kEDRAMDepthBaseDwordsScaled,

      kColorExpBias,

      kEDRAMPolyOffsetFront,
      kEDRAMPolyOffsetBack,

      kEDRAMStencil,

      kEDRAMRTBaseDwordsScaled,

      kEDRAMRTFormatFlags,

      kEDRAMRTClamp,

      kEDRAMRTKeepMask,

      kEDRAMRTBlendFactorsOps,

      kEDRAMBlendConstant,

      kTextureConversionBits,

      kGuardBandAdj,

      kTexturesScissorSized,
      kColorFloat16Bits,
      kDrawResolutionScaleNative,

      kColorConversion,

      kColorAlphaExpBias,

      kParamGenWindowOffset,

      kZpdCounterIndex,

      kCount,
    };
    static_assert(std::to_underlying(Index::kCount) <= 64,
                  "Too many system constants, can't use uint64_t for usage bits");
  };

  enum class SRVSpace : u8 {
    /** Uses the SRVMainRegister t# layout. */
    kMain,
    kBindlessTextures2DArray,
    kBindlessTextures3D,
  };

  /** Shader resource view registers in SRVSpace::kMain. */
  enum class SRVMainRegister : u8 {
    kSharedMemory,
    kBindfulTexturesStart,
  };

  /**
   * At most 192 textures, from 32 fetch constants times 2D array, 3D or cube dimensions and signed
   * or unsigned.
   */
  static constexpr u32 kMaxTextureBindingIndexBits = 8;
  static constexpr u32 kMaxTextureBindings = (1 << kMaxTextureBindingIndexBits) - 1;
  struct TextureBinding {
    u32 bindful_srv_index;
    u32 bindful_srv_rdef_name_ptr;
    u32 bindless_descriptor_index;
    u32 fetch_constant;
    xenos::FetchOpDimension dimension;
    bool is_signed;
    std::string bindful_name;
  };

  /**
   * Limit of sampler bindings so the count packs into 32 bit map keys such as root signature keys.
   */
  static constexpr u32 kMaxSamplerBindingIndexBits = 7;
  static constexpr u32 kMaxSamplerBindings = (1 << kMaxSamplerBindingIndexBits) - 1;
  struct SamplerBinding {
    u32 bindless_descriptor_index;
    u32 fetch_constant;
    xenos::TextureFilter mag_filter;
    xenos::TextureFilter min_filter;
    xenos::TextureFilter mip_filter;
    xenos::AnisoFilter aniso_filter;
    std::string bindful_name;
  };

  /** Unordered access view registers in space 0. */
  enum class UAVRegister : u8 {
    kSharedMemory,
    kEDRAM,
    /** The zpd_interlock_counter buffer, with ROV and DXBCOptions::interlock_zpd_counter. */
    kZpdCounter,
  };

  u64 GetDefaultVertexShaderModification(u32 dynamic_addressable_register_count,
                                         Shader::HostVertexShaderType host_vertex_shader_type =
                                             Shader::HostVertexShaderType::kVertex) const override;
  u64 GetDefaultPixelShaderModification(u32 dynamic_addressable_register_count) const override;

  /**
   * Creates a pixel shader without color outputs.
   *
   * Resets the translator state.
   */
  std::vector<u8> CreateDepthOnlyPixelShader(Modification::DepthStencilMode depth_stencil_mode =
                                                 Modification::DepthStencilMode::kNoModifiers);

  /**
   * Converts a color externally clamped to [0, 31.875] to 7e3 floating point in bits 0 to 9,
   * rounding to nearest even.
   *
   * Source and destination may be the same, the temporary must differ from both.
   *
   * @param f10_temp Temporary register receiving the 7e3 value.
   * @param f32_temp Temporary register holding the clamped float32 source.
   * @param temp_temp Scratch temporary register.
   */
  static void PreClampedFloat32To7e3(dxbc::Assembler& a, u32 f10_temp, u32 f10_temp_component,
                                     u32 f32_temp, u32 f32_temp_component, u32 temp_temp,
                                     u32 temp_temp_component);
  /**
   * Like PreClampedFloat32To7e3 but clamps the input to [0, 31.875].
   *
   * @param f10_temp Temporary register receiving the 7e3 value.
   * @param f32_temp Temporary register holding the float32 source.
   * @param temp_temp Scratch temporary register.
   */
  static void UnclampedFloat32To7e3(dxbc::Assembler& a, u32 f10_temp, u32 f10_temp_component,
                                    u32 f32_temp, u32 f32_temp_component, u32 temp_temp,
                                    u32 temp_temp_component);
  /**
   * Converts the 7e3 number in bits [f10_shift, f10_shift + 10) to a 32 bit float.
   *
   * The temporaries must differ from each other, one may be the source. The destination may be
   * anything writable.
   *
   * @param f32 Destination receiving the float32 result.
   * @param f10_temp Temporary register holding the 7e3 source.
   * @param f10_shift Bit offset of the 7e3 number in the source.
   * @param temp1_temp First scratch temporary register.
   * @param temp2_temp Second scratch temporary register.
   */
  static void Float7e3To32(dxbc::Assembler& a, const dxbc::Dest& f32, u32 f10_temp,
                           u32 f10_temp_component, u32 f10_shift, u32 temp1_temp,
                           u32 temp1_temp_component, u32 temp2_temp, u32 temp2_temp_component);
  /**
   * Converts a depth externally clamped to [0, 2) to 20e4 floating point in bits 0 to 23, rounding
   * to nearest even or towards zero.
   *
   * Source and destination may be the same, the temporary must differ from both.
   *
   * @param f24_temp Temporary register receiving the 20e4 value.
   * @param f32_temp Temporary register holding the clamped float32 source.
   * @param temp_temp Scratch temporary register.
   * @param round_to_nearest_even Whether to round to nearest even instead of towards zero.
   * @param remap_from_0_to_0_5 Whether the input has 0...1 pre remapped to 0...0.5.
   */
  static void PreClampedDepthTo20e4(dxbc::Assembler& a, u32 f24_temp, u32 f24_temp_component,
                                    u32 f32_temp, u32 f32_temp_component, u32 temp_temp,
                                    u32 temp_temp_component, bool round_to_nearest_even,
                                    bool remap_from_0_to_0_5);
  /**
   * Converts the 20e4 number in bits [f24_shift, f24_shift + 24) to a 32 bit float.
   *
   * The temporaries must differ from each other, one may be the source. The destination may be
   * anything writable.
   *
   * @param f32 Destination receiving the float32 result.
   * @param f24_temp Temporary register holding the 20e4 source.
   * @param f24_shift Bit offset of the 20e4 number in the source.
   * @param temp1_temp First scratch temporary register.
   * @param temp2_temp Second scratch temporary register.
   * @param remap_to_0_to_0_5 Whether 0...1 in float24 maps to 0...0.5 in float32.
   */
  static void Depth20e4To32(dxbc::Assembler& a, const dxbc::Dest& f32, u32 f24_temp,
                            u32 f24_temp_component, u32 f24_shift, u32 temp1_temp,
                            u32 temp1_temp_component, u32 temp2_temp, u32 temp2_temp_component,
                            bool remap_to_0_to_0_5);

  /**
   * Converts a scalar from piecewise linear gamma to linear, saturating the source internally
   * unless it is pre saturated.
   *
   * The target may be the same as the source, the temporaries must differ from both.
   *
   * @param target_temp Temporary register receiving the linear value.
   * @param source_temp Temporary register holding the gamma source.
   * @param source_pre_saturated Whether the source is saturated.
   * @param temp1 First scratch temporary register.
   * @param temp2 Second scratch temporary register.
   */
  static void PWLGammaToLinear(dxbc::Assembler& a, u32 target_temp, u32 target_temp_component,
                               u32 source_temp, u32 source_temp_component,
                               bool source_pre_saturated, u32 temp1, u32 temp1_component, u32 temp2,
                               u32 temp2_component);
  /**
   * Converts an 8 bit piecewise linear gamma value held as a uint to linear, like
   * xenos::PWLGammaByteToRoundTripLinear, so storage in UNORM16 encodes back to the same byte.
   *
   * The target may be the same as the source, the temporaries must differ from both.
   *
   * @param target_temp Temporary register receiving the linear value.
   * @param source_temp Temporary register holding the gamma byte.
   * @param temp1 First scratch temporary register.
   * @param temp2 Second scratch temporary register.
   */
  static void PWLGammaByteToRoundTripLinear(dxbc::Assembler& a, u32 target_temp,
                                            u32 target_temp_component, u32 source_temp,
                                            u32 source_temp_component, u32 temp1,
                                            u32 temp1_component, u32 temp2, u32 temp2_component);
  /**
   * Converts a pre saturated scalar from linear to piecewise linear gamma.
   *
   * The target may be the same as the source or as temp_or_target but not both, and temp_or_target
   * must differ from the source. temp_non_target must differ from all others.
   *
   * @param target_temp Temporary register receiving the gamma value.
   * @param source_temp Temporary register holding the linear source.
   * @param temp_or_target Scratch temporary register that may be the target.
   * @param temp_non_target Scratch temporary register distinct from all others.
   */
  static void PreSaturatedLinearToPWLGamma(dxbc::Assembler& a, u32 target_temp,
                                           u32 target_temp_component, u32 source_temp,
                                           u32 source_temp_component, u32 temp_or_target,
                                           u32 temp_or_target_component, u32 temp_non_target,
                                           u32 temp_non_target_component);

 protected:
  void Reset() override;

  u32 GetModificationRegisterCount() const override;

  void StartTranslation() override;
  std::vector<u8> CompleteTranslation() override;
  void PostTranslation() override;

  void ProcessLabel(u32 cf_index) override;

  void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override;
  void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override;
  void ProcessLoopStartInstruction(const ParsedLoopStartInstruction& instr) override;
  void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) override;
  void ProcessCallInstruction(const ParsedCallInstruction& instr) override;
  void ProcessReturnInstruction(const ParsedReturnInstruction& instr) override;
  void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override;
  void ProcessAllocInstruction(const ParsedAllocInstruction& instr, u8 export_em) override;

  void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& guest_instr) override;
  void ProcessALUInstruction(const ParsedALUInstruction& instr,
                             u8 memexport_em_potentially_written_before) override;

 private:
  /** Changing these requires updating WriteInputSignature and WriteOutputSignature. */
  static constexpr u32 kInRegisterVSVertexIndex = 0;
  static constexpr u32 kInRegisterDSControlPointIndex = 0;

  void MarkSystemConstantUsed(SystemConstants::Index index) {
    system_constants_used_ |= static_cast<u64>(1) << static_cast<u32>(index);
  }
  /**
   * Builds a constant buffer source for a system constant.
   *
   * Swizzle components are relative to the first component of the vector at the offset, so XXXX
   * selects a scalar and moves to YYYY when it sits at +4 in its 16 byte vector. Out of bounds
   * components are allowed and discarded later.
   *
   * @param offset offsetof(SystemConstants, field).
   * @param swizzle Swizzle relative to the first component at the offset.
   * @return Constant buffer source for the requested components.
   */
  dxbc::Src GetSystemConstantSrc(size_t offset, u32 swizzle) const {
    u32 first_component = static_cast<u32>((offset >> 2) & 3);
    return dxbc::Src::CB(
        cbuffer_index_system_constants_, std::to_underlying(CbufferRegister::kSystemConstants),
        static_cast<u32>(offset >> 4),
        std::min((swizzle & 3) + first_component, static_cast<u32>(3)) |
            std::min(((swizzle >> 2) & 3) + first_component, static_cast<u32>(3)) << 2 |
            std::min(((swizzle >> 4) & 3) + first_component, static_cast<u32>(3)) << 4 |
            std::min(((swizzle >> 6) & 3) + first_component, static_cast<u32>(3)) << 6);
  }
  dxbc::Src LoadSystemConstant(SystemConstants::Index index, size_t offset, u32 swizzle) {
    MarkSystemConstantUsed(index);
    return GetSystemConstantSrc(offset, swizzle);
  }
  dxbc::Src LoadFlagsSystemConstant() {
    return LoadSystemConstant(SystemConstants::Index::kFlags, offsetof(SystemConstants, flags),
                              dxbc::Src::kXXXX);
  }
  /** Returns the number of system constants the shader declares, the first of SystemConstants. */
  u32 GetDeclaredSystemConstantCount() const;
  /** Returns the size of the declared system constants, aligned to vectors. */
  u32 GetDeclaredSystemConstantsSize() const;

  Modification GetDXBCShaderModification() const {
    return Modification(GetCurrentTranslation().GetModification());
  }

  /** Whether the 2D fetches of the translation are 3D ones. */
  bool AreFetches2DAs3D() const {
    const Modification modification = GetDXBCShaderModification();
    return options_.fetch_2d_as_3d && (IsPixelShader() ? modification.pixel.fetch_2d_as_3d
                                                       : modification.vertex.fetch_2d_as_3d) != 0;
  }

  /** From GetTextureFetchVariant, for the tfetch instructions of the translation. */
  u32 GetFetchVariant() const {
    return IsPixelShader() && !edram_rov_used_
               ? GetDXBCShaderModification().pixel_rtv.texture_fetch_variant
               : 0;
  }

  /** Whether the shader may be of a draw at 1x, with resolution_scale_native_draws. */
  bool IsResolutionScaleNativeDrawPossible() const {
    return options_.resolution_scale_native_draws && IsPixelShader() && !edram_rov_used_ &&
           !is_depth_only_pixel_shader_ &&
           (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1);
  }
  dxbc::Src LoadDrawResolutionScaleNative() {
    return LoadSystemConstant(SystemConstants::Index::kDrawResolutionScaleNative,
                              offsetof(SystemConstants, draw_resolution_scale_native),
                              dxbc::Src::kXXXX);
  }
  /**
   * Returns native_value in draws at 1x with resolution_scale_native_draws, scaled_value otherwise.
   *
   * @param temp_pushed Set when a system temp holds the value, which the caller has to pop.
   */
  dxbc::Src SelectResolutionScaleNative(const dxbc::Src& native_value,
                                        const dxbc::Src& scaled_value, bool& temp_pushed) {
    temp_pushed = IsResolutionScaleNativeDrawPossible();
    if (!temp_pushed) {
      return scaled_value;
    }
    const u32 temp = PushSystemTemp();
    a_.OpMovC(dxbc::Dest::R(temp), LoadDrawResolutionScaleNative(), native_value, scaled_value);
    return dxbc::Src::R(temp);
  }

  /** Returns the register of the PsParamGen position, UINT32_MAX if not generated. */
  u32 GetPSParamGenInterpolator() const;
  /**
   * Whether the PsParamGen position is the guest pixel's at resolution scale rather than the host
   * pixel's.
   */
  bool IsPSParamGenPositionGuestPixel() const;
  /** Whether interpolants are taken at the guest pixel center for vertex fetch addresses. */
  bool IsGuestPixelCenterVertexFetchNeeded() const;
  /**
   * Returns the axes of a 2D texture fetch with coordinates only from the PsParamGen position and a
   * resolution scale above 1.
   */
  u32 GetParamGenTextureFetchAxes(const ParsedTextureFetchInstruction& instr) const;
  /**
   * Moves the coordinates of the axes, from the guest pixel's PsParamGen position, to the host
   * pixel's place within the guest texel in a scaled texture the size of the scissor.
   */
  void RestoreHostPixelInGuestTexel(const ParsedTextureFetchInstruction& instr, u32 axes,
                                    u32 coord_temp, u32 size_temp, const f32* offsets);
  /**
   * Keeps a fraction of a guest texel added to the host pixel's PsParamGen position within the host
   * texel on the axes, in fetches stepping by one host texel per host pixel.
   */
  void KeepTexelFractionInHostTexel(const ParsedTextureFetchInstruction& instr, u32 axes,
                                    u32 coord_temp, u32 size_temp, const f32* offsets);

  bool IsDXBCVertexShader() const {
    return IsVertexShader() && !Shader::IsHostVertexShaderTypeDomain(
                                   GetDXBCShaderModification().vertex.host_vertex_shader_type);
  }
  bool IsDXBCDomainShader() const {
    return IsVertexShader() && Shader::IsHostVertexShaderTypeDomain(
                                   GetDXBCShaderModification().vertex.host_vertex_shader_type);
  }

  bool IsForceEarlyDepthStencilGlobalFlagEnabled() const {
    return IsPixelShader() &&
           GetDXBCShaderModification().pixel.depth_stencil_mode ==
               Modification::DepthStencilMode::kEarlyHint &&
           !edram_rov_used_ && GetCurrentShader().IsImplicitEarlyZWriteAllowed();
  }

  u32 GetModificationInterpolatorMask() const {
    Modification modification = GetDXBCShaderModification();
    return IsVertexShader() ? modification.vertex.interpolator_mask
                            : modification.pixel.interpolator_mask;
  }

  bool IsSwitchControlFlowUsed() const;

  /** Reports whether a texture fetch takes its LOD from implicit or register gradients. */
  bool TextureFetchUsesComputedLOD(const ParsedTextureFetchInstruction& instr) const {
    return instr.attributes.use_computed_lod &&
           (IsPixelShader() || instr.attributes.use_register_gradients);
  }
  /**
   * Writes the explicit LOD, or the bias of a computed one: the LOD bias of the fetch constant, the
   * register LOD and the LOD bias of the instruction.
   *
   * @param lod_dest One component of a temporary register.
   * @param lod_src The same component.
   */
  void TextureFetchLOD(const ParsedTextureFetchInstruction& instr, const dxbc::Dest& lod_dest,
                       const dxbc::Src& lod_src);
  /**
   * Returns the index of the unbounded SRV array for a dimension, adding it at the first use. Cube
   * maps are 2D arrays of their faces.
   */
  u32 GetBindlessTextureSRVIndex(xenos::FetchOpDimension dimension);
  /** Whether the trilinear threshold may change a fetch: a tfetch whose mip filter may be linear.
   */
  bool IsTextureTriClampPossible(const ParsedTextureFetchInstruction& instr) const {
    return options_.texture_tri_clamp && instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
           (instr.attributes.mip_filter == xenos::TextureFilter::kLinear ||
            instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst);
  }
  /** Writes GetTextureFetchTriClamp to X of a temporary register, using Y. */
  void LoadTextureTriClamp(const ParsedTextureFetchInstruction& instr, u32 tri_clamp_temp);
  /**
   * Applies GetTriClampLOD to a component of a temporary register.
   *
   * @param tri_clamp_temp Has a nonzero tri_clamp in X, overwritten.
   */
  void TextureTriClampLOD(u32 tri_clamp_temp, u32 lod_temp, u32 lod_component);
  /**
   * Scales the gradients of a fetch by GetTriClampGradientScale of the LOD the host takes from
   * them.
   *
   * @param grad_exponent_temp The exponents of 2 in the scales of implicit gradients in X and Y.
   * @param srv_selection_temp With bindless resources, its W is overwritten.
   */
  void TextureTriClampGradients(const ParsedTextureFetchInstruction& instr,
                                u32 coord_and_sampler_temp, u32 size_and_is_3d_temp,
                                u32 grad_h_temp, u32 grad_v_temp, u32 grad_component_count,
                                u32 grad_exponent_temp, const dxbc::Src& sampler,
                                const dxbc::Src& is_all_signed, u32 srv_selection_temp);
  /** The GetTextureConversionBits of a fetch constant. */
  dxbc::Src LoadTextureConversionBits(u32 tfetch_index);
  /** Decodes a component of the fetch result in place, as DecodeTextureUnsignedBiased. */
  void DecodeTextureUnsignedBiasedComponent(u32 tfetch_index, u32 component);
  /** Converts a component of the fetch result in place, as ConvertTextureGamma. */
  void ConvertTextureGammaComponent(u32 tfetch_index, u32 component, bool point_sampling_possible);
  /**
   * Converts the fetch result in place, after the sampling, for the textures of GetFetchVariant.
   *
   * @param signs_temp Temp with the sign of each component.
   */
  void ConvertPlainTextureFetch(u32 tfetch_index, u32 signs_temp, bool point_sampling_possible,
                                u32 result_components);
  /**
   * Converts the fetch result in place, after the signs, as ConvertTextureFraction and
   * ConvertTextureInteger.
   */
  void ConvertTextureFixedPoint(u32 tfetch_index, bool point_sampling_possible,
                                u32 result_components);
  /**
   * Loads what unnormalized coordinates are multiplied by to be in texels: 1 for the axes whose
   * clamp modes are in xenos::kUnnormalizedCoordinateClampModes, and the size for the others.
   */
  void LoadUnnormalizedCoordinateScale(u32 tfetch_index, u32 axes, u32 size_temp, u32 scale_temp);
  /** The swizzles between the axes of a cube map and S, T and the major axis of its X, Y and Z. */
  static constexpr u32 kCubeFaceAxisSwizzles[] = {0b000110, 0b011000, 0b100100};
  /**
   * Loads the face of cube map coordinates within the faces.
   *
   * @param face_temp Receives S and T from -1 to 1, 1, and the index of the major axis.
   * @param face_axes_temp Receives the signs of S, T and the major axis along their axes.
   * @param direction_temp Receives the direction in XYZ.
   */
  void LoadCubeFace(u32 coord_temp, u32 face_temp, u32 face_axes_temp, u32 direction_temp);
  /** Replaces gradients of the direction with those of the coordinates within the face. */
  void ProjectCubeGradients(u32 face_temp, u32 face_axes_temp, u32 grad_h_temp, u32 grad_v_temp);
  /**
   * Loads whether the depth filter of a 3D or stacked fetch is linear to X, unless the instruction
   * always point samples, and the LOD choosing it to Y, overwriting the rest.
   *
   * @param grad_v_temp UINT32_MAX without gradients, for the LOD in lod.
   */
  void LoadVolumeFilter(const ParsedTextureFetchInstruction& instr, u32 size_and_is_3d_temp,
                        u32 grad_h_temp, u32 grad_v_temp, const dxbc::Src& lod, u32 volume_temp);
  /** Moves Z to the center of its slice in a 3D texture unless the depth filter is linear. */
  void SnapVolumeSlice(const ParsedTextureFetchInstruction& instr, u32 coord_temp,
                       u32 size_and_is_3d_temp, u32 volume_temp);
  /** Applies the clamp mode of Z but for clamping to the layer in W of volume_temp. */
  void AddressTextureLayer(u32 tfetch_index, u32 volume_temp, u32 size_and_is_3d_temp,
                           u32 coord_temp);
  /**
   * Truncates coordinates to kTextureCoordinateFractions of a host texel and adds the rounding
   * offset.
   */
  void SnapTextureCoordinates(const ParsedTextureFetchInstruction& instr, u32 coord_temp,
                              u32 size_and_is_3d_temp);
  /**
   * Clamps and mirrors the coordinates of the axes with halfway clamp modes and
   * kMirrorClampToBorder, whose samplers clamp to the border, and all of a cube map to its face.
   */
  void ClampTextureCoordinatesToBorder(const ParsedTextureFetchInstruction& instr, u32 coord_temp,
                                       u32 size_and_is_3d_temp);
  /**
   * Computes GetRegisterGradientAnisoTaps of a fetch.
   *
   * @param grad_h_lod_temp The horizontal gradient, and in W the LOD biases, replaced with the LOD.
   * @param grad_v_temp The vertical gradient, replaced with the major axis.
   * @param taps_temp Receives the tap count, its reciprocal and the covered part of the major axis.
   */
  void LoadRegisterGradientAnisoTaps(const ParsedTextureFetchInstruction& instr,
                                     u32 grad_h_lod_temp, u32 grad_v_temp, u32 size_temp,
                                     u32 taps_temp);
  /** Averages the taps of LoadRegisterGradientAnisoTaps. */
  void SampleRegisterGradientAnisoTaps(u32 result_temp, u32 result_components, u32 coord_temp,
                                       const dxbc::Src& srv, const dxbc::Src& sampler,
                                       const dxbc::Src& lod, u32 major_axis_temp, u32 taps_temp);
  /**
   * Computes getBCF into system_temp_result_ from the coordinates, filters, clamp modes and size,
   * like GetTextureBorderColorFrac in gpu/xenos/texture_border_color_frac.h.
   */
  void TextureBorderColorFrac(const ParsedTextureFetchInstruction& instr);

  /**
   * Allocates consecutive internal r# registers.
   *
   * @param zero_mask Mask of components to initialize to zero.
   * @param count Number of registers to allocate.
   * @return Index of the first register.
   */
  u32 PushSystemTemp(u32 zero_mask = 0, u32 count = 1);
  void PopSystemTemp(u32 count = 1);

  /**
   * Exports eM# to memory and modifies the eA and eM# values.
   *
   * @param export_em Mask of eM# registers to export.
   */
  void ExportToMemory(u8 export_em);

  bool IsSampleRate() const {
    REX_ASSERT(IsPixelShader());
    return IsDSVWritingFloat24Depth() && !GetCurrentShader().IsDepthWritten();
  }
  bool IsDepthStencilSystemTempUsed() const {
    if (edram_rov_used_ && IsROVDepthStencilUsed()) {
      return true;
    }
    if (GetCurrentShader().IsDepthWritten()) {
      return true;
    }
    return false;
  }
  bool IsDSVWritingFloat24Depth() const {
    if (edram_rov_used_) {
      return false;
    }
    Modification::DepthStencilMode depth_stencil_mode =
        GetDXBCShaderModification().pixel.depth_stencil_mode;
    return depth_stencil_mode == Modification::DepthStencilMode::kFloat24Truncating ||
           depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding;
  }
  /** With ROV, the guest sample count fixed at translation, 1, 2 or 4, or 0 for run time. */
  u32 GetROVSampleCount() const {
    if (!edram_rov_used_) {
      return 0;
    }
    const std::optional<xenos::MSAASamples> samples =
        GetDXBCShaderModification().GetROVMSAASamples();
    return samples ? u32{1} << static_cast<u32>(*samples) : 0;
  }
  /** With ROV, the format of a render target fixed at translation, nullopt for run time. */
  std::optional<xenos::ColorRenderTargetFormat> GetROVColorFormat(u32 rt_index) const {
    if (!edram_rov_used_) {
      return std::nullopt;
    }
    return GetDXBCShaderModification().GetROVColorFormat(rt_index);
  }
  /** Without ROV, whether o1 is the second input of RT0's blend (dual-source blending). */
  bool IsRT0DualSourceBlendOutput() const {
    return !edram_rov_used_ && IsPixelShader() && !is_depth_only_pixel_shader_ &&
           GetDXBCShaderModification().pixel_rtv.rt0_dual_source_blend &&
           GetCurrentShader().GetWritesColorTargets() == 0b1;
  }
  /** Without ROV, the color outputs of the pixel shader, with o1 for dual-source blending. */
  u32 GetPixelShaderColorOutputs() const {
    return GetCurrentShader().GetWritesColorTargets() |
           (IsRT0DualSourceBlendOutput() ? UINT32_C(0b10) : 0);
  }
  /** Whether the shader is a ROV pixel shader that counts occlusion samples. */
  bool IsROVZpdCounterUsed() const {
    return options_.interlock_zpd_counter && edram_rov_used_ && IsPixelShader();
  }
  /** Reports whether the ROV shader writes colors without blending. */
  bool IsROVNoBlend() const {
    REX_ASSERT(edram_rov_used_);
    return GetDXBCShaderModification().pixel.rov_no_blend != 0;
  }
  /** Reports whether the ROV shader may test or write depth and stencil. */
  bool IsROVDepthStencilUsed() const {
    REX_ASSERT(edram_rov_used_);
    return !GetDXBCShaderModification().pixel.rov_depth_stencil_disabled;
  }
  /** Reports whether it is possible and worthwhile to skip running the shader for 2x2 quads. */
  bool IsROVDepthStencilEarly() const {
    REX_ASSERT(edram_rov_used_);
    return IsROVDepthStencilUsed() && !is_depth_only_pixel_shader_ &&
           !GetCurrentShader().IsDepthWritten() && !GetCurrentShader().GetMemExportEMWritten();
  }
  /**
   * Converts the pre clamped depth to 24 bit in bits 0 to 23 with 24 to 31 zero, using the format
   * from the system constants.
   *
   * Source and destination may be the same, the temporary must differ from both.
   *
   * @param d24_temp Temporary register receiving the 24 bit depth.
   * @param d32_temp Temporary register holding the pre clamped depth.
   * @param temp_temp Scratch temporary register.
   */
  void ROVDepthTo24Bit(u32 d24_temp, u32 d24_temp_component, u32 d32_temp, u32 d32_temp_component,
                       u32 temp_temp, u32 temp_temp_component);
  /**
   * Performs the depth and stencil test, writing late or early when that is safe.
   *
   * Updates system_temp_rov_params_ and system_temp_depth_stencil_. Returns from the shader early
   * when the coverage is empty for all pixels of the 2x2 quad and no kill, alpha test or alpha to
   * coverage is pending.
   */
  void ROVDepthStencilTest();
  /**
   * Unpacks a 32bpp or 64bpp color from packed_temp.packed_temp_components to color_temp using two
   * temporary VGPRs.
   *
   * @param packed_temp Temporary register holding the packed color.
   * @param packed_temp_components Component of packed_temp where the packed color starts.
   * @param color_temp Temporary register receiving the unpacked color.
   * @param temp1 First scratch VGPR.
   * @param temp2 Second scratch VGPR.
   */
  void ROVUnpackColor(u32 rt_index, u32 packed_temp, u32 packed_temp_components, u32 color_temp,
                      u32 temp1, u32 temp1_component, u32 temp2, u32 temp2_component);
  /**
   * Converts float32 components to float16 in their low 16 bits, rounding to nearest even, while
   * f32tof16 truncates on some hosts. Pushes and pops four temporaries.
   *
   * @param dest_temp Temporary register receiving the float16 values, may be src_temp.
   * @param src_temp Temporary register holding the float32 values.
   * @param components Mask of the components to convert.
   * @param max_value Larger magnitudes saturate to it and NaN becomes 0: float16::kIeeeMax, or
   *                  float16::kExtendedMax for the finite values of the Xenos exponent 31. Without
   *                  it, infinity and NaN are the IEEE ones.
   */
  void Float32ToF16(u32 dest_temp, u32 src_temp, u32 components, std::optional<f32> max_value);
  /**
   * Converts Xenos float16 with the extended range in the low 16 bits of components, with zeros
   * above, to float32, as f16tof32 but with exponent 31 read as finite values. Pushes and pops two
   * temporaries.
   *
   * @param dest_temp Temporary register receiving the float32 values, may be src_temp.
   * @param src_temp Temporary register holding the float16 values.
   * @param components Mask of the components to convert.
   */
  void F16ExtendedRangeToFloat32(u32 dest_temp, u32 src_temp, u32 components);
  /**
   * Packs a float32x4 color from color_temp to a 32bpp or 64bpp value in
   * packed_temp.packed_temp_components using two temporary VGPRs.
   *
   * color_temp and packed_temp may be the same when packed_temp_components is 0. A 32bpp format
   * writes the high part to break the register dependency.
   *
   * @param color_temp Temporary register holding the float32x4 color.
   * @param packed_temp Temporary register receiving the packed color.
   * @param packed_temp_components Component of packed_temp where the packed color starts.
   * @param temp1 First scratch VGPR.
   * @param temp2 Second scratch VGPR.
   */
  void ROVPackPreClampedColor(u32 rt_index, u32 color_temp, u32 packed_temp,
                              u32 packed_temp_components, u32 temp1, u32 temp1_component, u32 temp2,
                              u32 temp2_component);
  /**
   * Emits `case` labels for color blend factors, generating the factor from src_temp.rgb and
   * dst_temp.rgb into factor_temp.rgb.
   *
   * factor_temp may be src_temp or dst_temp.
   *
   * @param src_temp Temporary register holding the source color.
   * @param dst_temp Temporary register holding the destination color.
   * @param factor_temp Temporary register receiving the factor.
   */
  void ROVHandleColorBlendFactorCases(u32 src_temp, u32 dst_temp, u32 factor_temp);
  /**
   * Emits `case` labels for alpha blend factors, generating the factor from src_temp.a and
   * dst_temp.a into factor_temp.factor_component.
   *
   * factor_temp may be src_temp or dst_temp.
   *
   * @param src_temp Temporary register holding the source alpha.
   * @param dst_temp Temporary register holding the destination alpha.
   * @param factor_temp Temporary register receiving the factor.
   */
  void ROVHandleAlphaBlendFactorCases(u32 src_temp, u32 dst_temp, u32 factor_temp,
                                      u32 factor_component);

  // The integer blending of gpu/xenos/interlock_fixed_blend.h, named after its functions. The
  // colors are 4 uints of a temporary register, converted in place.

  /** Whether a render target may have a format blended in 10-bit integers. */
  bool IsROVFixed10BlendPossible(u32 rt_index) const;
  /** Emits the code of each fixed10 format under a switch, or of the one known at translation. */
  void ROVFixed10FormatCases(u32 rt_index,
                             const std::function<void(xenos::ColorRenderTargetFormat)>& emit);
  /** For the maximum of each component, 3, 255 or 1023. */
  void FloatToUnorm(u32 temp, const dxbc::Src& max_value);
  void ROVFloatToUnorm(u32 temp, u32 rgb_bits, u32 alpha_bits);
  /**
   * Converts a host render target color to an unorm or float16 value, host_render_target_color.h.
   */
  void ConvertHostRenderTargetColor(u32 color_temp, u32 rt_index);
  /**
   * Replaces the NaN components of the color by the infinity of their sign, which a host
   * multiplication may lose, for clamping to a fixed point format.
   *
   * @param condition Replicated uint to only replace them when nonzero, or null.
   */
  void ReplaceNaNWithInfinity(u32 color_temp, const dxbc::Src* condition);
  /**
   * Replaces a color with its float16 bits times float16_bits::kUnorm16Scale if the draw writes the
   * render target through its 16-bit unorm view, with NaN as 0.
   */
  void ConvertHostRenderTargetFloat16Bits(u32 color_temp, u32 rt_index);
  void ROVWiden8To10(u32 temp, u32 components);
  /** Converts RGB. */
  void ROVLinear10ToGamma8(u32 temp);
  /** Converts RGB. */
  void ROVGamma8ToLinear10(u32 temp);
  /** Packs fields, overwriting them. */
  void ROVPackFixedFields(u32 temp, xenos::ColorRenderTargetFormat format, u32 packed_temp,
                          u32 packed_component);
  /** Packs a float color without blending, overwriting it. */
  void ROVPackUnitColor(u32 color_temp, xenos::ColorRenderTargetFormat format, u32 packed_temp,
                        u32 packed_component);
  void ROVSourceToFixed10(u32 color_temp, xenos::ColorRenderTargetFormat format);
  void ROVUnpackToFixed10(const dxbc::Src& packed, xenos::ColorRenderTargetFormat format, u32 temp);
  /** Packs a blend result, overwriting it. */
  void ROVPackFixed10(u32 temp, xenos::ColorRenderTargetFormat format, u32 packed_temp,
                      u32 packed_component);
  /** Writes a blend factor to RGB or A of factor_temp. */
  void ROVBlendFactorFixed10(const dxbc::Src& factor, bool is_alpha, u32 source_temp, u32 dest_temp,
                             u32 constant_temp, u32 factor_temp);
  /** Blends the source into dest_temp with an edram_rt_blend_factors_ops value. */
  void ROVBlendFixed10(const dxbc::Src& factors_ops, u32 source_temp, u32 constant_temp,
                       u32 dest_temp);

  /**
   * Applies the index offset to vertex or tessellation patch indices, clamps them to the index
   * range and converts them to float.
   *
   * The destination may be the same as the source.
   *
   * @param dest_temp Temporary register receiving the converted indices.
   * @param dest_temp_components Components of dest_temp to write.
   * @param src Source holding the raw indices.
   */
  void RemapAndConvertVertexIndices(u32 dest_temp, u32 dest_temp_components, const dxbc::Src& src);
  void StartVertexShaderLoadVertexIndex();
  void StartVertexOrDomainShader();
  /**
   * Writes the registers a domain shader starts with in continuous mode, where the host gives
   * evenly spaced points. As from the guest tessellator, the coordinates are the place from the
   * nearest corner, with the guest's spacing, and the control point indices or the order of the
   * patch vertices say which corner that is.
   */
  void StartContinuousDomainShader(Shader::HostVertexShaderType host_vertex_shader_type);
  /**
   * The same for a triangle list in discrete mode. The host tessellates a quad, folded here into
   * the even grid of the guest's triangles, as the host has rings of triangles instead.
   */
  void StartDiscreteTriangleDomainShader();
  /** Returns whether StartDiscreteTriangleDomainShader is used, so the host's domain is a quad. */
  bool IsDiscreteTriangleDomainShader() const {
    const auto& modification = GetDXBCShaderModification().vertex;
    return IsDXBCDomainShader() &&
           modification.host_vertex_shader_type ==
               Shader::HostVertexShaderType::kTriangleDomainCPIndexed &&
           modification.tessellation_mode == std::to_underlying(xenos::TessellationMode::kDiscrete);
  }
  /**
   * Loads the ROV sample coverage and EDRAM addressing parameters.
   *
   * 4x MSAA coverage maps the top right sample to 2 and the bottom left to 1, the opposite of
   * Direct3D 12, because Xenos 2x MSAA doubles the storage height and 4x MSAA doubles the width.
   */
  void StartPixelShaderLoadROVParameters();
  /**
   * Sets up the pixel shader inputs, PsParamGen and the memexport conditions.
   *
   * PsParamGen X holds the floored pixel X with the back face flag in its sign bit, and Y the
   * floored pixel Y with the point flag in its sign bit. For points ZW hold the saturated point
   * sprite coordinates, otherwise the sign bit of Z flags lines and W is unused. The position is
   * made absolute so host quads at odd locations keep correct derivatives on the left and top
   * edges.
   */
  void StartPixelShader();

  void CompleteVertexOrDomainShader();
  /**
   * Tests a sample against alpha to mask.
   *
   * For RTV, adds the sample to coverage_temp.coverage_temp_component when it passes, or overwrites
   * the output when initialize is true for the first tested sample. For ROV, masks the sample out
   * of coverage_temp.coverage_temp_component when it fails.
   *
   * threshold_offset and temp.temp_component may be the same.
   *
   * @param initialize Whether this is the first tested sample.
   * @param sample_index Index of the sample to test.
   * @param threshold_base Constant part of the alpha threshold.
   * @param threshold_offset Variable part of the alpha threshold.
   * @param threshold_offset_scale Scale applied to threshold_offset.
   * @param coverage_temp Temporary register holding the coverage.
   * @param temp Scratch temporary register.
   */
  void CompletePixelShaderAlphaToMaskSample(bool initialize, u32 sample_index, f32 threshold_base,
                                            dxbc::Src threshold_offset, f32 threshold_offset_scale,
                                            u32 coverage_temp, u32 coverage_temp_component,
                                            u32 temp, u32 temp_component);
  /**
   * Performs alpha to coverage. For RTV writes oMask, for ROV updates the coverage bits of
   * system_temp_rov_params_.x. Done manually for RTV to keep the guest dithering pattern and
   * because alpha can be exponent biased.
   */
  void CompletePixelShaderAlphaToMask();
  void CompletePixelShaderWriteToRTVs();
  void CompletePixelShaderDSVDepthTo24Bit();
  void CompletePixelShaderWriteToROV();
  /**
   * Adds the samples in bits 0:3 of system_temp_rov_params_.x to the occlusion counter of the
   * draw, as gpu/xenos/zpd_interlock_counter.h lays it out. Emitted after the last EDRAM access.
   */
  void ROVAddZpdSamples();
  void CompletePixelShader();

  void CompleteShaderCode();

  /**
   * Writes the pending instruction disassembly as shader messages when enabled.
   */
  void EmitInstructionDisassembly();

  /**
   * Converts a translator source operand to a DXBC operand, or a zero literal if it is not
   * referenced.
   *
   * May allocate a temporary and emit instructions when the operand cannot be used as is, such as
   * an indexable GPR. In that case temp_pushed_out is set and the caller must PopSystemTemp when
   * done.
   *
   * @param operand Translator source operand to convert.
   * @param needed_components Mask of components the caller reads.
   * @param temp_pushed_out Set when a system temporary was allocated.
   */
  dxbc::Src LoadOperand(const InstructionOperand& operand, u32 needed_components,
                        bool& temp_pushed_out);
  /** Writes a0 or aL plus offset to system_temp_relative_index_.x. */
  void LoadRelativeIndex(InstructionStorageAddressingMode addressing_mode, u32 offset);
  /**
   * LoadRelativeIndex wrapped to 64 registers, with .y set to whether the shader has the register.
   * Without it the index becomes out_of_range_index.
   */
  void BoundRelativeRegisterIndex(InstructionStorageAddressingMode addressing_mode, u32 offset,
                                  u32 out_of_range_index);
  /** Saturates with the console's handling of NaNs and denormals if RoundsTowardZero. */
  void EmitALUSaturate(const dxbc::Dest& dest, const dxbc::Src& src);
  /**
   * Writes src, which must be usable as a vector `mov` source including to x#, to an instruction
   * result target.
   *
   * @param result Instruction result target.
   * @param src Value to write.
   * @param can_store_memexport_address Whether an eA write is stored, see CanStoreMemExportAddress
   * and CanStoreScalarMemExportAddress.
   */
  void StoreResult(const InstructionResult& result, const dxbc::Src& src,
                   bool can_store_memexport_address = false);

  /**
   * Updates the flow control condition at exec start and in jumps, closing previous conditionals if
   * needed, then emits the pending disassembly.
   *
   * Conditionals nest as pc checks for labels, then the exec predicate or bool constant check, then
   * instruction level predicate checks. Execs with the same condition are merged except across
   * labels and after a `setp` in a predicated exec. Instructions with derivatives, such as texture
   * fetches with computed LOD, run the derivative part unpredicated and predicate only the result
   * store.
   *
   * An unchanged condition leaves the instruction level predicate `if` open, which callers such as
   * jumps must check separately.
   *
   * @param type Exec instruction type.
   * @param bool_constant_index Index of the bool constant for conditional execs.
   * @param condition Value the condition must have for the exec to run.
   */
  void UpdateExecConditionalsAndEmitDisassembly(ParsedExecInstruction::Type type,
                                                u32 bool_constant_index, bool condition);
  /** Closes `if`s opened by execs and their instructions, not by labels. */
  void CloseExecConditionals();
  /**
   * Opens or reopens the predicate check for a non control flow instruction, emitting the pending
   * disassembly between closing the previous conditional and opening the new one.
   *
   * @param predicated Whether the instruction is predicated.
   * @param condition Predicate value required for the instruction to run.
   */
  void UpdateInstructionPredicationAndEmitDisassembly(bool predicated, bool condition);
  void CloseInstructionPredication();
  void JumpToLabel(u32 address);

  u32 FindOrAddTextureBinding(u32 fetch_constant, xenos::FetchOpDimension dimension,
                              bool is_signed);
  u32 FindOrAddSamplerBinding(u32 fetch_constant, xenos::TextureFilter mag_filter,
                              xenos::TextureFilter min_filter, xenos::TextureFilter mip_filter,
                              xenos::AnisoFilter aniso_filter);
  u32 GetBindlessResourceCount() const {
    return static_cast<u32>(texture_bindings_.size() + sampler_bindings_.size());
  }
  /**
   * Marks fetch constants used and returns the source for words 0 and 1 (pair 0), 2 and 3 (pair 1)
   * or 4 and 5 (pair 2) of a texture fetch constant.
   */
  dxbc::Src RequestTextureFetchConstantWordPair(u32 fetch_constant_index, u32 pair_index) {
    if (cbuffer_index_fetch_constants_ == kBindingIndexUnallocated) {
      cbuffer_index_fetch_constants_ = cbuffer_count_++;
    }
    u32 total_pair_index = fetch_constant_index * 3 + pair_index;
    return dxbc::Src::CB(cbuffer_index_fetch_constants_,
                         std::to_underlying(CbufferRegister::kFetchConstants),
                         total_pair_index >> 1, (total_pair_index & 1) ? 0b10101110 : 0b00000100);
  }
  dxbc::Src RequestTextureFetchConstantWord(u32 fetch_constant_index, u32 word_index) {
    return RequestTextureFetchConstantWordPair(fetch_constant_index, word_index >> 1)
        .SelectFromSwizzled(word_index & 1);
  }

  void KillPixel(bool condition, const dxbc::Src& condition_src,
                 u8 memexport_em_potentially_written_before);

  void ProcessVectorAluOperation(const ParsedALUInstruction& instr,
                                 u8 memexport_em_potentially_written_before, u32& result_swizzle,
                                 bool& predicate_written);
  /**
   * Rounds a finite result of a host approximation to fewer mantissa bits. The exact precision
   * and midpoint rounding of Xenos are not known.
   *
   * @param dest Receives the rounded result. Infinity, NaN and signed zero are unchanged.
   * @param value The float result.
   * @param mantissa_bits The mantissa bits to keep, 1 to 22.
   */
  void ReduceFloatPrecision(const dxbc::Dest& dest, const dxbc::Src& value, u32 mantissa_bits);

  /** Emits the shared ALU precision code steps into new system temps, see alu_precision_code.h. */
  class ALUCodeEmitter;
  /** Whether the alu_precision settings apply to the result of the current ALU operation. */
  bool UsesALUPrecision() const {
    return IsVertexShader() ? alu_precision_.all_vertex_results || alu_result_rounding_sensitive_
                            : alu_precision_.pixel_shaders;
  }
  /** Whether sums and products of the current ALU operation are the console's. */
  bool RoundsTowardZero() const { return alu_precision_.round_toward_zero && UsesALUPrecision(); }
  /** Writes a guest ALU sum or product to dest, see RoundsTowardZero. */
  void EmitALUAdd(const dxbc::Dest& dest, const dxbc::Src& a, const dxbc::Src& b);
  void EmitALUMultiply(const dxbc::Dest& dest, const dxbc::Src& a, const dxbc::Src& b);
  /** Writes FRC, or TRUNC or FLOOR, of a to dest, see RoundsTowardZero. */
  void EmitALUFraction(const dxbc::Dest& dest, const dxbc::Src& a);
  void EmitALURound(const dxbc::Dest& dest, const dxbc::Src& a, bool is_truncation);
  /**
   * With RoundsTowardZero, copies the components of src to a temp with denormals as zeros for a
   * comparison, and adds it to temp_count. Otherwise returns src.
   */
  dxbc::Src LoadALUComparisonOperand(const dxbc::Src& src, u32 components, u32& temp_count);
  /**
   * Writes RCP, RSQ, SQRT, EXP, LOG, SIN or COS of a float to ps: the console's estimate with
   * alu_exact_scalar_estimates for vertex shader results it applies to, otherwise the host result,
   * rounded to 21 mantissa bits except for SIN and COS.
   */
  void EmitScalarEstimate(alu::ScalarEstimateOp op, const dxbc::Src& value);
  void ProcessScalarAluOperation(const ParsedALUInstruction& instr,
                                 u8 memexport_em_potentially_written_before,
                                 bool& predicate_written);

  void WriteResourceDefinition();
  void WriteInputSignature();
  void WritePatchConstantSignature();
  void WriteOutputSignature();
  void WriteShaderCode();

  std::vector<u32> shader_code_;
  std::vector<u32> shader_object_;

  dxbc::ShaderFeatureInfo shader_feature_info_;
  dxbc::Statistics statistics_;

  /** Must be declared after shader_code_ and statistics_ for initialization order. */
  dxbc::Assembler a_;
  /** Must be declared after shader_object_ and statistics_ for initialization order. */
  dxbc::Assembler ao_;

  string::StringBuffer instruction_disassembly_buffer_;

  const XenosSettings& settings_;
  DXBCOptions options_;
  bool emit_source_map_;
  bool force_emit_source_map_;

  gpu::GraphicsProvider::GPUVendorID vendor_id_;

  bool bindless_resources_used_;

  bool edram_rov_used_;

  bool gamma_render_target_as_unorm8_;

  bool msaa_2x_supported_;

  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;

  bool is_depth_only_pixel_shader_ = false;

  enum class ShaderRDEFTypeIndex : u8 {
    kFloat,
    kFloat2,
    kFloat3,
    kFloat4,
    kUint,
    kUint2,
    kUint4,
    kFloat4Array4,
    kFloat4Array6,
    kFloat4ConstantArray,
    kUint4Array2,
    kUint4Array8,
    kUint4Array48,
    kUint4DescriptorIndexArray,

    kCount,
    kUnknown = kCount
  };

  struct ShaderRDEFType {
    /** Ignored for arrays. */
    const char* name;
    dxbc::RDEFVariableClass variable_class;
    dxbc::RDEFVariableType variable_type;
    u16 row_count;
    u16 column_count;
    u16 element_count;
    ShaderRDEFTypeIndex array_element_type;
  };
  static const ShaderRDEFType kRDEFTypes[std::to_underlying(ShaderRDEFTypeIndex::kCount)];

  static constexpr u32 kBindingIndexUnallocated = UINT32_MAX;

  u32 cbuffer_count_;
  u32 cbuffer_index_system_constants_;
  u32 cbuffer_index_float_constants_;
  u32 cbuffer_index_bool_loop_constants_;
  u32 cbuffer_index_fetch_constants_;
  u32 cbuffer_index_descriptor_indices_;

  struct SystemConstantRDEF {
    const char* name;
    ShaderRDEFTypeIndex type;
    u32 size;
    u32 padding_after = 0;
  };
  static const SystemConstantRDEF
      kSystemConstantRDEF[std::to_underlying(SystemConstants::Index::kCount)];
  /**
   * Mask of system constants (1 << SystemConstants::Index) used, so the rest are marked unused in
   * RDEF.
   */
  u64 system_constants_used_;

  u32 out_reg_vs_interpolators_;
  u32 out_reg_vs_position_;
  /**
   * Clip and cull distances are tightly packed with up to 6 SV_ClipDistance or SV_CullDistance
   * depending on user_clip_plane_cull, then 1 SV_CullDistance when vertex_kill_and is used.
   */
  u32 out_reg_vs_clip_cull_distances_;
  u32 out_reg_vs_point_size_;
  u32 in_reg_ps_interpolators_;
  u32 in_reg_ps_point_coordinates_;
  u32 in_reg_ps_position_;
  /**
   * Nointerpolation inputs. SV_IsFrontFace (X) is for non point PsParamGen, SV_SampleIndex (Y) is
   * for memexport when sample rate shading is needed for depth conversion.
   */
  u32 in_reg_ps_front_face_sample_index_;

  u32 in_domain_location_used_;
  bool in_control_point_index_used_;
  u32 in_position_used_;
  bool in_front_face_used_;

  u32 system_temp_count_current_;
  u32 system_temp_count_max_;

  /** Taken from GetAluPrecision when the translation starts. */
  alu::Precision alu_precision_;
  /** Taken from IsFloat16ExtendedRange when the translation starts. */
  bool float16_extended_range_ = false;
  /** Taken from IsFloat16ExtendedRangeRenderTargets when the translation starts. */
  bool float16_extended_range_render_targets_ = false;
  /** Whether the result of the ALU operation being translated may reach a sensitive use. */
  bool alu_result_rounding_sensitive_;
  /** Whether the immediate constant buffer of the estimate coefficients is declared. */
  bool estimate_coefficients_used_;

  u32 system_temp_position_;
  u32 system_temp_point_size_edge_flag_kill_vertex_;
  /**
   * ROV only, 4 persistent VGPRs when writing color targets and 2 otherwise.
   *
   * - X holds bit masks. Bits 0 to 3 are the per sample coverage at the current point of execution,
   * affected by SV_Coverage, early or late depth and stencil (failing bits are always reset) and
   * alpha to coverage. Bits 4 to 7 are the deferred depth write mask for samples whose early depth
   * and stencil result differs but cannot be written before the shader runs because kills, alpha
   * test or alpha to coverage may discard the sample. Early rejection of the pixel is possible when
   * bits 0 to 7 are all zero. Bits 8 to 11 report whether color buffers were written on the taken
   * path, and unwritten ones are not exported as in Direct3D 9.
   * - Y is the absolute resolution scaled EDRAM offset for depth and stencil in dwords before and
   * during depth testing, and the current color sample address during color writing.
   * - Z is the base relative resolution scaled EDRAM offset for 32bpp color in dwords.
   * - W is the base relative resolution scaled EDRAM offset for 64bpp color in dwords.
   */
  u32 system_temp_rov_params_;
  /**
   * When writing oDepth, X holds the shader depth, which for float24 host render targets is
   * remapped from 0...1 to 0...0.5 and converted to float24 precision, and for ROV is written at
   * the end of the shader.
   *
   * Without oDepth and with ROV and IsROVDepthStencilEarly it holds the new per sample depth and
   * stencil from the early test. Without IsROVDepthStencilEarly, .xy hold the Z gradients taken
   * before any return.
   */
  u32 system_temp_depth_stencil_;
  /**
   * Up to 4 color outputs, readable for alpha test, alpha to coverage, exponent bias, gamma and
   * ROV writing.
   */
  u32 system_temps_color_[4];

  /**
   * Allocated only when the shader writes any eM#. X is whether memexport is enabled for the
   * invocation, Y is the mask of eM# elements written since the last memory write.
   */
  u32 system_temp_memexport_enabled_and_em_written_;
  u32 system_temp_memexport_address_;
  u32 system_temps_memexport_data_[xenos::ucode::kMaxMemExportElementCount];

  u32 system_temp_result_;
  u32 system_temp_ps_pc_p0_a0_;
  /** Loop index stack with the active loop in .x, shifted right to .yzw on push. */
  u32 system_temp_al_;
  /** Loop counter stack with the active loop in .x, holding the remaining iteration count. */
  u32 system_temp_loop_count_;
  /**
   * Return addresses of the calls in progress, the innermost in X, 0 for a free entry. Allocated
   * only if the shader has calls or returns.
   */
  u32 system_temp_return_addresses_ = UINT32_MAX;
  u32 system_temp_grad_h_lod_;
  /**
   * The .w component holds `base + index * stride` in bytes from the last vfetch_full for
   * vfetch_mini.
   */
  u32 system_temp_grad_v_vfetch_address_;
  /** Allocated only with relative addressing: the bounded index in .x and if in range in .y. */
  u32 system_temp_relative_index_;
  /** Holds in X the a0 from before the current instruction if its scalar operation needs it. */
  std::optional<u32> system_temp_previous_a0_;

  /**
   * Bool constant index of the processed exec condition, or kCfExecBoolConstantNone when
   * unchecked.
   */
  u32 cf_exec_bool_constant_;
  static constexpr u32 kCfExecBoolConstantNone = UINT32_MAX;
  bool cf_exec_bool_constant_condition_;
  bool cf_exec_predicated_;
  bool cf_exec_predicate_condition_;
  bool cf_instruction_predicate_if_open_;
  bool cf_instruction_predicate_condition_;
  /**
   * Set by a `setp` in the current exec, after which the instruction level predicate can differ
   * from the exec level one and execs with the same condition cannot be merged.
   */
  bool cf_exec_predicate_written_;

  u32 srv_count_;
  u32 srv_index_shared_memory_;
  u32 srv_index_bindless_textures_2d_;
  u32 srv_index_bindless_textures_3d_;

  /** The first binding is at t[SRVMainRegister::kBindfulTexturesStart] of SRVSpace::kMain. */
  std::vector<TextureBinding> texture_bindings_;
  std::unordered_map<u32, u32> texture_bindings_for_bindful_srv_indices_;

  u32 uav_count_;
  u32 uav_index_shared_memory_;
  u32 uav_index_edram_;
  u32 uav_index_zpd_counter_;

  std::vector<SamplerBinding> sampler_bindings_;
};

}  // namespace rex::gpu
