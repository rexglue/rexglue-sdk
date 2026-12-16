/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Split out of gpu/xenos/d3d12/pipeline_cache.cpp
 */

#include "gpu/xenos/d3d12/builtin_geometry_shader.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <utility>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "thirdparty/dxbc/DXBCChecksum.h"

namespace rex::gpu::d3d12 {

namespace {

/** XY and ZW of a vector in both halves of another. */
constexpr u32 kXYXY = 0b01000100;
constexpr u32 kZWZW = 0b11101110;

/**
 * The vertices of a primitive in temporary registers, to be moved to guest pixel boundaries with
 * the same operations in the same order as SPIRVGuestPixelSnap.
 */
class DXBCGuestPixelSnap {
 public:
  /**
   * @param vertex_count 3, or 4 with the last one completing a rectangle.
   * @param value_count Vectors of interpolators and clip distances of each vertex.
   */
  DXBCGuestPixelSnap(dxbc::Assembler& a, dxbc::Statistics& stat, u32 vertex_count, u32 value_count)
      : a_(a), vertex_count_(vertex_count), value_count_(value_count) {
    stat.temp_register_count =
        std::max(kValues + vertex_count * value_count, stat.temp_register_count);
  }

  static u32 GetPositionRegister(u32 vertex) { return kPositions + vertex; }
  u32 GetValueRegister(u32 vertex, u32 value) const {
    return kValues + vertex * value_count_ + value;
  }

  /** @param value_masks The components of each of the values. */
  void Snap(const std::vector<u32>& value_masks) {
    using dxbc::Dest;
    using dxbc::Src;
    const u32 scale_vector = offsetof(Constants, snap_ndc_to_guest_scale) >> 4;
    const u32 bias_vector = offsetof(Constants, snap_quantization) >> 4;
    static_assert(offsetof(Constants, snap_ndc_to_guest_offset) ==
                  offsetof(Constants, snap_ndc_to_guest_scale) + sizeof(f32) * 2);
    static_assert(offsetof(Constants, snap_quantization) % (sizeof(f32) * 4) == 0);
    static_assert(offsetof(Constants, snap_center_offset) ==
                  offsetof(Constants, snap_quantization) + sizeof(f32));
    const auto constants = [](u32 vector, u32 swizzle) {
      return Src::CB(0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
                     vector, swizzle);
    };
    const Src scale = constants(scale_vector, kXYXY);
    const Src offset = constants(scale_vector, kZWZW);
    const Src quantization = constants(bias_vector, Src::kXXXX);
    const Src center_offset = constants(bias_vector, Src::kYYYY);

    // The first pixel covered from an edge is the first with the center at or past it.
    a_.OpAdd(Dest::R(kResult, 0b0100), center_offset, Src::LF(-0.5f));
    for (u32 i = 0; i < vertex_count_; ++i) {
      a_.OpDiv(Dest::R(kNDC + i, 0b0011), Src::R(kPositions + i, kXYXY),
               Src::R(kPositions + i, Src::kWWWW));
      a_.OpMul(Dest::R(kTemp0, 0b0011), Src::R(kNDC + i, kXYXY), scale);
      a_.OpAdd(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY), offset);
      // Positions are quantized without the half pixel offset.
      a_.OpAdd(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY), -center_offset);
      a_.OpMul(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY), quantization);
      a_.OpRoundNE(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY));
      a_.OpDiv(Dest::R(kGuest + i, 0b0011), Src::R(kTemp0, kXYXY), quantization);
      a_.OpAdd(Dest::R(kTemp0, 0b0011), Src::R(kGuest + i, kXYXY), Src::R(kResult, Src::kZZZZ));
      a_.OpRoundPI(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY));
      a_.OpAdd(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, kXYXY), -offset);
      a_.OpDiv(Dest::R(kGuest + i, 0b1100), Src::R(kTemp0, kXYXY), scale);
      a_.OpAdd(Dest::R(kNDC + i, 0b1100), Src::R(kGuest + i, kZWZW), -Src::R(kNDC + i, kXYXY));
    }

    // Whether two of vertices 0, 1 and 2 have an edge along X and one along Y in temp 1.
    for (u32 i = 0; i < 3; ++i) {
      a_.OpEq(Dest::R(kTemp0, 0b0011), Src::R(kGuest + (i ? i - 1 : 0), kXYXY),
              Src::R(kGuest + (i ? 2 : 1), kXYXY));
      a_.OpNot(Dest::R(kTemp0, 0b1100), Src::R(kTemp0, kXYXY));
      a_.OpAnd(Dest::R(i ? kTemp0 : kTemp1, 0b0011), Src::R(kTemp0, 0b0001), Src::R(kTemp0, kZWZW));
      if (i) {
        a_.OpOr(Dest::R(kTemp1, 0b0011), Src::R(kTemp1, kXYXY), Src::R(kTemp0, kXYXY));
      }
    }
    // Values change linearly in the NDC at an equal W, at the gradient from the edges 01 and 02.
    a_.OpAdd(Dest::R(kEdges, 0b0011), Src::R(kNDC + 1, kXYXY), -Src::R(kNDC, kXYXY));
    a_.OpAdd(Dest::R(kEdges, 0b1100), Src::R(kNDC + 2, kXYXY), -Src::R(kNDC, kXYXY));
    a_.OpMul(Dest::R(kTemp0, 0b0001), Src::R(kEdges, Src::kXXXX), Src::R(kEdges, Src::kWWWW));
    a_.OpMul(Dest::R(kTemp0, 0b0010), Src::R(kEdges, Src::kZZZZ), Src::R(kEdges, Src::kYYYY));
    a_.OpAdd(Dest::R(kResult, 0b0001), Src::R(kTemp0, Src::kXXXX), -Src::R(kTemp0, Src::kYYYY));

    const auto require = [&](u32 temp_component) {
      a_.OpAnd(Dest::R(kResult, 0b0010), Src::R(kResult, Src::kYYYY),
               Src::R(kTemp0).Select(temp_component));
    };
    a_.OpAnd(Dest::R(kResult, 0b0010), Src::R(kTemp1, Src::kXXXX), Src::R(kTemp1, Src::kYYYY));
    a_.OpNE(Dest::R(kTemp0, 0b0001), constants(scale_vector, Src::kXXXX), Src::LF(0.0f));
    require(0);
    a_.OpLT(Dest::R(kTemp0, 0b0001), Src::LF(0.0f), Src::R(kResult, Src::kXXXX).Abs());
    require(0);
    for (u32 i = 1; i < vertex_count_; ++i) {
      a_.OpEq(Dest::R(kTemp0, 0b0001), Src::R(kPositions + i, Src::kWWWW),
              Src::R(kPositions, Src::kWWWW));
      require(0);
    }
    a_.OpLT(Dest::R(kTemp0, 0b0001), Src::LF(0.0f), Src::R(kPositions, Src::kWWWW));
    require(0);
    if (vertex_count_ > 3) {
      // Vertex 3 shares X with one of vertices 1 and 2, and Y with the other.
      a_.OpEq(Dest::R(kTemp0, 0b0011), Src::R(kGuest + 3, kXYXY), Src::R(kGuest + 1, kXYXY));
      a_.OpEq(Dest::R(kTemp0, 0b1100), Src::R(kGuest + 3, kXYXY), Src::R(kGuest + 2, kXYXY));
      a_.OpAnd(Dest::R(kTemp0, 0b0011), Src::R(kTemp0, 0b1000), Src::R(kTemp0, 0b0111));
      a_.OpOr(Dest::R(kTemp0, 0b0001), Src::R(kTemp0, Src::kXXXX), Src::R(kTemp0, Src::kYYYY));
      require(0);
    }

    a_.OpIf(true, Src::R(kResult, Src::kYYYY));
    for (u32 i = 0; i < value_count_; ++i) {
      SnapValue(value_masks[i], [&](u32 vertex) { return GetValueRegister(vertex, i); });
    }
    SnapValue(0b0100, [](u32 vertex) { return GetPositionRegister(vertex); });
    for (u32 i = 0; i < vertex_count_; ++i) {
      a_.OpMul(Dest::R(kPositions + i, 0b0011), Src::R(kGuest + i, kZWZW),
               Src::R(kPositions + i, Src::kWWWW));
    }
    a_.OpEndIf();
  }

 private:
  using Constants = DXBCShaderTranslator::SystemConstants;

  /** Extrapolates a value along the plane of it at vertices 0, 1 and 2. */
  template <typename GetRegister>
  void SnapValue(u32 mask, const GetRegister& get_register) {
    using dxbc::Dest;
    using dxbc::Src;
    const Src determinant = Src::R(kResult, Src::kXXXX);
    a_.OpAdd(Dest::R(kTemp0, mask), Src::R(get_register(1)), -Src::R(get_register(0)));
    a_.OpAdd(Dest::R(kTemp1, mask), Src::R(get_register(2)), -Src::R(get_register(0)));
    // The gradients along the NDC X and Y in temps 2 and 3.
    a_.OpMul(Dest::R(kTemp2, mask), Src::R(kTemp0), Src::R(kEdges, Src::kWWWW));
    a_.OpMul(Dest::R(kTemp3, mask), Src::R(kTemp1), Src::R(kEdges, Src::kYYYY));
    a_.OpAdd(Dest::R(kTemp2, mask), Src::R(kTemp2), -Src::R(kTemp3));
    a_.OpDiv(Dest::R(kTemp2, mask), Src::R(kTemp2), determinant);
    a_.OpMul(Dest::R(kTemp3, mask), Src::R(kTemp1), Src::R(kEdges, Src::kXXXX));
    a_.OpMul(Dest::R(kTemp1, mask), Src::R(kTemp0), Src::R(kEdges, Src::kZZZZ));
    a_.OpAdd(Dest::R(kTemp3, mask), Src::R(kTemp3), -Src::R(kTemp1));
    a_.OpDiv(Dest::R(kTemp3, mask), Src::R(kTemp3), determinant);
    for (u32 i = 0; i < vertex_count_; ++i) {
      const u32 value = get_register(i);
      a_.OpMul(Dest::R(kTemp0, mask), Src::R(kTemp2), Src::R(kNDC + i, Src::kZZZZ));
      a_.OpAdd(Dest::R(value, mask), Src::R(value), Src::R(kTemp0));
      a_.OpMul(Dest::R(kTemp0, mask), Src::R(kTemp3), Src::R(kNDC + i, Src::kWWWW));
      a_.OpAdd(Dest::R(value, mask), Src::R(value), Src::R(kTemp0));
    }
  }

  // r0 is for the caller.
  static constexpr u32 kPositions = 1;
  /** The NDC in XY, its change in ZW. */
  static constexpr u32 kNDC = 5;
  /** The quantized guest position in XY, the snapped NDC in ZW. */
  static constexpr u32 kGuest = 9;
  /** The NDC from vertex 0 to 1 in XY, to 2 in ZW. */
  static constexpr u32 kEdges = 13;
  /** The determinant in X, whether to snap in Y. */
  static constexpr u32 kResult = 14;
  static constexpr u32 kTemp0 = 15;
  static constexpr u32 kTemp1 = 16;
  static constexpr u32 kTemp2 = 17;
  static constexpr u32 kTemp3 = 18;
  static constexpr u32 kValues = 19;

  dxbc::Assembler& a_;
  u32 vertex_count_;
  u32 value_count_;
};

}  // namespace

std::vector<u32> BuildGeometryShader(GeometryShaderKey key) {
  std::vector<u32> shader_out;
  // User clip planes in clip mode, the first clip distances.
  u32 point_clip_distance_count = key.user_clip_plane_cull ? 0 : key.user_clip_plane_count;
  u32 point_user_cull_distance_count =
      key.type == PipelineGeometryShader::kPointList && key.user_clip_plane_cull
          ? key.user_clip_plane_count
          : 0;
  bool point_recalculate_clip_distances = key.type == PipelineGeometryShader::kPointList &&
                                          point_clip_distance_count && key.point_ps_ucp_mode >= 2;
  bool point_recalculate_cull_distances = key.type == PipelineGeometryShader::kPointList &&
                                          point_user_cull_distance_count &&
                                          key.point_ps_ucp_mode >= 3;

  shader_out.resize(sizeof(dxbc::ContainerHeader) / sizeof(u32) + dxbc::kBlobCount);
  u32 blob_offset_position_dwords = sizeof(dxbc::ContainerHeader) / sizeof(u32);
  u32 blob_position_dwords = static_cast<u32>(shader_out.size());

  u32 name_ptr;

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 rdef_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;

  shader_out.resize(rdef_position_dwords + sizeof(dxbc::RDEFHeader) / sizeof(u32));
  dxbc::AppendAlignedString(shader_out, "ReXGlue");
  {
    auto& rdef_header =
        *reinterpret_cast<dxbc::RDEFHeader*>(shader_out.data() + rdef_position_dwords);
    rdef_header.shader_model = dxbc::RDEFShaderModel::kGeometryShader51;
    rdef_header.compile_flags =
        dxbc::kCompileFlagNoPreshader | dxbc::kCompileFlagPreferFlowControl |
        dxbc::kCompileFlagIEEEStrictness | dxbc::kCompileFlagAllResourcesBound;
    rdef_header.generator_name_ptr = sizeof(dxbc::RDEFHeader);
    rdef_header.fourcc = dxbc::RDEFHeader::FourCC::k51;
    rdef_header.InitializeSizes();
  }

  u32 system_cbuffer_size_vector_aligned_bytes = 0;

  if (key.type == PipelineGeometryShader::kPointList ||
      key.type == PipelineGeometryShader::kLineList || key.guest_pixel_snap) {
    name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
    u32 rdef_name_ptr_float2 = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "float2");
    u32 rdef_type_float2_position_dwords = static_cast<u32>(shader_out.size());
    u32 rdef_type_float2_ptr =
        static_cast<u32>((rdef_type_float2_position_dwords - rdef_position_dwords) * sizeof(u32));
    shader_out.resize(rdef_type_float2_position_dwords + sizeof(dxbc::RDEFType) / sizeof(u32));
    {
      auto& rdef_type_float2 =
          *reinterpret_cast<dxbc::RDEFType*>(shader_out.data() + rdef_type_float2_position_dwords);
      rdef_type_float2.variable_class = dxbc::RDEFVariableClass::kVector;
      rdef_type_float2.variable_type = dxbc::RDEFVariableType::kFloat;
      rdef_type_float2.row_count = 1;
      rdef_type_float2.column_count = 2;
      rdef_type_float2.name_ptr = rdef_name_ptr_float2;
    }

    enum PointConstant : u8 {
      kPointConstantConstantDiameter,
      kPointConstantScreenDiameterToNDCRadius,
      kPointConstantCount,
    };
    name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
    u32 rdef_name_ptr_xe_point_constant_diameter = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_point_constant_diameter");
    u32 rdef_name_ptr_xe_point_screen_diameter_to_ndc_radius = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_point_screen_diameter_to_ndc_radius");
    u32 rdef_constants_position_dwords = static_cast<u32>(shader_out.size());
    u32 rdef_constants_ptr =
        static_cast<u32>((rdef_constants_position_dwords - rdef_position_dwords) * sizeof(u32));
    shader_out.resize(rdef_constants_position_dwords +
                      sizeof(dxbc::RDEFVariable) / sizeof(u32) * kPointConstantCount);
    {
      auto rdef_constants =
          reinterpret_cast<dxbc::RDEFVariable*>(shader_out.data() + rdef_constants_position_dwords);
      static_assert(sizeof(DXBCShaderTranslator::SystemConstants ::point_constant_diameter) ==
                        sizeof(f32) * 2,
                    "DXBCShaderTranslator point_constant_diameter system constant size "
                    "differs between the shader translator and geometry shader "
                    "generation");
      REX_STATIC_ASSERT_SIZE(DXBCShaderTranslator::SystemConstants::point_constant_diameter,
                             sizeof(f32) * 2);
      dxbc::RDEFVariable& rdef_constant_point_constant_diameter =
          rdef_constants[kPointConstantConstantDiameter];
      rdef_constant_point_constant_diameter.name_ptr = rdef_name_ptr_xe_point_constant_diameter;
      rdef_constant_point_constant_diameter.start_offset_bytes =
          offsetof(DXBCShaderTranslator::SystemConstants, point_constant_diameter);
      rdef_constant_point_constant_diameter.size_bytes = sizeof(f32) * 2;
      rdef_constant_point_constant_diameter.flags = dxbc::kRdefVariableFlagUsed;
      rdef_constant_point_constant_diameter.type_ptr = rdef_type_float2_ptr;
      rdef_constant_point_constant_diameter.start_texture = UINT32_MAX;
      rdef_constant_point_constant_diameter.start_sampler = UINT32_MAX;
      static_assert(
          sizeof(DXBCShaderTranslator::SystemConstants ::point_screen_diameter_to_ndc_radius) ==
              sizeof(f32) * 2,
          "DXBCShaderTranslator point_screen_diameter_to_ndc_radius system "
          "constant size differs between the shader translator and geometry "
          "shader generation");
      dxbc::RDEFVariable& rdef_constant_point_screen_diameter_to_ndc_radius =
          rdef_constants[kPointConstantScreenDiameterToNDCRadius];
      rdef_constant_point_screen_diameter_to_ndc_radius.name_ptr =
          rdef_name_ptr_xe_point_screen_diameter_to_ndc_radius;
      rdef_constant_point_screen_diameter_to_ndc_radius.start_offset_bytes =
          offsetof(DXBCShaderTranslator::SystemConstants, point_screen_diameter_to_ndc_radius);
      rdef_constant_point_screen_diameter_to_ndc_radius.size_bytes = sizeof(f32) * 2;
      rdef_constant_point_screen_diameter_to_ndc_radius.flags = dxbc::kRdefVariableFlagUsed;
      rdef_constant_point_screen_diameter_to_ndc_radius.type_ptr = rdef_type_float2_ptr;
      rdef_constant_point_screen_diameter_to_ndc_radius.start_texture = UINT32_MAX;
      rdef_constant_point_screen_diameter_to_ndc_radius.start_sampler = UINT32_MAX;
    }

    name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
    u32 rdef_name_ptr_xe_system_cbuffer = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_system_cbuffer");
    u32 rdef_cbuffer_position_dwords = static_cast<u32>(shader_out.size());
    shader_out.resize(rdef_cbuffer_position_dwords + sizeof(dxbc::RDEFCbuffer) / sizeof(u32));
    {
      auto& rdef_cbuffer_system =
          *reinterpret_cast<dxbc::RDEFCbuffer*>(shader_out.data() + rdef_cbuffer_position_dwords);
      rdef_cbuffer_system.name_ptr = rdef_name_ptr_xe_system_cbuffer;
      rdef_cbuffer_system.variable_count = kPointConstantCount;
      rdef_cbuffer_system.variables_ptr = rdef_constants_ptr;
      auto rdef_constants = reinterpret_cast<const dxbc::RDEFVariable*>(
          shader_out.data() + rdef_constants_position_dwords);
      for (u32 i = 0; i < kPointConstantCount; ++i) {
        system_cbuffer_size_vector_aligned_bytes =
            std::max(system_cbuffer_size_vector_aligned_bytes,
                     rdef_constants[i].start_offset_bytes + rdef_constants[i].size_bytes);
      }
      if (point_recalculate_clip_distances || point_recalculate_cull_distances) {
        system_cbuffer_size_vector_aligned_bytes =
            std::max(system_cbuffer_size_vector_aligned_bytes,
                     static_cast<u32>(offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale) +
                                      sizeof(f32) * 3));
        system_cbuffer_size_vector_aligned_bytes =
            std::max(system_cbuffer_size_vector_aligned_bytes,
                     static_cast<u32>(offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset) +
                                      sizeof(f32) * 3));
        system_cbuffer_size_vector_aligned_bytes = std::max(
            system_cbuffer_size_vector_aligned_bytes,
            static_cast<u32>(offsetof(DXBCShaderTranslator::SystemConstants, user_clip_planes) +
                             sizeof(f32) * 4 * 6));
      }
      if (key.guest_pixel_snap) {
        system_cbuffer_size_vector_aligned_bytes = std::max(
            system_cbuffer_size_vector_aligned_bytes,
            static_cast<u32>(offsetof(DXBCShaderTranslator::SystemConstants, snap_center_offset) +
                             sizeof(f32)));
      }
      system_cbuffer_size_vector_aligned_bytes = rex::RoundUpPow2(
          system_cbuffer_size_vector_aligned_bytes, static_cast<u32>(sizeof(u32) * 4));
      rdef_cbuffer_system.size_vector_aligned_bytes = system_cbuffer_size_vector_aligned_bytes;
    }

    u32 rdef_binding_position_dwords = static_cast<u32>(shader_out.size());
    shader_out.resize(rdef_binding_position_dwords + sizeof(dxbc::RDEFInputBind) / sizeof(u32));
    {
      auto& rdef_binding_cbuffer_system =
          *reinterpret_cast<dxbc::RDEFInputBind*>(shader_out.data() + rdef_binding_position_dwords);
      rdef_binding_cbuffer_system.name_ptr = rdef_name_ptr_xe_system_cbuffer;
      rdef_binding_cbuffer_system.type = dxbc::RDEFInputType::kCbuffer;
      rdef_binding_cbuffer_system.bind_point =
          std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants);
      rdef_binding_cbuffer_system.bind_count = 1;
      rdef_binding_cbuffer_system.flags = dxbc::kRDEFInputFlagUserPacked;
    }

    {
      auto& rdef_header =
          *reinterpret_cast<dxbc::RDEFHeader*>(shader_out.data() + rdef_position_dwords);
      rdef_header.cbuffer_count = 1;
      rdef_header.cbuffers_ptr =
          static_cast<u32>((rdef_cbuffer_position_dwords - rdef_position_dwords) * sizeof(u32));
      rdef_header.input_bind_count = 1;
      rdef_header.input_binds_ptr =
          static_cast<u32>((rdef_binding_position_dwords - rdef_position_dwords) * sizeof(u32));
    }
  }

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kResourceDefinition;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  // User clip planes in clip mode, then the raw position Z and guard band distances.
  u32 input_clip_distance_count = point_clip_distance_count + (key.z_clip_distances ? 2 : 0) +
                                  (key.guard_band_clip_distances ? 4 : 0);
  // User clip planes in cull mode, vertex kill, then the discard band distances.
  u32 input_cull_distance_count = (key.user_clip_plane_cull ? key.user_clip_plane_count : 0) +
                                  key.has_vertex_kill_and +
                                  (key.discard_band_cull_distances ? 4 : 0);
  u32 input_clip_and_cull_distance_count = input_clip_distance_count + input_cull_distance_count;

  u32 isgn_parameter_count =
      key.interpolator_count + 1 + ((input_clip_and_cull_distance_count + 3) / 4) +
      static_cast<u32>(input_cull_distance_count && (input_clip_distance_count & 3) != 0) +
      key.has_point_size;

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 isgn_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(isgn_position_dwords + sizeof(dxbc::Signature) / sizeof(u32) +
                    sizeof(dxbc::SignatureParameter) / sizeof(u32) * isgn_parameter_count);

  name_ptr = static_cast<u32>((shader_out.size() - isgn_position_dwords) * sizeof(u32));
  u32 isgn_name_ptr_texcoord = name_ptr;
  if (key.interpolator_count) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "TEXCOORD");
  }
  u32 isgn_name_ptr_sv_position = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "SV_Position");
  u32 isgn_name_ptr_sv_clip_distance = name_ptr;
  if (input_clip_distance_count) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "SV_ClipDistance");
  }
  u32 isgn_name_ptr_sv_cull_distance = name_ptr;
  if (input_cull_distance_count) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "SV_CullDistance");
  }
  u32 isgn_name_ptr_xepsize = name_ptr;
  if (key.has_point_size) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "XEPSIZE");
  }

  u32 input_register_interpolators = UINT32_MAX;
  u32 input_register_position;
  u32 input_register_clip_and_cull_distances = UINT32_MAX;
  u32 input_register_point_size = UINT32_MAX;
  {
    auto& isgn_header =
        *reinterpret_cast<dxbc::Signature*>(shader_out.data() + isgn_position_dwords);
    isgn_header.parameter_count = isgn_parameter_count;
    isgn_header.parameter_info_ptr = sizeof(dxbc::Signature);

    auto isgn_parameters = reinterpret_cast<dxbc::SignatureParameter*>(
        shader_out.data() + isgn_position_dwords + sizeof(dxbc::Signature) / sizeof(u32));
    u32 isgn_parameter_index = 0;
    u32 input_register_index = 0;

    if (key.interpolator_count) {
      input_register_interpolators = input_register_index;
      for (u32 i = 0; i < key.interpolator_count; ++i) {
        REX_ASSERT(isgn_parameter_index < isgn_parameter_count);
        dxbc::SignatureParameter& isgn_interpolator = isgn_parameters[isgn_parameter_index++];
        isgn_interpolator.semantic_name_ptr = isgn_name_ptr_texcoord;
        isgn_interpolator.semantic_index = i;
        isgn_interpolator.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
        isgn_interpolator.register_index = input_register_index++;
        isgn_interpolator.mask = 0b1111;
        isgn_interpolator.always_reads_mask = 0b1111;
      }
    }

    input_register_position = input_register_index;
    REX_ASSERT(isgn_parameter_index < isgn_parameter_count);
    dxbc::SignatureParameter& isgn_sv_position = isgn_parameters[isgn_parameter_index++];
    isgn_sv_position.semantic_name_ptr = isgn_name_ptr_sv_position;
    isgn_sv_position.system_value = dxbc::SystemValueName::kPosition;
    isgn_sv_position.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
    isgn_sv_position.register_index = input_register_index++;
    isgn_sv_position.mask = 0b1111;
    isgn_sv_position.always_reads_mask = 0b1111;

    if (input_clip_and_cull_distance_count) {
      input_register_clip_and_cull_distances = input_register_index;
      u32 isgn_cull_distance_semantic_index = 0;
      for (u32 i = 0; i < input_clip_and_cull_distance_count; i += 4) {
        if (i < input_clip_distance_count) {
          dxbc::SignatureParameter& isgn_sv_clip_distance = isgn_parameters[isgn_parameter_index++];
          isgn_sv_clip_distance.semantic_name_ptr = isgn_name_ptr_sv_clip_distance;
          isgn_sv_clip_distance.semantic_index = i / 4;
          isgn_sv_clip_distance.system_value = dxbc::SystemValueName::kClipDistance;
          isgn_sv_clip_distance.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
          isgn_sv_clip_distance.register_index = input_register_index;
          u8 isgn_sv_clip_distance_mask =
              (UINT8_C(1) << std::min(input_clip_distance_count - i, UINT32_C(4))) - 1;
          isgn_sv_clip_distance.mask = isgn_sv_clip_distance_mask;
          isgn_sv_clip_distance.always_reads_mask = isgn_sv_clip_distance_mask;
        }
        if (input_cull_distance_count && i + 4 > input_clip_distance_count) {
          dxbc::SignatureParameter& isgn_sv_cull_distance = isgn_parameters[isgn_parameter_index++];
          isgn_sv_cull_distance.semantic_name_ptr = isgn_name_ptr_sv_cull_distance;
          isgn_sv_cull_distance.semantic_index = isgn_cull_distance_semantic_index++;
          isgn_sv_cull_distance.system_value = dxbc::SystemValueName::kCullDistance;
          isgn_sv_cull_distance.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
          isgn_sv_cull_distance.register_index = input_register_index;
          u8 isgn_sv_cull_distance_mask =
              (UINT8_C(1) << std::min(input_clip_and_cull_distance_count - i, UINT32_C(4))) - 1;
          if (i < input_clip_distance_count) {
            isgn_sv_cull_distance_mask &= ~((UINT8_C(1) << (input_clip_distance_count - i)) - 1);
          }
          isgn_sv_cull_distance.mask = isgn_sv_cull_distance_mask;
          isgn_sv_cull_distance.always_reads_mask = isgn_sv_cull_distance_mask;
        }
        ++input_register_index;
      }
    }

    if (key.has_point_size) {
      input_register_point_size = input_register_index;
      REX_ASSERT(isgn_parameter_index < isgn_parameter_count);
      dxbc::SignatureParameter& isgn_point_size = isgn_parameters[isgn_parameter_index++];
      isgn_point_size.semantic_name_ptr = isgn_name_ptr_xepsize;
      isgn_point_size.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
      isgn_point_size.register_index = input_register_index++;
      isgn_point_size.mask = 0b0001;
      isgn_point_size.always_reads_mask =
          key.type == PipelineGeometryShader::kPointList ? 0b0001 : 0;
    }

    REX_ASSERT(isgn_parameter_index == isgn_parameter_count);
  }

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kInputSignature;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  u32 osgn_parameter_count = key.interpolator_count + key.has_point_coordinates + 1 +
                             ((input_clip_distance_count + 3) / 4);

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 osgn_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(osgn_position_dwords + sizeof(dxbc::Signature) / sizeof(u32) +
                    sizeof(dxbc::SignatureParameterForGS) / sizeof(u32) * osgn_parameter_count);

  name_ptr = static_cast<u32>((shader_out.size() - osgn_position_dwords) * sizeof(u32));
  u32 osgn_name_ptr_texcoord = name_ptr;
  if (key.interpolator_count) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "TEXCOORD");
  }
  u32 osgn_name_ptr_xespritetexcoord = name_ptr;
  if (key.has_point_coordinates) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "XESPRITETEXCOORD");
  }
  u32 osgn_name_ptr_sv_position = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "SV_Position");
  u32 osgn_name_ptr_sv_clip_distance = name_ptr;
  if (input_clip_distance_count) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "SV_ClipDistance");
  }

  u32 output_register_interpolators = UINT32_MAX;
  u32 output_register_point_coordinates = UINT32_MAX;
  u32 output_register_position;
  u32 output_register_clip_distances = UINT32_MAX;
  {
    auto& osgn_header =
        *reinterpret_cast<dxbc::Signature*>(shader_out.data() + osgn_position_dwords);
    osgn_header.parameter_count = osgn_parameter_count;
    osgn_header.parameter_info_ptr = sizeof(dxbc::Signature);

    auto osgn_parameters = reinterpret_cast<dxbc::SignatureParameterForGS*>(
        shader_out.data() + osgn_position_dwords + sizeof(dxbc::Signature) / sizeof(u32));
    u32 osgn_parameter_index = 0;
    u32 output_register_index = 0;

    if (key.interpolator_count) {
      output_register_interpolators = output_register_index;
      for (u32 i = 0; i < key.interpolator_count; ++i) {
        REX_ASSERT(osgn_parameter_index < osgn_parameter_count);
        dxbc::SignatureParameterForGS& osgn_interpolator = osgn_parameters[osgn_parameter_index++];
        osgn_interpolator.semantic_name_ptr = osgn_name_ptr_texcoord;
        osgn_interpolator.semantic_index = i;
        osgn_interpolator.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
        osgn_interpolator.register_index = output_register_index++;
        osgn_interpolator.mask = 0b1111;
      }
    }

    if (key.has_point_coordinates) {
      output_register_point_coordinates = output_register_index;
      REX_ASSERT(osgn_parameter_index < osgn_parameter_count);
      dxbc::SignatureParameterForGS& osgn_point_coordinates =
          osgn_parameters[osgn_parameter_index++];
      osgn_point_coordinates.semantic_name_ptr = osgn_name_ptr_xespritetexcoord;
      osgn_point_coordinates.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
      osgn_point_coordinates.register_index = output_register_index++;
      osgn_point_coordinates.mask = 0b0011;
      osgn_point_coordinates.never_writes_mask = 0b1100;
    }

    output_register_position = output_register_index;
    REX_ASSERT(osgn_parameter_index < osgn_parameter_count);
    dxbc::SignatureParameterForGS& osgn_sv_position = osgn_parameters[osgn_parameter_index++];
    osgn_sv_position.semantic_name_ptr = osgn_name_ptr_sv_position;
    osgn_sv_position.system_value = dxbc::SystemValueName::kPosition;
    osgn_sv_position.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
    osgn_sv_position.register_index = output_register_index++;
    osgn_sv_position.mask = 0b1111;

    if (input_clip_distance_count) {
      output_register_clip_distances = output_register_index;
      for (u32 i = 0; i < input_clip_distance_count; i += 4) {
        dxbc::SignatureParameterForGS& osgn_sv_clip_distance =
            osgn_parameters[osgn_parameter_index++];
        osgn_sv_clip_distance.semantic_name_ptr = osgn_name_ptr_sv_clip_distance;
        osgn_sv_clip_distance.semantic_index = i / 4;
        osgn_sv_clip_distance.system_value = dxbc::SystemValueName::kClipDistance;
        osgn_sv_clip_distance.component_type = dxbc::SignatureRegisterComponentType::kFloat32;
        osgn_sv_clip_distance.register_index = output_register_index++;
        u8 osgn_sv_clip_distance_mask =
            (UINT8_C(1) << std::min(input_clip_distance_count - i, UINT32_C(4))) - 1;
        osgn_sv_clip_distance.mask = osgn_sv_clip_distance_mask;
        osgn_sv_clip_distance.never_writes_mask = osgn_sv_clip_distance_mask ^ 0b1111;
      }
    }

    REX_ASSERT(osgn_parameter_index == osgn_parameter_count);
  }

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kOutputSignatureForGS;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 shex_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(shex_position_dwords);

  shader_out.push_back(dxbc::VersionToken(dxbc::ProgramType::kGeometryShader, 5, 1));
  shader_out.push_back(0);

  dxbc::Statistics stat{};
  dxbc::Assembler a(shader_out, stat);

  a.OpDclGlobalFlags(dxbc::kGlobalFlagAllResourcesBound);

  if (system_cbuffer_size_vector_aligned_bytes) {
    a.OpDclConstantBuffer(
        dxbc::Src::CB(dxbc::Src::kDcl, 0,
                      std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
                      std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants)),
        system_cbuffer_size_vector_aligned_bytes / (sizeof(u32) * 4));
  }

  dxbc::Primitive input_primitive = dxbc::Primitive::kUndefined;
  u32 input_primitive_vertex_count = 0;
  dxbc::PrimitiveTopology output_primitive_topology = dxbc::PrimitiveTopology::kUndefined;
  u32 max_output_vertex_count = 0;
  switch (key.type) {
    case PipelineGeometryShader::kPointList:
      input_primitive = dxbc::Primitive::kPoint;
      input_primitive_vertex_count = 1;
      output_primitive_topology = dxbc::PrimitiveTopology::kTriangleStrip;
      max_output_vertex_count = 4;
      break;
    case PipelineGeometryShader::kRectangleList:
      input_primitive = dxbc::Primitive::kTriangle;
      input_primitive_vertex_count = 3;
      output_primitive_topology = dxbc::PrimitiveTopology::kTriangleStrip;
      max_output_vertex_count = 4;
      break;
    case PipelineGeometryShader::kQuadList:
      input_primitive = dxbc::Primitive::kLineWithAdjacency;
      input_primitive_vertex_count = 4;
      output_primitive_topology = dxbc::PrimitiveTopology::kTriangleStrip;
      max_output_vertex_count = 4;
      break;
    case PipelineGeometryShader::kSnappedTriangles:
      input_primitive = dxbc::Primitive::kTriangle;
      input_primitive_vertex_count = 3;
      output_primitive_topology = dxbc::PrimitiveTopology::kTriangleStrip;
      max_output_vertex_count = 3;
      break;
    case PipelineGeometryShader::kLineList:
      input_primitive = dxbc::Primitive::kLine;
      input_primitive_vertex_count = 2;
      output_primitive_topology = dxbc::PrimitiveTopology::kTriangleStrip;
      max_output_vertex_count = 4;
      break;
    default:
      REX_UNHANDLED_CASE(key.type);
  }

  REX_ASSERT(!(key.interpolator_count && input_register_interpolators == UINT32_MAX));
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    a.OpDclInput(dxbc::Dest::V2D(input_primitive_vertex_count, input_register_interpolators + i));
  }
  a.OpDclInputSIV(dxbc::Dest::V2D(input_primitive_vertex_count, input_register_position),
                  dxbc::SystemValueName::kPosition);
  REX_ASSERT(!(input_clip_and_cull_distance_count &&
               input_register_clip_and_cull_distances == UINT32_MAX));
  for (u32 i = 0; i < input_clip_and_cull_distance_count; i += 4) {
    if (i < input_clip_distance_count) {
      a.OpDclInput(dxbc::Dest::V2D(
          input_primitive_vertex_count, input_register_clip_and_cull_distances + (i >> 2),
          (UINT32_C(1) << std::min(input_clip_distance_count - i, UINT32_C(4))) - 1));
    }
    if (input_cull_distance_count && i + 4 > input_clip_distance_count) {
      u32 cull_distance_mask =
          (UINT32_C(1) << std::min(input_clip_and_cull_distance_count - i, UINT32_C(4))) - 1;
      if (i < input_clip_distance_count) {
        cull_distance_mask &= ~((UINT32_C(1) << (input_clip_distance_count - i)) - 1);
      }
      a.OpDclInput(dxbc::Dest::V2D(input_primitive_vertex_count,
                                   input_register_clip_and_cull_distances + (i >> 2),
                                   cull_distance_mask));
    }
  }
  if (key.has_point_size && key.type == PipelineGeometryShader::kPointList) {
    REX_ASSERT(input_register_point_size != UINT32_MAX);
    a.OpDclInput(dxbc::Dest::V2D(input_primitive_vertex_count, input_register_point_size, 0b0001));
  }

  // At least 1 temporary register is needed to discard primitives with a NaN position.
  size_t dcl_temps_count_position_dwords = a.OpDclTemps(1);

  a.OpDclInputPrimitive(input_primitive);
  dxbc::Dest stream(dxbc::Dest::M(0));
  a.OpDclStream(stream);
  a.OpDclOutputTopology(output_primitive_topology);

  REX_ASSERT(!(key.interpolator_count && output_register_interpolators == UINT32_MAX));
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    a.OpDclOutput(dxbc::Dest::O(output_register_interpolators + i));
  }
  if (key.has_point_coordinates) {
    REX_ASSERT(output_register_point_coordinates != UINT32_MAX);
    a.OpDclOutput(dxbc::Dest::O(output_register_point_coordinates, 0b0011));
  }
  a.OpDclOutputSIV(dxbc::Dest::O(output_register_position), dxbc::SystemValueName::kPosition);
  REX_ASSERT(!(input_clip_distance_count && output_register_clip_distances == UINT32_MAX));
  for (u32 i = 0; i < input_clip_distance_count; i += 4) {
    a.OpDclOutputSIV(
        dxbc::Dest::O(output_register_clip_distances + (i >> 2),
                      (UINT32_C(1) << std::min(input_clip_distance_count - i, UINT32_C(4))) - 1),
        dxbc::SystemValueName::kClipDistance);
  }

  a.OpDclMaxOutputVertexCount(max_output_vertex_count);

  // Discard the primitive if any vertex position is NaN, which emulates vertex kill with OR.
  for (u32 i = 0; i < input_primitive_vertex_count; ++i) {
    a.OpNE(dxbc::Dest::R(0), dxbc::Src::V2D(i, input_register_position),
           dxbc::Src::V2D(i, input_register_position));
    a.OpOr(dxbc::Dest::R(0, 0b0011), dxbc::Src::R(0, 0b0100), dxbc::Src::R(0, 0b1110));
    a.OpOr(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kXXXX),
           dxbc::Src::R(0, dxbc::Src::kYYYY));
    a.OpRetC(true, dxbc::Src::R(0, dxbc::Src::kXXXX));
  }

  // Cull if a cull distance is < 0 for all vertices, ps_ucp_mode 3 points cull per vertex later.
  if (input_cull_distance_count) {
    u32 cull_distance_start = point_recalculate_cull_distances ? point_user_cull_distance_count : 0;
    for (u32 i = cull_distance_start; i < input_cull_distance_count; ++i) {
      u32 cull_distance_register =
          input_register_clip_and_cull_distances + ((input_clip_distance_count + i) >> 2);
      u32 cull_distance_component = (input_clip_distance_count + i) & 3;
      a.OpLT(dxbc::Dest::R(0, 0b0001),
             dxbc::Src::V2D(0, cull_distance_register).Select(cull_distance_component),
             dxbc::Src::LF(0.0f));
      for (u32 j = 1; j < input_primitive_vertex_count; ++j) {
        a.OpLT(dxbc::Dest::R(0, 0b0010),
               dxbc::Src::V2D(j, cull_distance_register).Select(cull_distance_component),
               dxbc::Src::LF(0.0f));
        a.OpAnd(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kXXXX),
                dxbc::Src::R(0, dxbc::Src::kYYYY));
      }
      a.OpRetC(true, dxbc::Src::R(0, dxbc::Src::kXXXX));
    }
  }

  const u32 flat_vertex = key.provoking_vertex_last ? input_primitive_vertex_count - 1 : 0;
  // The input vertex an output vertex takes an interpolator from.
  const auto get_interpolator_vertex = [&](const dxbc::Index& vertex, u32 interpolator) {
    return ((key.interpolators_flat >> interpolator) & 1) ? dxbc::Index(flat_vertex) : vertex;
  };

  const u32 clip_distance_vector_count = (input_clip_distance_count + 3) / 4;
  std::vector<u32> snapped_value_masks(key.interpolator_count, 0b1111);
  for (u32 i = 0; i < input_clip_distance_count; i += 4) {
    snapped_value_masks.push_back(
        (UINT32_C(1) << std::min(input_clip_distance_count - i, UINT32_C(4))) - 1);
  }
  // The register of each value of a vertex, interpolators and then clip distances.
  const auto get_value_input_register = [&](u32 value) {
    return value < key.interpolator_count
               ? input_register_interpolators + value
               : input_register_clip_and_cull_distances + (value - key.interpolator_count);
  };
  const auto load_snapped_vertex = [&](const DXBCGuestPixelSnap& snap, u32 vertex,
                                       const dxbc::Index& input_vertex) {
    a.OpMov(dxbc::Dest::R(DXBCGuestPixelSnap::GetPositionRegister(vertex)),
            dxbc::Src::V2D(input_vertex, input_register_position));
    for (u32 i = 0; i < snapped_value_masks.size(); ++i) {
      a.OpMov(dxbc::Dest::R(snap.GetValueRegister(vertex, i), snapped_value_masks[i]),
              dxbc::Src::V2D(input_vertex, get_value_input_register(i)));
    }
  };
  // Snaps and emits the strip of the vertices loaded.
  const auto emit_snapped_strip = [&](DXBCGuestPixelSnap& snap, u32 vertex_count) {
    snap.Snap(snapped_value_masks);
    for (u32 i = 0; i < vertex_count; ++i) {
      for (u32 j = 0; j < key.interpolator_count; ++j) {
        a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                ((key.interpolators_flat >> j) & 1)
                    ? dxbc::Src::V2D(flat_vertex, input_register_interpolators + j)
                    : dxbc::Src::R(snap.GetValueRegister(i, j)));
      }
      if (key.has_point_coordinates) {
        a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011), dxbc::Src::LF(0.0f));
      }
      a.OpMov(dxbc::Dest::O(output_register_position),
              dxbc::Src::R(DXBCGuestPixelSnap::GetPositionRegister(i)));
      for (u32 j = 0; j < clip_distance_vector_count; ++j) {
        a.OpMov(dxbc::Dest::O(output_register_clip_distances + j,
                              snapped_value_masks[key.interpolator_count + j]),
                dxbc::Src::R(snap.GetValueRegister(i, key.interpolator_count + j)));
      }
      a.OpEmitStream(stream);
    }
    a.OpCutStream(stream);
  };

  switch (key.type) {
    case PipelineGeometryShader::kPointList: {
      dxbc::Src point_size_src(dxbc::Src::CB(
          0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
          offsetof(DXBCShaderTranslator::SystemConstants, point_constant_diameter) >> 4,
          ((offsetof(DXBCShaderTranslator::SystemConstants, point_constant_diameter[0]) >> 2) & 3) |
              (((offsetof(DXBCShaderTranslator::SystemConstants, point_constant_diameter[1]) >> 2) &
                3)
               << 2)));
      if (key.has_point_size) {
        // point_size defaults to -1.0, so a non negative value overrides the constant size.
        a.OpGE(dxbc::Dest::R(0, 0b0001),
               dxbc::Src::V2D(0, input_register_point_size, dxbc::Src::kXXXX), dxbc::Src::LF(0.0f));
        a.OpMovC(dxbc::Dest::R(0, 0b0011), dxbc::Src::R(0, dxbc::Src::kXXXX),
                 dxbc::Src::V2D(0, input_register_point_size, dxbc::Src::kXXXX), point_size_src);
        point_size_src = dxbc::Src::R(0, 0b0100);
      }
      // Zero size points are discarded early, as memexport may use point lists as compute.
      for (u32 i = 0; i < 2; ++i) {
        a.OpLT(dxbc::Dest::R(0, 0b0100), dxbc::Src::LF(0.0f), point_size_src.SelectFromSwizzled(i));
        a.OpRetC(false, dxbc::Src::R(0, dxbc::Src::kZZZZ));
      }
      // Convert the screen diameter to an NDC radius, then to clip space by multiplying by W.
      a.OpMul(dxbc::Dest::R(0, 0b0011), point_size_src,
              dxbc::Src::CB(
                  0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
                  offsetof(DXBCShaderTranslator::SystemConstants,
                           point_screen_diameter_to_ndc_radius) >>
                      4,
                  ((offsetof(DXBCShaderTranslator::SystemConstants,
                             point_screen_diameter_to_ndc_radius[0]) >>
                    2) &
                   3) |
                      (((offsetof(DXBCShaderTranslator::SystemConstants,
                                  point_screen_diameter_to_ndc_radius[1]) >>
                         2) &
                        3)
                       << 2)));
      point_size_src = dxbc::Src::R(0, 0b0100);
      a.OpMul(dxbc::Dest::R(0, 0b0011), point_size_src,
              dxbc::Src::V2D(0, input_register_position, dxbc::Src::kWWWW));
      dxbc::Src point_radius_x_src(point_size_src.SelectFromSwizzled(0));
      dxbc::Src point_radius_y_src(point_size_src.SelectFromSwizzled(1));

      if (point_recalculate_cull_distances) {
        stat.temp_register_count = std::max(UINT32_C(4), stat.temp_register_count);
        dxbc::Src ndc_scale_xy(dxbc::Src::CB(
            0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
            offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale) >> 4,
            ((offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale[0]) >> 2) & 3) |
                (((offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale[1]) >> 2) & 3) << 2)));
        dxbc::Src ndc_scale_z(dxbc::Src::CB(
            0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
            offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale) >> 4, dxbc::Src::kZZZZ));
        dxbc::Src ndc_offset_xy(dxbc::Src::CB(
            0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
            offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset) >> 4,
            ((offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset[0]) >> 2) & 3) |
                (((offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset[1]) >> 2) & 3)
                 << 2)));
        dxbc::Src ndc_offset_z(dxbc::Src::CB(
            0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
            offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset) >> 4, dxbc::Src::kZZZZ));
        for (u32 j = 0; j < point_user_cull_distance_count; ++j) {
          for (u32 i = 0; i < 4; ++i) {
            a.OpAdd(dxbc::Dest::R(2, 0b0001),
                    dxbc::Src::V2D(0, input_register_position, dxbc::Src::kXXXX),
                    (i & 1) ? point_radius_x_src : -point_radius_x_src);
            a.OpAdd(dxbc::Dest::R(2, 0b0010),
                    dxbc::Src::V2D(0, input_register_position, dxbc::Src::kYYYY),
                    (i >> 1) ? -point_radius_y_src : point_radius_y_src);
            a.OpMov(dxbc::Dest::R(2, 0b0100),
                    dxbc::Src::V2D(0, input_register_position, dxbc::Src::kZZZZ));
            a.OpMov(dxbc::Dest::R(2, 0b1000),
                    dxbc::Src::V2D(0, input_register_position, dxbc::Src::kWWWW));
            a.OpMAd(dxbc::Dest::R(2, 0b0011), -ndc_offset_xy, dxbc::Src::R(2, dxbc::Src::kWWWW),
                    dxbc::Src::R(2, 0b0011));
            a.OpDiv(dxbc::Dest::R(2, 0b0011), dxbc::Src::R(2, 0b0011), ndc_scale_xy);
            a.OpMAd(dxbc::Dest::R(2, 0b0100), -ndc_offset_z, dxbc::Src::R(2, dxbc::Src::kWWWW),
                    dxbc::Src::R(2, dxbc::Src::kZZZZ));
            a.OpDiv(dxbc::Dest::R(2, 0b0100), dxbc::Src::R(2, dxbc::Src::kZZZZ), ndc_scale_z);
            a.OpDP4(
                dxbc::Dest::R(2, 0b0001), dxbc::Src::R(2),
                dxbc::Src::CB(
                    0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
                    (offsetof(DXBCShaderTranslator::SystemConstants, user_clip_planes) +
                     sizeof(f32) * 4 * j) >>
                        4,
                    dxbc::Src::kXYZW));
            a.OpLT(dxbc::Dest::R(2, 0b0001), dxbc::Src::R(2, dxbc::Src::kXXXX),
                   dxbc::Src::LF(0.0f));
            if (i == 0) {
              a.OpMov(dxbc::Dest::R(3, 0b0001), dxbc::Src::R(2, dxbc::Src::kXXXX));
            } else {
              a.OpAnd(dxbc::Dest::R(3, 0b0001), dxbc::Src::R(3, dxbc::Src::kXXXX),
                      dxbc::Src::R(2, dxbc::Src::kXXXX));
            }
          }
          a.OpRetC(true, dxbc::Src::R(3, dxbc::Src::kXXXX));
        }
      }

      for (u32 i = 0; i < 4; ++i) {
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                  dxbc::Src::V2D(0, input_register_interpolators + j));
        }
        // Order is TL, TR, BL, BR, bottom is -Y in NDC and +V in point coordinates.
        if (key.has_point_coordinates) {
          a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011),
                  dxbc::Src::LF(static_cast<f32>(i & 1), static_cast<f32>(i >> 1), 0.0f, 0.0f));
        }
        // o# only takes mov, so r0.zw is temporary as r0.xy holds the point size.
        a.OpAdd(dxbc::Dest::R(0, 0b0100),
                dxbc::Src::V2D(0, input_register_position, dxbc::Src::kXXXX),
                (i & 1) ? point_radius_x_src : -point_radius_x_src);
        a.OpAdd(dxbc::Dest::R(0, 0b1000),
                dxbc::Src::V2D(0, input_register_position, dxbc::Src::kYYYY),
                (i >> 1) ? -point_radius_y_src : point_radius_y_src);
        a.OpMov(dxbc::Dest::O(output_register_position, 0b0011), dxbc::Src::R(0, 0b1110));
        a.OpMov(dxbc::Dest::O(output_register_position, 0b1100),
                dxbc::Src::V2D(0, input_register_position));
        if (point_recalculate_clip_distances) {
          // Convert host clip space back to guest clip space before applying user clip planes.
          dxbc::Src ndc_scale_xy(dxbc::Src::CB(
              0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
              offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale) >> 4,
              ((offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale[0]) >> 2) & 3) |
                  (((offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale[1]) >> 2) & 3)
                   << 2)));
          dxbc::Src ndc_scale_z(dxbc::Src::CB(
              0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
              offsetof(DXBCShaderTranslator::SystemConstants, ndc_scale) >> 4, dxbc::Src::kZZZZ));
          dxbc::Src ndc_offset_xy(dxbc::Src::CB(
              0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
              offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset) >> 4,
              ((offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset[0]) >> 2) & 3) |
                  (((offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset[1]) >> 2) & 3)
                   << 2)));
          dxbc::Src ndc_offset_z(dxbc::Src::CB(
              0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
              offsetof(DXBCShaderTranslator::SystemConstants, ndc_offset) >> 4, dxbc::Src::kZZZZ));
          a.OpMov(dxbc::Dest::R(1, 0b0011), dxbc::Src::R(0, 0b1110));
          a.OpMov(dxbc::Dest::R(1, 0b0100),
                  dxbc::Src::V2D(0, input_register_position, dxbc::Src::kZZZZ));
          a.OpMov(dxbc::Dest::R(1, 0b1000),
                  dxbc::Src::V2D(0, input_register_position, dxbc::Src::kWWWW));
          a.OpMAd(dxbc::Dest::R(1, 0b0011), -ndc_offset_xy, dxbc::Src::R(1, dxbc::Src::kWWWW),
                  dxbc::Src::R(1, 0b0100));
          a.OpDiv(dxbc::Dest::R(1, 0b0011), dxbc::Src::R(1, 0b0100), ndc_scale_xy);
          a.OpMAd(dxbc::Dest::R(1, 0b0100), -ndc_offset_z, dxbc::Src::R(1, dxbc::Src::kWWWW),
                  dxbc::Src::R(1, dxbc::Src::kZZZZ));
          a.OpDiv(dxbc::Dest::R(1, 0b0100), dxbc::Src::R(1, dxbc::Src::kZZZZ), ndc_scale_z);
          // The raw position distances of the point center follow the user clip plane ones.
          for (u32 j = point_clip_distance_count; j < input_clip_distance_count; ++j) {
            a.OpMov(
                dxbc::Dest::O(output_register_clip_distances + (j >> 2), UINT32_C(1) << (j & 3)),
                dxbc::Src::V2D(0, input_register_clip_and_cull_distances + (j >> 2)).Select(j & 3));
          }
          for (u32 j = 0; j < point_clip_distance_count; ++j) {
            a.OpDP4(
                dxbc::Dest::O(output_register_clip_distances + (j >> 2), UINT32_C(1) << (j & 3)),
                dxbc::Src::R(1),
                dxbc::Src::CB(
                    0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
                    (offsetof(DXBCShaderTranslator::SystemConstants, user_clip_planes) +
                     sizeof(f32) * 4 * j) >>
                        4,
                    dxbc::Src::kXYZW));
          }
        } else {
          for (u32 j = 0; j < input_clip_distance_count; j += 4) {
            a.OpMov(dxbc::Dest::O(
                        output_register_clip_distances + (j >> 2),
                        (UINT32_C(1) << std::min(input_clip_distance_count - j, UINT32_C(4))) - 1),
                    dxbc::Src::V2D(0, input_register_clip_and_cull_distances + (j >> 2)));
          }
        }
        a.OpEmitStream(stream);
      }
      a.OpCutStream(stream);
    } break;

    case PipelineGeometryShader::kRectangleList: {
      a.OpAdd(dxbc::Dest::R(0, 0b0011), dxbc::Src::V2D(2, input_register_position, 0b0100),
              -dxbc::Src::V2D(1, input_register_position, 0b0100));
      a.OpDP2(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, 0b0100), dxbc::Src::R(0, 0b0100));
      a.OpAdd(dxbc::Dest::R(0, 0b0110), dxbc::Src::V2D(0, input_register_position, 0b0100 << 2),
              -dxbc::Src::V2D(2, input_register_position, 0b0100 << 2));
      a.OpDP2(dxbc::Dest::R(0, 0b0010), dxbc::Src::R(0, 0b1001), dxbc::Src::R(0, 0b1001));
      a.OpAdd(dxbc::Dest::R(0, 0b1100), dxbc::Src::V2D(1, input_register_position, 0b0100 << 4),
              -dxbc::Src::V2D(0, input_register_position, 0b0100 << 4));
      a.OpDP2(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, 0b1110), dxbc::Src::R(0, 0b1110));

      a.OpLT(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kYYYY),
             dxbc::Src::R(0, dxbc::Src::kXXXX));
      a.OpLT(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kZZZZ),
             dxbc::Src::R(0, dxbc::Src::kXXXX));
      a.OpAnd(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kWWWW),
              dxbc::Src::R(0, dxbc::Src::kXXXX));
      a.OpIf(true, dxbc::Src::R(0, dxbc::Src::kXXXX));
      { a.OpMov(dxbc::Dest::R(0, 0b0111), dxbc::Src::LU(0, 1, 2, 0)); }
      a.OpElse();
      {
        a.OpLT(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kZZZZ),
               dxbc::Src::R(0, dxbc::Src::kYYYY));
        a.OpMovC(dxbc::Dest::R(0, 0b0111), dxbc::Src::R(0, dxbc::Src::kXXXX),
                 dxbc::Src::LU(1, 2, 0, 0), dxbc::Src::LU(2, 0, 1, 0));
      }
      a.OpEndIf();

      if (key.guest_pixel_snap) {
        DXBCGuestPixelSnap snap(a, stat, 4, static_cast<u32>(snapped_value_masks.size()));
        for (u32 i = 0; i < 3; ++i) {
          load_snapped_vertex(snap, i, dxbc::Index(0, i));
        }
        const auto construct_fourth_value = [&](u32 mask, u32 value_0, u32 value_1, u32 value_2,
                                                u32 value_3) {
          a.OpAdd(dxbc::Dest::R(value_3, mask), -dxbc::Src::R(value_0), dxbc::Src::R(value_1));
          a.OpAdd(dxbc::Dest::R(value_3, mask), dxbc::Src::R(value_3), dxbc::Src::R(value_2));
        };
        construct_fourth_value(0b1111, snap.GetPositionRegister(0), snap.GetPositionRegister(1),
                               snap.GetPositionRegister(2), snap.GetPositionRegister(3));
        for (u32 i = 0; i < snapped_value_masks.size(); ++i) {
          construct_fourth_value(snapped_value_masks[i], snap.GetValueRegister(0, i),
                                 snap.GetValueRegister(1, i), snap.GetValueRegister(2, i),
                                 snap.GetValueRegister(3, i));
        }
        emit_snapped_strip(snap, 4);
        break;
      }

      for (u32 i = 0; i < 3; ++i) {
        dxbc::Index input_vertex_index(0, i);
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                  dxbc::Src::V2D(get_interpolator_vertex(input_vertex_index, j),
                                 input_register_interpolators + j));
        }
        if (key.has_point_coordinates) {
          a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011), dxbc::Src::LF(0.0f));
        }
        a.OpMov(dxbc::Dest::O(output_register_position),
                dxbc::Src::V2D(input_vertex_index, input_register_position));
        for (u32 j = 0; j < input_clip_distance_count; j += 4) {
          a.OpMov(dxbc::Dest::O(
                      output_register_clip_distances + (j >> 2),
                      (UINT32_C(1) << std::min(input_clip_distance_count - j, UINT32_C(4))) - 1),
                  dxbc::Src::V2D(input_vertex_index,
                                 input_register_clip_and_cull_distances + (j >> 2)));
        }
        a.OpEmitStream(stream);
      }

      // r1 is temporary for the fourth vertex as o# only takes mov.
      stat.temp_register_count = std::max(UINT32_C(2), stat.temp_register_count);
      for (u32 j = 0; j < key.interpolator_count; ++j) {
        u32 input_register_interpolator = input_register_interpolators + j;
        if ((key.interpolators_flat >> j) & 1) {
          a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                  dxbc::Src::V2D(flat_vertex, input_register_interpolator));
          continue;
        }
        a.OpAdd(dxbc::Dest::R(1), -dxbc::Src::V2D(dxbc::Index(0, 0), input_register_interpolator),
                dxbc::Src::V2D(dxbc::Index(0, 1), input_register_interpolator));
        a.OpAdd(dxbc::Dest::R(1), dxbc::Src::R(1),
                dxbc::Src::V2D(dxbc::Index(0, 2), input_register_interpolator));
        a.OpMov(dxbc::Dest::O(output_register_interpolators + j), dxbc::Src::R(1));
      }
      if (key.has_point_coordinates) {
        a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011), dxbc::Src::LF(0.0f));
      }
      a.OpAdd(dxbc::Dest::R(1), -dxbc::Src::V2D(dxbc::Index(0, 0), input_register_position),
              dxbc::Src::V2D(dxbc::Index(0, 1), input_register_position));
      a.OpAdd(dxbc::Dest::R(1), dxbc::Src::R(1),
              dxbc::Src::V2D(dxbc::Index(0, 2), input_register_position));
      a.OpMov(dxbc::Dest::O(output_register_position), dxbc::Src::R(1));
      for (u32 j = 0; j < input_clip_distance_count; j += 4) {
        u32 clip_distance_mask =
            (UINT32_C(1) << std::min(input_clip_distance_count - j, UINT32_C(4))) - 1;
        u32 input_register_clip_distance = input_register_clip_and_cull_distances + (j >> 2);
        a.OpAdd(dxbc::Dest::R(1, clip_distance_mask),
                -dxbc::Src::V2D(dxbc::Index(0, 0), input_register_clip_distance),
                dxbc::Src::V2D(dxbc::Index(0, 1), input_register_clip_distance));
        a.OpAdd(dxbc::Dest::R(1, clip_distance_mask), dxbc::Src::R(1),
                dxbc::Src::V2D(dxbc::Index(0, 2), input_register_clip_distance));
        a.OpMov(dxbc::Dest::O(output_register_clip_distances + (j >> 2), clip_distance_mask),
                dxbc::Src::R(1));
      }
      a.OpEmitStream(stream);
      a.OpCutStream(stream);
    } break;

    case PipelineGeometryShader::kQuadList: {
      const std::array<u32, 4> quad_strip_order =
          draw_state::GetQuadStripOrder(key.provoking_vertex_last);
      if (key.guest_pixel_snap) {
        DXBCGuestPixelSnap snap(a, stat, 4, static_cast<u32>(snapped_value_masks.size()));
        for (u32 i = 0; i < 4; ++i) {
          load_snapped_vertex(snap, i, dxbc::Index(quad_strip_order[i]));
        }
        emit_snapped_strip(snap, 4);
        break;
      }
      for (u32 i = 0; i < 4; ++i) {
        u32 input_vertex_index = quad_strip_order[i];
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                  dxbc::Src::V2D(get_interpolator_vertex(input_vertex_index, j),
                                 input_register_interpolators + j));
        }
        if (key.has_point_coordinates) {
          a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011), dxbc::Src::LF(0.0f));
        }
        a.OpMov(dxbc::Dest::O(output_register_position),
                dxbc::Src::V2D(input_vertex_index, input_register_position));
        for (u32 j = 0; j < input_clip_distance_count; j += 4) {
          a.OpMov(dxbc::Dest::O(
                      output_register_clip_distances + (j >> 2),
                      (UINT32_C(1) << std::min(input_clip_distance_count - j, UINT32_C(4))) - 1),
                  dxbc::Src::V2D(input_vertex_index,
                                 input_register_clip_and_cull_distances + (j >> 2)));
        }
        a.OpEmitStream(stream);
      }
      a.OpCutStream(stream);
    } break;

    case PipelineGeometryShader::kSnappedTriangles: {
      DXBCGuestPixelSnap snap(a, stat, 3, static_cast<u32>(snapped_value_masks.size()));
      for (u32 i = 0; i < 3; ++i) {
        load_snapped_vertex(snap, i, dxbc::Index(i));
      }
      emit_snapped_strip(snap, 3);
    } break;

    case PipelineGeometryShader::kLineList: {
      stat.temp_register_count = std::max(UINT32_C(2), stat.temp_register_count);
      dxbc::Src half_pixel_ndc_src(dxbc::Src::CB(
          0, std::to_underlying(DXBCShaderTranslator::CbufferRegister::kSystemConstants),
          offsetof(DXBCShaderTranslator::SystemConstants, point_screen_diameter_to_ndc_radius) >> 4,
          ((offsetof(DXBCShaderTranslator::SystemConstants,
                     point_screen_diameter_to_ndc_radius[0]) >>
            2) &
           3) |
              (((offsetof(DXBCShaderTranslator::SystemConstants,
                          point_screen_diameter_to_ndc_radius[1]) >>
                 2) &
                3)
               << 2)));
      // The vertices in half guest pixels in r0.xy and r1.xy.
      for (u32 i = 0; i < 2; ++i) {
        a.OpDiv(dxbc::Dest::R(i, 0b0100), dxbc::Src::LF(1.0f),
                dxbc::Src::V2D(i, input_register_position, dxbc::Src::kWWWW));
        a.OpMul(dxbc::Dest::R(i, 0b0011), dxbc::Src::V2D(i, input_register_position, 0b0100),
                dxbc::Src::R(i, dxbc::Src::kZZZZ));
        a.OpDiv(dxbc::Dest::R(i, 0b0011), dxbc::Src::R(i, 0b0100), half_pixel_ndc_src);
      }
      // The direction in r0.xy, 1 / length in r0.z. Drops lines without a length or with a NaN.
      a.OpAdd(dxbc::Dest::R(0, 0b0011), dxbc::Src::R(1, 0b0100), -dxbc::Src::R(0, 0b0100));
      a.OpDP2(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, 0b0100), dxbc::Src::R(0, 0b0100));
      a.OpSqRt(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, dxbc::Src::kZZZZ));
      a.OpLT(dxbc::Dest::R(0, 0b1000), dxbc::Src::LF(0.0f), dxbc::Src::R(0, dxbc::Src::kZZZZ));
      a.OpRetC(false, dxbc::Src::R(0, dxbc::Src::kWWWW));
      a.OpDiv(dxbc::Dest::R(0, 0b0100), dxbc::Src::LF(1.0f), dxbc::Src::R(0, dxbc::Src::kZZZZ));
      // Half a guest pixel along the normal, in NDC, in r1.xy.
      a.OpMul(dxbc::Dest::R(1, 0b0001), -dxbc::Src::R(0, dxbc::Src::kYYYY),
              dxbc::Src::R(0, dxbc::Src::kZZZZ));
      a.OpMul(dxbc::Dest::R(1, 0b0010), dxbc::Src::R(0, dxbc::Src::kXXXX),
              dxbc::Src::R(0, dxbc::Src::kZZZZ));
      a.OpMul(dxbc::Dest::R(1, 0b0011), dxbc::Src::R(1, 0b0100), half_pixel_ndc_src);
      for (u32 i = 0; i < 4; ++i) {
        u32 input_vertex_index = i >> 1;
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          a.OpMov(dxbc::Dest::O(output_register_interpolators + j),
                  dxbc::Src::V2D(get_interpolator_vertex(input_vertex_index, j),
                                 input_register_interpolators + j));
        }
        if (key.has_point_coordinates) {
          a.OpMov(dxbc::Dest::O(output_register_point_coordinates, 0b0011), dxbc::Src::LF(0.0f));
        }
        a.OpMul(dxbc::Dest::R(0, 0b0011), dxbc::Src::R(1, 0b0100),
                dxbc::Src::V2D(input_vertex_index, input_register_position, dxbc::Src::kWWWW));
        a.OpAdd(dxbc::Dest::R(0, 0b0011),
                dxbc::Src::V2D(input_vertex_index, input_register_position, 0b0100),
                (i & 1) ? dxbc::Src::R(0, 0b0100) : -dxbc::Src::R(0, 0b0100));
        a.OpMov(dxbc::Dest::O(output_register_position, 0b0011), dxbc::Src::R(0, 0b0100));
        a.OpMov(dxbc::Dest::O(output_register_position, 0b1100),
                dxbc::Src::V2D(input_vertex_index, input_register_position));
        for (u32 j = 0; j < input_clip_distance_count; j += 4) {
          a.OpMov(dxbc::Dest::O(
                      output_register_clip_distances + (j >> 2),
                      (UINT32_C(1) << std::min(input_clip_distance_count - j, UINT32_C(4))) - 1),
                  dxbc::Src::V2D(input_vertex_index,
                                 input_register_clip_and_cull_distances + (j >> 2)));
        }
        a.OpEmitStream(stream);
      }
      a.OpCutStream(stream);
    } break;

    default:
      REX_UNHANDLED_CASE(key.type);
  }

  a.OpRet();

  shader_out[dcl_temps_count_position_dwords] = stat.temp_register_count;

  shader_out[shex_position_dwords + 1] = static_cast<u32>(shader_out.size()) - shex_position_dwords;

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kShaderEx;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 stat_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(stat_position_dwords + sizeof(dxbc::Statistics) / sizeof(u32));
  std::memcpy(shader_out.data() + stat_position_dwords, &stat, sizeof(dxbc::Statistics));

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kStatistics;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  u32 shader_size_bytes = static_cast<u32>(shader_out.size() * sizeof(u32));
  {
    auto& container_header = *reinterpret_cast<dxbc::ContainerHeader*>(shader_out.data());
    container_header.InitializeIdentification();
    container_header.size_bytes = shader_size_bytes;
    container_header.blob_count = dxbc::kBlobCount;
    CalculateDXBCChecksum(reinterpret_cast<unsigned char*>(shader_out.data()),
                          static_cast<unsigned int>(shader_size_bytes), container_header.hash);
  }
  return shader_out;
}

}  // namespace rex::gpu::d3d12
