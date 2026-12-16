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

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/render_target/float16_bits.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/float16_extended_range.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host_render_target_color.h"
#include "gpu/xenos/interlock_fixed_blend.h"
#include "gpu/xenos/zpd_interlock_counter.h"
#include <rex/math.h>

namespace rex::gpu {
using namespace xenos::ucode;

void DXBCShaderTranslator::StartPixelShaderLoadROVParameters() {
  bool any_color_targets_written = GetCurrentShader().GetWritesColorTargets() != 0;
  const u32 sample_count = GetROVSampleCount();

  // system_temp_rov_params_.y is the absolute depth offset, .z 32bpp and .w 64bpp base relative.

  // 64bpp color uses 40x16 samples per 1280 byte tile, depth tiles have 40 sample halves swapped.

  in_position_used_ |= 0b0011;
  a_.OpFToU(dxbc::Dest::R(system_temp_rov_params_, 0b0011), dxbc::Src::V1D(in_reg_ps_position_));
  if (!sample_count) {
    a_.OpIShL(dxbc::Dest::R(system_temp_rov_params_, 0b0011), dxbc::Src::R(system_temp_rov_params_),
              LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                                 offsetof(SystemConstants, sample_count_log2), 0b0100));
  } else if (sample_count > 1) {
    // 2x doubles Y, 4x doubles X and Y.
    a_.OpIShL(dxbc::Dest::R(system_temp_rov_params_, sample_count == 4 ? 0b0011 : 0b0010),
              dxbc::Src::R(system_temp_rov_params_), dxbc::Src::LU(1));
  }
  // Depth only uses full 80x16 tiles instead of 40x16 half tiles.
  u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
  u32 tile_or_tile_half_width = tile_width >> static_cast<u32>(any_color_targets_written);
  u32 tile_height = xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y_;
  a_.OpUDiv(
      dxbc::Dest::R(system_temp_rov_params_, 0b1100),
      dxbc::Dest::R(system_temp_rov_params_, 0b0011),
      dxbc::Src::R(system_temp_rov_params_, 0b01000100),
      dxbc::Src::LU(tile_or_tile_half_width, tile_height, tile_or_tile_half_width, tile_height));

  a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(system_temp_rov_params_, 0b0010),
            dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), dxbc::Src::LU(tile_width));

  u32 tile_size = tile_width * tile_height;
  u32 tile_half_width = tile_width >> 1;
  if (any_color_targets_written) {
    // 64bpp uses X in the 80x16 dword region, 32bpp color and depth use z & 1, flipped for depth.

    u32 rov_address_temp = PushSystemTemp();

    a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(system_temp_rov_params_, 0b1000),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW),
              LoadSystemConstant(SystemConstants::Index::kEDRAM32bppTilePitchDwordsScaled,
                                 offsetof(SystemConstants, edram_32bpp_tile_pitch_dwords_scaled),
                                 dxbc::Src::kXXXX));

    a_.OpUShR(dxbc::Dest::R(rov_address_temp, 0b0001),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ), dxbc::Src::LU(1));
    a_.OpUMAd(dxbc::Dest::R(rov_address_temp, 0b0001),
              dxbc::Src::R(rov_address_temp, dxbc::Src::kXXXX), dxbc::Src::LU(tile_size),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY));
    a_.OpIAdd(dxbc::Dest::R(rov_address_temp, 0b0001),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW),
              dxbc::Src::R(rov_address_temp, dxbc::Src::kXXXX));

    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ), dxbc::Src::LU(tile_size),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY));
    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b1000),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW), dxbc::Src::LU(2),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY));

    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b1000),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX), dxbc::Src::LU(2),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW));

    a_.OpAnd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
             dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ), dxbc::Src::LU(1));

    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b0100),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::LU(tile_half_width),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX));
    a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0100),
              dxbc::Src::R(rov_address_temp, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ));

    // Depth and stencil flip the 40x16 half tiles relative to 32bpp color.
    a_.OpMovC(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::LI(-static_cast<i32>(tile_half_width)),
              dxbc::Src::LI(static_cast<i32>(tile_half_width)));
    a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY));

    PopSystemTemp();
  } else {
    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b0100),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ), dxbc::Src::LU(tile_size),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY));
    a_.OpUMAd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW),
              LoadSystemConstant(SystemConstants::Index::kEDRAM32bppTilePitchDwordsScaled,
                                 offsetof(SystemConstants, edram_32bpp_tile_pitch_dwords_scaled),
                                 dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ));
    a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX));
    a_.OpUGE(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
             dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(tile_half_width));
    a_.OpMovC(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
              dxbc::Src::LI(-static_cast<i32>(tile_half_width)),
              dxbc::Src::LI(static_cast<i32>(tile_half_width)));
    a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX));
  }

  a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
            dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
            LoadSystemConstant(SystemConstants::Index::kEDRAMDepthBaseDwordsScaled,
                               offsetof(SystemConstants, edram_depth_base_dwords_scaled),
                               dxbc::Src::kXXXX));
  a_.OpUDiv(dxbc::Dest::Null(), dxbc::Dest::R(system_temp_rov_params_, 0b0010),
            dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
            dxbc::Src::LU(tile_size * xenos::kEDRAMTileCount));

  // ForcedSampleCount is 4 as 2 is unsupported on Nvidia, so 2x MSAA samples 0 and 3 become 0, 1.

  if (!sample_count) {
    a_.OpIf(true,
            LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                               offsetof(SystemConstants, sample_count_log2), dxbc::Src::kXXXX));
  }
  if (sample_count == 0 || sample_count == 4) {
    a_.OpBFRev(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::VCoverage());
    a_.OpUShR(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX), dxbc::Src::LU(29));
    a_.OpBFI(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(2), dxbc::Src::LU(1),
             dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX), dxbc::Src::VCoverage());
  }
  if (!sample_count) {
    a_.OpElse();
  }
  if (sample_count != 4) {
    a_.OpUBFE(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(1), dxbc::Src::LU(3),
              dxbc::Src::VCoverage());
    a_.OpBFI(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(31), dxbc::Src::LU(1),
             dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX), dxbc::Src::VCoverage());
  }
  if (!sample_count) {
    a_.OpEndIf();
  }
}

void DXBCShaderTranslator::ROVDepthStencilTest() {
  u32 temp = PushSystemTemp();
  dxbc::Dest temp_x_dest(dxbc::Dest::R(temp, 0b0001));
  dxbc::Src temp_x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));
  dxbc::Dest temp_y_dest(dxbc::Dest::R(temp, 0b0010));
  dxbc::Dest temp_z_dest(dxbc::Dest::R(temp, 0b0100));
  dxbc::Src temp_z_src(dxbc::Src::R(temp, dxbc::Src::kZZZZ));
  dxbc::Dest temp_w_dest(dxbc::Dest::R(temp, 0b1000));
  dxbc::Src temp_w_src(dxbc::Src::R(temp, dxbc::Src::kWWWW));

  a_.OpAnd(temp_x_dest, LoadFlagsSystemConstant(), dxbc::Src::LU(kSysFlagROVDepthStencil));
  a_.OpIf(true, temp_x_src);

  bool shader_writes_depth = GetCurrentShader().IsDepthWritten();
  bool depth_stencil_early = IsROVDepthStencilEarly();
  const u32 sample_count = GetROVSampleCount();
  const u32 sample_loop_count = sample_count ? sample_count : 4;
  u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
  i32 sample_address_offset = 0;

  dxbc::Src z_ddx_src(dxbc::Src::LF(0.0f)), z_ddy_src(dxbc::Src::LF(0.0f));

  if (shader_writes_depth) {
    // Adreno 200 has no PA_SC_VPORT_ZMIN/ZMAX, so there is no clamp to the viewport depth bounds.
    ROVDepthTo24Bit(system_temp_depth_stencil_, 0, system_temp_depth_stencil_, 0, temp, 0);
  } else {
    dxbc::Src in_position_z(dxbc::Src::V1D(in_reg_ps_position_, dxbc::Src::kZZZZ));
    if (depth_stencil_early) {
      z_ddx_src = dxbc::Src::R(temp, dxbc::Src::kXXXX);
      z_ddy_src = dxbc::Src::R(temp, dxbc::Src::kYYYY);
      in_position_used_ |= 0b0100;
      a_.OpDerivRTXCoarse(temp_x_dest, in_position_z);
      a_.OpDerivRTYCoarse(temp_y_dest, in_position_z);
    } else {
      REX_ASSERT(system_temp_depth_stencil_ != UINT32_MAX);
      z_ddx_src = dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kXXXX);
      z_ddy_src = dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kYYYY);
    }
    a_.OpMax(temp_z_dest, z_ddx_src.Abs(), z_ddy_src.Abs());
    in_front_face_used_ = true;
    a_.OpIf(true, dxbc::Src::V1D(in_reg_ps_front_face_sample_index_, dxbc::Src::kXXXX));
    a_.OpMAd(
        temp_z_dest, temp_z_src,
        LoadSystemConstant(SystemConstants::Index::kEDRAMPolyOffsetFront,
                           offsetof(SystemConstants, edram_poly_offset_front), dxbc::Src::kXXXX),
        LoadSystemConstant(SystemConstants::Index::kEDRAMPolyOffsetFront,
                           offsetof(SystemConstants, edram_poly_offset_front), dxbc::Src::kYYYY));
    a_.OpElse();
    a_.OpMAd(
        temp_z_dest, temp_z_src,
        LoadSystemConstant(SystemConstants::Index::kEDRAMPolyOffsetBack,
                           offsetof(SystemConstants, edram_poly_offset_back), dxbc::Src::kXXXX),
        LoadSystemConstant(SystemConstants::Index::kEDRAMPolyOffsetBack,
                           offsetof(SystemConstants, edram_poly_offset_back), dxbc::Src::kYYYY));
    a_.OpEndIf();
    // Do not clamp the center depth, sample derivatives are added to it and it must stay linear.
    in_position_used_ |= 0b0100;
    a_.OpAdd(temp_z_dest, temp_z_src, in_position_z);
  }

  for (u32 i = 0; i < sample_loop_count; ++i) {
    // Early depth/stencil writes may defer to shader end, so write system_temp_depth_stencil_.
    dxbc::Dest sample_depth_stencil_dest(
        depth_stencil_early ? dxbc::Dest::R(system_temp_depth_stencil_, 1 << i) : temp_w_dest);
    dxbc::Src sample_depth_stencil_src(
        depth_stencil_early ? dxbc::Src::R(system_temp_depth_stencil_).Select(i) : temp_w_src);

    a_.OpAnd(temp_w_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(1 << i));
    a_.OpIf(true, temp_w_src);

    u32 sample_temp = PushSystemTemp();
    dxbc::Dest sample_temp_x_dest(dxbc::Dest::R(sample_temp, 0b0001));
    dxbc::Src sample_temp_x_src(dxbc::Src::R(sample_temp, dxbc::Src::kXXXX));
    dxbc::Dest sample_temp_y_dest(dxbc::Dest::R(sample_temp, 0b0010));
    dxbc::Src sample_temp_y_src(dxbc::Src::R(sample_temp, dxbc::Src::kYYYY));
    dxbc::Dest sample_temp_z_dest(dxbc::Dest::R(sample_temp, 0b0100));
    dxbc::Src sample_temp_z_src(dxbc::Src::R(sample_temp, dxbc::Src::kZZZZ));
    dxbc::Dest sample_temp_w_dest(dxbc::Dest::R(sample_temp, 0b1000));
    dxbc::Src sample_temp_w_src(dxbc::Src::R(sample_temp, dxbc::Src::kWWWW));

    if (shader_writes_depth) {
      REX_ASSERT(!depth_stencil_early);
      a_.OpMov(sample_depth_stencil_dest,
               dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kXXXX));
    } else {
      const auto add_sample_offset = [&](bool is_4x) {
        // ForcedSampleCount is 4 at 2x.
        const i8(&position)[2] = draw_state::GetInterlockSamplePosition(
            options_.interlock_xenos_sample_positions, is_4x, false, i);
        a_.OpMAd(sample_depth_stencil_dest, z_ddx_src,
                 dxbc::Src::LF(static_cast<f32>(position[0]) * (1.0f / 16.0f)), temp_z_src);
        a_.OpMAd(sample_depth_stencil_dest, z_ddy_src,
                 dxbc::Src::LF(static_cast<f32>(position[1]) * (1.0f / 16.0f)),
                 sample_depth_stencil_src, true);
      };
      if (sample_count == 1) {
        // A single sample is at the center.
        a_.OpMov(sample_depth_stencil_dest, temp_z_src, true);
      } else if (sample_count || i >= 2) {
        add_sample_offset(sample_count != 2);
      } else {
        a_.OpIf(true,
                LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                                   offsetof(SystemConstants, sample_count_log2), dxbc::Src::kXXXX));
        add_sample_offset(true);
        a_.OpElse();
        add_sample_offset(false);
        if (!i) {
          a_.OpMovC(
              sample_depth_stencil_dest,
              LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                                 offsetof(SystemConstants, sample_count_log2), dxbc::Src::kYYYY),
              sample_depth_stencil_src, temp_z_src, true);
        }
        a_.OpEndIf();
      }
      ROVDepthTo24Bit(sample_depth_stencil_src.index_1d.index, sample_depth_stencil_src.swizzle & 3,
                      sample_depth_stencil_src.index_1d.index, sample_depth_stencil_src.swizzle & 3,
                      sample_temp, 0);
    }

    if (uav_index_edram_ == kBindingIndexUnallocated) {
      uav_index_edram_ = uav_count_++;
    }
    a_.OpLdUAVTyped(
        sample_temp_x_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), 1,
        dxbc::Src::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM), dxbc::Src::kXXXX));

    a_.OpUShR(sample_temp_y_dest, sample_temp_x_src, dxbc::Src::LU(8));
    a_.OpIAdd(sample_temp_z_dest, sample_depth_stencil_src, -sample_temp_y_src);
    a_.OpILT(sample_temp_w_dest, sample_temp_z_src, dxbc::Src::LI(0));
    a_.OpMovC(sample_temp_w_dest, sample_temp_w_src, dxbc::Src::LU(kSysFlagROVDepthPassIfLess),
              dxbc::Src::LU(kSysFlagROVDepthPassIfGreater));
    a_.OpMovC(sample_temp_z_dest, sample_temp_z_src, sample_temp_w_src,
              dxbc::Src::LU(kSysFlagROVDepthPassIfEqual));
    a_.OpAnd(sample_temp_z_dest, sample_temp_z_src, LoadFlagsSystemConstant());
    a_.OpIf(true, sample_temp_z_src);
    {
      a_.OpAnd(sample_temp_z_dest, LoadFlagsSystemConstant(), dxbc::Src::LU(kSysFlagROVDepthWrite));
      a_.OpMovC(sample_depth_stencil_dest, sample_temp_z_src, sample_depth_stencil_src,
                sample_temp_y_src);
    }
    a_.OpElse();
    {
      a_.OpAnd(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
               dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
               dxbc::Src::LU(~static_cast<u32>(1 << i)));
    }
    a_.OpEndIf();
    a_.OpBFI(sample_depth_stencil_dest, dxbc::Src::LU(24), dxbc::Src::LU(8),
             sample_depth_stencil_src, sample_temp_x_src);

    a_.OpAnd(sample_temp_y_dest, LoadFlagsSystemConstant(), dxbc::Src::LU(kSysFlagROVStencilTest));
    a_.OpIf(true, sample_temp_y_src);
    {
      in_front_face_used_ = true;
      a_.OpIf(true, dxbc::Src::V1D(in_reg_ps_front_face_sample_index_, dxbc::Src::kXXXX));
      for (u32 j = 0; j < 2; ++j) {
        if (j) {
          a_.OpElse();
        }
        dxbc::Src stencil_read_mask_src(
            LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                               j ? offsetof(SystemConstants, edram_stencil_back_read_mask)
                                 : offsetof(SystemConstants, edram_stencil_front_read_mask),
                               dxbc::Src::kXXXX));
        a_.OpAnd(sample_temp_y_dest,
                 LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                    j ? offsetof(SystemConstants, edram_stencil_back_reference)
                                      : offsetof(SystemConstants, edram_stencil_front_reference),
                                    dxbc::Src::kXXXX),
                 stencil_read_mask_src);
        a_.OpAnd(sample_temp_z_dest, sample_temp_x_src, stencil_read_mask_src);
      }
      a_.OpEndIf();
      a_.OpIAdd(sample_temp_y_dest, sample_temp_y_src, -sample_temp_z_src);
      a_.OpILT(sample_temp_z_dest, sample_temp_y_src, dxbc::Src::LI(0));
      a_.OpMovC(sample_temp_z_dest, sample_temp_z_src,
                dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kLess)),
                dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kGreater)));
      a_.OpMovC(sample_temp_y_dest, sample_temp_y_src, sample_temp_z_src,
                dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kEqual)));
      in_front_face_used_ = true;
      a_.OpMovC(sample_temp_z_dest,
                dxbc::Src::V1D(in_reg_ps_front_face_sample_index_, dxbc::Src::kXXXX),
                LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                   offsetof(SystemConstants, edram_stencil_front_func_ops),
                                   dxbc::Src::kXXXX),
                LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                   offsetof(SystemConstants, edram_stencil_back_func_ops),
                                   dxbc::Src::kXXXX));
      a_.OpAnd(sample_temp_y_dest, sample_temp_y_src, sample_temp_z_src);
      a_.OpIf(true, sample_temp_y_src);
      {
        a_.OpAnd(sample_temp_y_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
                 dxbc::Src::LU(1 << i));
        a_.OpMovC(sample_temp_y_dest, sample_temp_y_src, dxbc::Src::LU(6), dxbc::Src::LU(9));
        a_.OpUBFE(sample_temp_y_dest, dxbc::Src::LU(3), sample_temp_y_src, sample_temp_z_src);
      }
      a_.OpElse();
      {
        a_.OpUBFE(sample_temp_y_dest, dxbc::Src::LU(3), dxbc::Src::LU(3), sample_temp_z_src);
        a_.OpAnd(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
                 dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
                 dxbc::Src::LU(~static_cast<u32>(1 << i)));
      }
      a_.OpEndIf();

      a_.OpSwitch(sample_temp_y_src);
      {
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kZero)));
        a_.OpMov(sample_temp_y_dest, dxbc::Src::LU(0));
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kReplace)));
        in_front_face_used_ = true;
        a_.OpMovC(sample_temp_y_dest,
                  dxbc::Src::V1D(in_reg_ps_front_face_sample_index_, dxbc::Src::kXXXX),
                  LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                     offsetof(SystemConstants, edram_stencil_front_reference),
                                     dxbc::Src::kXXXX),
                  LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                     offsetof(SystemConstants, edram_stencil_back_reference),
                                     dxbc::Src::kXXXX));
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kIncrementClamp)));
        {
          a_.OpAnd(sample_temp_y_dest, sample_temp_x_src, dxbc::Src::LU(UINT8_MAX));
          a_.OpIAdd(sample_temp_y_dest, sample_temp_y_src, dxbc::Src::LI(1));
          a_.OpIMin(sample_temp_y_dest, sample_temp_y_src, dxbc::Src::LI(UINT8_MAX));
        }
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kDecrementClamp)));
        {
          a_.OpAnd(sample_temp_y_dest, sample_temp_x_src, dxbc::Src::LU(UINT8_MAX));
          a_.OpIAdd(sample_temp_y_dest, sample_temp_y_src, dxbc::Src::LI(-1));
          a_.OpIMax(sample_temp_y_dest, sample_temp_y_src, dxbc::Src::LI(0));
        }
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kInvert)));
        a_.OpNot(sample_temp_y_dest, sample_temp_x_src);
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kIncrementWrap)));
        a_.OpIAdd(sample_temp_y_dest, sample_temp_x_src, dxbc::Src::LI(1));
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::StencilOp::kDecrementWrap)));
        a_.OpIAdd(sample_temp_y_dest, sample_temp_x_src, dxbc::Src::LI(-1));
        a_.OpBreak();
        a_.OpDefault();
        a_.OpMov(sample_temp_y_dest, sample_temp_x_src);
        a_.OpBreak();
      }
      a_.OpEndSwitch();

      in_front_face_used_ = true;
      a_.OpMovC(sample_temp_z_dest,
                dxbc::Src::V1D(in_reg_ps_front_face_sample_index_, dxbc::Src::kXXXX),
                LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                   offsetof(SystemConstants, edram_stencil_front_write_mask),
                                   dxbc::Src::kXXXX),
                LoadSystemConstant(SystemConstants::Index::kEDRAMStencil,
                                   offsetof(SystemConstants, edram_stencil_back_write_mask),
                                   dxbc::Src::kXXXX));
      a_.OpAnd(sample_temp_y_dest, sample_temp_y_src, sample_temp_z_src);
      a_.OpNot(sample_temp_z_dest, sample_temp_z_src);
      a_.OpAnd(sample_depth_stencil_dest, sample_depth_stencil_src, sample_temp_z_src);
      a_.OpOr(sample_depth_stencil_dest, sample_depth_stencil_src, sample_temp_y_src);
    }
    a_.OpEndIf();

    a_.OpAnd(sample_temp_y_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(1 << i));
    a_.OpIf(false, sample_temp_y_src);
    {
      a_.OpBFI(sample_depth_stencil_dest, dxbc::Src::LU(8), dxbc::Src::LU(0),
               sample_depth_stencil_src, sample_temp_x_src);
    }
    a_.OpEndIf();
    a_.OpINE(sample_temp_x_dest, sample_depth_stencil_src, sample_temp_x_src);
    if (depth_stencil_early && !GetCurrentShader().IsImplicitEarlyZWriteAllowed()) {
      // The late write sample bits are bits 4:7 of system_temp_rov_params_.x.
      a_.OpBFI(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(1),
               dxbc::Src::LU(4 + i), sample_temp_x_src,
               dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX));
    } else {
      a_.OpIf(true, sample_temp_x_src);
      {
        if (depth_stencil_early) {
          a_.OpAnd(sample_temp_x_dest, LoadFlagsSystemConstant(),
                   dxbc::Src::LU(kSysFlagROVDepthStencilEarlyWrite));
          a_.OpIf(true, sample_temp_x_src);
        }
        if (uav_index_edram_ == kBindingIndexUnallocated) {
          uav_index_edram_ = uav_count_++;
        }
        a_.OpStoreUAVTyped(dxbc::Dest::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM)),
                           dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), 1,
                           sample_depth_stencil_src);
        if (depth_stencil_early) {
          a_.OpElse();
          a_.OpOr(dxbc::Dest::R(system_temp_rov_params_, 0b0001),
                  dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
                  dxbc::Src::LU(1 << (4 + i)));
          a_.OpEndIf();
        }
      }
      a_.OpEndIf();
    }

    PopSystemTemp();

    a_.OpEndIf();

    // Sample offsets are +0, +(80*scale_x), +1 and +(80*scale_x+1).
    if (i + 1 < sample_loop_count) {
      i32 sample_address_step = (i & 1) ? -static_cast<i32>(tile_width) + 2 - static_cast<i32>(i)
                                        : static_cast<i32>(tile_width);
      a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                dxbc::Src::LI(sample_address_step));
      sample_address_offset += sample_address_step;
    }
  }
  // The deferred stores start from the first sample.
  if (sample_address_offset) {
    a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::LI(-sample_address_offset));
  }

  if (IsROVDepthStencilEarly()) {
    // Rejection must be at 2x2 quad granularity because texture fetches need derivatives.

    a_.OpAnd(dxbc::Dest::R(temp, 0b0001), dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(0b11111111));
    a_.OpMovC(dxbc::Dest::R(temp, 0b0001), dxbc::Src::R(temp, dxbc::Src::kXXXX),
              dxbc::Src::LF(1.0f), dxbc::Src::LF(0.0f));
    a_.OpDerivRTXFine(dxbc::Dest::R(temp, 0b0010), dxbc::Src::R(temp, dxbc::Src::kXXXX));
    a_.OpMovC(dxbc::Dest::R(temp, 0b0001), dxbc::Src::R(temp, dxbc::Src::kYYYY),
              dxbc::Src::LF(1.0f), dxbc::Src::R(temp, dxbc::Src::kXXXX));
    a_.OpDerivRTYCoarse(dxbc::Dest::R(temp, 0b0010), dxbc::Src::R(temp, dxbc::Src::kXXXX));
    a_.OpMovC(dxbc::Dest::R(temp, 0b0001), dxbc::Src::R(temp, dxbc::Src::kYYYY),
              dxbc::Src::LF(1.0f), dxbc::Src::R(temp, dxbc::Src::kXXXX));
    a_.OpRetC(false, dxbc::Src::R(temp, dxbc::Src::kXXXX));
  }

  a_.OpEndIf();

  PopSystemTemp();
}

namespace {

/**
 * Emits the cases of a switch over the PSI color format flags, calling emit_format with one format
 * of each case. The default case covers k_32_FLOAT and k_32_32_FLOAT.
 */
template <typename EmitFormat>
void EmitROVColorFormatCases(dxbc::Assembler& a, bool with_default, EmitFormat&& emit_format) {
  using Format = xenos::ColorRenderTargetFormat;
  static constexpr Format kCases[][2] = {
      {Format::k_8_8_8_8, Format::k_8_8_8_8},
      {Format::k_8_8_8_8_GAMMA, Format::k_8_8_8_8_GAMMA},
      {Format::k_2_10_10_10, Format::k_2_10_10_10_AS_10_10_10_10},
      {Format::k_2_10_10_10_FLOAT, Format::k_2_10_10_10_FLOAT_AS_16_16_16_16},
      {Format::k_16_16, Format::k_16_16},
      {Format::k_16_16_16_16, Format::k_16_16_16_16},
      {Format::k_16_16_FLOAT, Format::k_16_16_FLOAT},
      {Format::k_16_16_16_16_FLOAT, Format::k_16_16_16_16_FLOAT},
  };
  for (const Format* formats : kCases) {
    a.OpCase(dxbc::Src::LU(RenderTargetCache::AddPSIColorFormatFlags(formats[0])));
    if (formats[1] != formats[0]) {
      a.OpCase(dxbc::Src::LU(RenderTargetCache::AddPSIColorFormatFlags(formats[1])));
    }
    emit_format(formats[0]);
    a.OpBreak();
  }
  if (with_default) {
    a.OpDefault();
    emit_format(Format::k_32_FLOAT);
    a.OpBreak();
  }
}

}  // namespace

void DXBCShaderTranslator::ROVUnpackColor(u32 rt_index, u32 packed_temp, u32 packed_temp_components,
                                          u32 color_temp, u32 temp1, u32 temp1_component, u32 temp2,
                                          u32 temp2_component) {
  REX_ASSERT(color_temp != packed_temp || packed_temp_components == 0);

  dxbc::Src packed_temp_low(dxbc::Src::R(packed_temp).Select(packed_temp_components));

  a_.OpMov(dxbc::Dest::R(color_temp, 0b1100), dxbc::Src::LF(0.0f, 0.0f, 0.0f, 1.0f));

  auto unpack = [&](xenos::ColorRenderTargetFormat format) {
    using Format = xenos::ColorRenderTargetFormat;
    switch (format) {
      case Format::k_8_8_8_8:
      case Format::k_8_8_8_8_GAMMA:
        a_.OpUBFE(dxbc::Dest::R(color_temp), dxbc::Src::LU(8), dxbc::Src::LU(0, 8, 16, 24),
                  packed_temp_low);
        a_.OpUToF(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp));
        a_.OpMul(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp), dxbc::Src::LF(1.0f / 255.0f));
        if (format == Format::k_8_8_8_8_GAMMA) {
          for (u32 j = 0; j < 3; ++j) {
            PWLGammaToLinear(a_, color_temp, j, color_temp, j, true, temp1, temp1_component, temp2,
                             temp2_component);
          }
        }
        break;
      case Format::k_2_10_10_10:
      case Format::k_2_10_10_10_AS_10_10_10_10:
        a_.OpUBFE(dxbc::Dest::R(color_temp), dxbc::Src::LU(10, 10, 10, 2),
                  dxbc::Src::LU(0, 10, 20, 30), packed_temp_low);
        a_.OpUToF(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp));
        a_.OpMul(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp),
                 dxbc::Src::LF(1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 3.0f));
        break;
      case Format::k_2_10_10_10_FLOAT:
      case Format::k_2_10_10_10_FLOAT_AS_16_16_16_16:
        a_.OpUBFE(dxbc::Dest::R(color_temp, 0b1000), dxbc::Src::LU(2), dxbc::Src::LU(30),
                  packed_temp_low);
        a_.OpUToF(dxbc::Dest::R(color_temp, 0b1000), dxbc::Src::R(color_temp, dxbc::Src::kWWWW));
        a_.OpMul(dxbc::Dest::R(color_temp, 0b1000), dxbc::Src::R(color_temp, dxbc::Src::kWWWW),
                 dxbc::Src::LF(1.0f / 3.0f));
        // Process in reverse, color_temp.r holds the packed color when packed_temp is color_temp.
        for (i32 i = 2; i >= 0; --i) {
          Float7e3To32(a_, dxbc::Dest::R(color_temp, 1 << i), packed_temp, packed_temp_components,
                       i * 10, color_temp, i, temp1, temp1_component);
        }
        break;
      case Format::k_16_16:
      case Format::k_16_16_16_16: {
        dxbc::Dest color_components_dest(
            dxbc::Dest::R(color_temp, format == Format::k_16_16_16_16 ? 0b1111 : 0b0011));
        a_.OpIBFE(color_components_dest, dxbc::Src::LU(16), dxbc::Src::LU(0, 16, 0, 16),
                  dxbc::Src::R(packed_temp, 0b01010000 + packed_temp_components * 0b01010101));
        a_.OpIToF(color_components_dest, dxbc::Src::R(color_temp));
        a_.OpMul(color_components_dest, dxbc::Src::R(color_temp),
                 dxbc::Src::LF(options_.fixed16_s5_10 ? 1.0f / fixed16::kS5Point10Scale
                                                      : 32.0f / 32767.0f));
      } break;
      case Format::k_16_16_FLOAT:
      case Format::k_16_16_16_16_FLOAT: {
        const u32 color_components = format == Format::k_16_16_16_16_FLOAT ? 0b1111 : 0b0011;
        dxbc::Dest color_components_dest(dxbc::Dest::R(color_temp, color_components));
        a_.OpUBFE(color_components_dest, dxbc::Src::LU(16), dxbc::Src::LU(0, 16, 0, 16),
                  dxbc::Src::R(packed_temp, 0b01010000 + packed_temp_components * 0b01010101));
        if (float16_extended_range_render_targets_) {
          F16ExtendedRangeToFloat32(color_temp, color_temp, color_components);
        } else {
          a_.OpF16ToF32(color_components_dest, dxbc::Src::R(color_temp));
        }
      } break;
      default:
        if (packed_temp != color_temp) {
          a_.OpMov(dxbc::Dest::R(color_temp, 0b0011),
                   dxbc::Src::R(packed_temp, 0b0100 + packed_temp_components * 0b0101));
        }
        break;
    }
  };

  const std::optional<xenos::ColorRenderTargetFormat> format = GetROVColorFormat(rt_index);
  if (format) {
    unpack(*format);
    return;
  }

  a_.OpSwitch(LoadSystemConstant(
      SystemConstants::Index::kEDRAMRTFormatFlags,
      offsetof(SystemConstants, edram_rt_format_flags) + sizeof(u32) * rt_index, dxbc::Src::kXXXX));
  EmitROVColorFormatCases(a_, packed_temp != color_temp, unpack);
  a_.OpEndSwitch();
}

void DXBCShaderTranslator::ROVPackPreClampedColor(u32 rt_index, u32 color_temp, u32 packed_temp,
                                                  u32 packed_temp_components, u32 temp1,
                                                  u32 temp1_component, u32 temp2,
                                                  u32 temp2_component) {
  // The caller must clamp normalized formats before packing.

  REX_ASSERT(color_temp != packed_temp || packed_temp_components == 0);

  dxbc::Dest packed_dest_low(dxbc::Dest::R(packed_temp, 1 << packed_temp_components));
  dxbc::Src packed_src_low(dxbc::Src::R(packed_temp).Select(packed_temp_components));
  dxbc::Dest temp1_dest(dxbc::Dest::R(temp1, 1 << temp1_component));
  dxbc::Src temp1_src(dxbc::Src::R(temp1).Select(temp1_component));
  dxbc::Dest temp2_dest(dxbc::Dest::R(temp2, 1 << temp2_component));
  dxbc::Src temp2_src(dxbc::Src::R(temp2).Select(temp2_component));

  a_.OpMov(dxbc::Dest::R(packed_temp, 1 << (packed_temp_components + 1)), dxbc::Src::LU(0));

  auto pack = [&](xenos::ColorRenderTargetFormat format) {
    using Format = xenos::ColorRenderTargetFormat;
    switch (format) {
      case Format::k_8_8_8_8:
      case Format::k_8_8_8_8_GAMMA:
        for (u32 j = 0; j < 4; ++j) {
          if (format == Format::k_8_8_8_8_GAMMA && j < 3) {
            PreSaturatedLinearToPWLGamma(a_, temp1, temp1_component, color_temp, j, temp1,
                                         temp1_component, temp2, temp2_component);
            a_.OpMAd(temp1_dest, temp1_src, dxbc::Src::LF(255.0f), dxbc::Src::LF(0.5f));
          } else {
            a_.OpMAd(temp1_dest, dxbc::Src::R(color_temp).Select(j), dxbc::Src::LF(255.0f),
                     dxbc::Src::LF(0.5f));
          }
          a_.OpFToU(j ? temp1_dest : packed_dest_low, temp1_src);
          if (j) {
            a_.OpBFI(packed_dest_low, dxbc::Src::LU(8), dxbc::Src::LU(j * 8), temp1_src,
                     packed_src_low);
          }
        }
        break;
      case Format::k_2_10_10_10:
      case Format::k_2_10_10_10_AS_10_10_10_10:
        for (u32 i = 0; i < 4; ++i) {
          a_.OpMAd(temp1_dest, dxbc::Src::R(color_temp).Select(i),
                   dxbc::Src::LF(i < 3 ? 1023.0f : 3.0f), dxbc::Src::LF(0.5f));
          a_.OpFToU(i ? temp1_dest : packed_dest_low, temp1_src);
          if (i) {
            a_.OpBFI(packed_dest_low, dxbc::Src::LU(i < 3 ? 10 : 2), dxbc::Src::LU(i * 10),
                     temp1_src, packed_src_low);
          }
        }
        break;
      case Format::k_2_10_10_10_FLOAT:
      case Format::k_2_10_10_10_FLOAT_AS_16_16_16_16:
        // PreClampedFloat32To7e3 allows the destination to be the source.
        PreClampedFloat32To7e3(a_, packed_temp, packed_temp_components, color_temp, 0, temp1,
                               temp1_component);
        for (u32 i = 1; i < 3; ++i) {
          PreClampedFloat32To7e3(a_, temp1, temp1_component, color_temp, i, temp2, temp2_component);
          a_.OpBFI(packed_dest_low, dxbc::Src::LU(10), dxbc::Src::LU(i * 10), temp1_src,
                   packed_src_low);
        }
        a_.OpMAd(temp1_dest, dxbc::Src::R(color_temp, dxbc::Src::kWWWW), dxbc::Src::LF(3.0f),
                 dxbc::Src::LF(0.5f));
        a_.OpFToU(temp1_dest, temp1_src);
        a_.OpBFI(packed_dest_low, dxbc::Src::LU(2), dxbc::Src::LU(30), temp1_src, packed_src_low);
        break;
      case Format::k_16_16:
      case Format::k_16_16_16_16: {
        const u32 component_count = format == Format::k_16_16_16_16 ? 4 : 2;
        for (u32 j = 0; j < component_count; ++j) {
          if (options_.fixed16_s5_10) {
            // Rounded half up, so -0.5 packs to 0, and -32 to 0x8000.
            a_.OpMAd(temp1_dest, dxbc::Src::R(color_temp).Select(j),
                     dxbc::Src::LF(fixed16::kS5Point10Scale), dxbc::Src::LF(0.5f));
            a_.OpRoundNI(temp1_dest, temp1_src);
          } else {
            a_.OpGE(temp2_dest, dxbc::Src::R(color_temp).Select(j), dxbc::Src::LF(0.0f));
            a_.OpMovC(temp2_dest, temp2_src, dxbc::Src::LF(0.5f), dxbc::Src::LF(-0.5f));
            a_.OpMAd(temp1_dest, dxbc::Src::R(color_temp).Select(j),
                     dxbc::Src::LF(fixed16::kUnitScale), temp2_src);
          }
          dxbc::Dest packed_dest_half(
              dxbc::Dest::R(packed_temp, 1 << (packed_temp_components + (j >> 1))));
          a_.OpFToI((j & 1) ? temp1_dest : packed_dest_half, temp1_src);
          if (j & 1) {
            a_.OpBFI(packed_dest_half, dxbc::Src::LU(16), dxbc::Src::LU(16), temp1_src,
                     dxbc::Src::R(packed_temp).Select(packed_temp_components + (j >> 1)));
          }
        }
      } break;
      case Format::k_16_16_FLOAT:
      case Format::k_16_16_16_16_FLOAT: {
        const u32 component_count = format == Format::k_16_16_16_16_FLOAT ? 4 : 2;
        const u32 f16_temp = PushSystemTemp();
        Float32ToF16(
            f16_temp, color_temp, (1 << component_count) - 1,
            float16_extended_range_render_targets_ ? float16::kExtendedMax : float16::kIeeeMax);
        for (u32 j = 0; j < component_count; ++j) {
          dxbc::Dest packed_dest_half(
              dxbc::Dest::R(packed_temp, 1 << (packed_temp_components + (j >> 1))));
          if (j & 1) {
            a_.OpBFI(packed_dest_half, dxbc::Src::LU(16), dxbc::Src::LU(16),
                     dxbc::Src::R(f16_temp).Select(j),
                     dxbc::Src::R(packed_temp).Select(packed_temp_components + (j >> 1)));
          } else {
            a_.OpMov(packed_dest_half, dxbc::Src::R(f16_temp).Select(j));
          }
        }
        PopSystemTemp();
      } break;
      default:
        if (packed_temp != color_temp) {
          a_.OpMov(dxbc::Dest::R(packed_temp, 0b11 << packed_temp_components),
                   dxbc::Src::R(color_temp, 0b0100 << (packed_temp_components * 2)));
        }
        break;
    }
  };

  const std::optional<xenos::ColorRenderTargetFormat> format = GetROVColorFormat(rt_index);
  if (format) {
    pack(*format);
    return;
  }

  a_.OpSwitch(LoadSystemConstant(
      SystemConstants::Index::kEDRAMRTFormatFlags,
      offsetof(SystemConstants, edram_rt_format_flags) + sizeof(u32) * rt_index, dxbc::Src::kXXXX));
  EmitROVColorFormatCases(a_, packed_temp != color_temp, pack);
  a_.OpEndSwitch();
}

bool DXBCShaderTranslator::IsROVFixed10BlendPossible(u32 rt_index) const {
  const std::optional<xenos::ColorRenderTargetFormat> format = GetROVColorFormat(rt_index);
  return options_.interlock_fixed_point_blend &&
         (!format || interlock_fixed_blend::IsFixed10Format(*format));
}

void DXBCShaderTranslator::ROVFixed10FormatCases(
    u32 rt_index, const std::function<void(xenos::ColorRenderTargetFormat)>& emit) {
  using Format = xenos::ColorRenderTargetFormat;
  if (const std::optional<Format> format = GetROVColorFormat(rt_index)) {
    emit(*format);
    return;
  }
  a_.OpSwitch(LoadSystemConstant(
      SystemConstants::Index::kEDRAMRTFormatFlags,
      offsetof(SystemConstants, edram_rt_format_flags) + sizeof(u32) * rt_index, dxbc::Src::kXXXX));
  for (Format format : {Format::k_8_8_8_8_GAMMA, Format::k_2_10_10_10,
                        Format::k_2_10_10_10_AS_10_10_10_10, Format::k_8_8_8_8}) {
    if (format == Format::k_8_8_8_8) {
      a_.OpDefault();
    } else {
      a_.OpCase(dxbc::Src::LU(RenderTargetCache::AddPSIColorFormatFlags(format)));
    }
    emit(format);
    a_.OpBreak();
  }
  a_.OpEndSwitch();
}

void DXBCShaderTranslator::ROVFloatToUnorm(u32 temp, u32 rgb_bits, u32 alpha_bits) {
  const u32 rgb_max = (UINT32_C(1) << rgb_bits) - 1;
  FloatToUnorm(temp, dxbc::Src::LU(rgb_max, rgb_max, rgb_max, (UINT32_C(1) << alpha_bits) - 1));
}

void DXBCShaderTranslator::FloatToUnorm(u32 temp, const dxbc::Src& max_value) {
  const u32 scratch_temp = PushSystemTemp();
  const u32 nan_temp = PushSystemTemp();
  dxbc::Dest dest(dxbc::Dest::R(temp));
  dxbc::Src src(dxbc::Src::R(temp));
  dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp));
  dxbc::Src scratch_src(dxbc::Src::R(scratch_temp));
  // NaN converts by its sign like an infinity, see ReplaceNaNWithInfinity. Without the console's
  // arithmetic, the saturation below makes it 0.
  if (RoundsTowardZero()) {
    a_.OpAnd(dxbc::Dest::R(nan_temp), src, dxbc::Src::LU(0x7FFFFFFF));
    a_.OpULT(dxbc::Dest::R(nan_temp), dxbc::Src::LU(0x7F800000), dxbc::Src::R(nan_temp));
    a_.OpILT(scratch_dest, src, dxbc::Src::LI(0));
    a_.OpMovC(scratch_dest, scratch_src, dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
    a_.OpMovC(dest, dxbc::Src::R(nan_temp), scratch_src, src);
  }
  // x * 2^23 is exact, so the conversion truncates to 23 fraction bits.
  a_.OpMov(dest, src, true);
  a_.OpMul(dest, src, dxbc::Src::LF(8388608.0f));
  a_.OpFToU(dest, src);
  // floor(truncated * max / 2^23 + 1/2) in 32 bits, truncated split at bit 12.
  a_.OpUShR(scratch_dest, src, dxbc::Src::LU(12));
  a_.OpAnd(dest, src, dxbc::Src::LU(0xFFF));
  a_.OpUMAd(dest, src, max_value, dxbc::Src::LU(UINT32_C(1) << 22));
  a_.OpUShR(dest, src, dxbc::Src::LU(12));
  a_.OpUMAd(dest, scratch_src, max_value, src);
  a_.OpUShR(dest, src, dxbc::Src::LU(11));
  PopSystemTemp(2);
}

void DXBCShaderTranslator::ROVWiden8To10(u32 temp, u32 components) {
  const u32 scratch_temp = PushSystemTemp();
  a_.OpUShR(dxbc::Dest::R(scratch_temp, components), dxbc::Src::R(temp), dxbc::Src::LU(6));
  a_.OpUMAd(dxbc::Dest::R(temp, components), dxbc::Src::R(temp), dxbc::Src::LU(4),
            dxbc::Src::R(scratch_temp));
  PopSystemTemp();
}

void DXBCShaderTranslator::ROVLinear10ToGamma8(u32 temp) {
  // The curve is concave, so the segment of a value is the lowest one at it.
  static constexpr u32 kOffsets[] = {32, 64, 128};
  const u32 segment_temp = PushSystemTemp();
  const u32 gamma_temp = PushSystemTemp();
  dxbc::Dest segment_dest(dxbc::Dest::R(segment_temp, 0b0111));
  dxbc::Src segment_src(dxbc::Src::R(segment_temp));
  for (u32 i = 0; i < 3; ++i) {
    a_.OpUShR(segment_dest, dxbc::Src::R(temp), dxbc::Src::LU(i + 1));
    a_.OpIAdd(segment_dest, segment_src, dxbc::Src::LU(kOffsets[i]));
    a_.OpUMin(dxbc::Dest::R(gamma_temp, 0b0111), dxbc::Src::R(i ? gamma_temp : temp), segment_src);
  }
  a_.OpMov(dxbc::Dest::R(temp, 0b0111), dxbc::Src::R(gamma_temp));
  PopSystemTemp(2);
}

void DXBCShaderTranslator::ROVGamma8ToLinear10(u32 temp) {
  // The curve is convex, so the segment of a value is the highest one at it, negative below 0.
  static constexpr i32 kOffsets[] = {64, 256, 1024};
  const u32 segment_temp = PushSystemTemp();
  const u32 extra_temp = PushSystemTemp();
  const u32 linear_temp = PushSystemTemp();
  dxbc::Dest segment_dest(dxbc::Dest::R(segment_temp, 0b0111));
  dxbc::Src segment_src(dxbc::Src::R(segment_temp));
  for (u32 i = 0; i < 3; ++i) {
    a_.OpIMAd(segment_dest, dxbc::Src::R(temp), dxbc::Src::LI(2 << i), dxbc::Src::LI(-kOffsets[i]));
    if (i) {
      // The bits the shift dropped, none in the first segment.
      a_.OpIShR(dxbc::Dest::R(extra_temp, 0b0111), segment_src, dxbc::Src::LU(9 - i));
      a_.OpIAdd(segment_dest, segment_src, dxbc::Src::R(extra_temp));
    }
    a_.OpIMax(dxbc::Dest::R(linear_temp, 0b0111), dxbc::Src::R(i ? linear_temp : temp),
              segment_src);
  }
  a_.OpMov(dxbc::Dest::R(temp, 0b0111), dxbc::Src::R(linear_temp));
  PopSystemTemp(3);
}

void DXBCShaderTranslator::ROVPackFixedFields(u32 temp, xenos::ColorRenderTargetFormat format,
                                              u32 packed_temp, u32 packed_component) {
  const u32 width = interlock_fixed_blend::Is8bpc(format) ? 8 : 10;
  a_.OpIShL(dxbc::Dest::R(temp, 0b1110), dxbc::Src::R(temp),
            dxbc::Src::LU(0, width, width * 2, width * 3));
  a_.OpOr(dxbc::Dest::R(temp, 0b0011), dxbc::Src::R(temp), dxbc::Src::R(temp, 0b1110));
  a_.OpOr(dxbc::Dest::R(packed_temp, 1 << packed_component), dxbc::Src::R(temp, dxbc::Src::kXXXX),
          dxbc::Src::R(temp, dxbc::Src::kYYYY));
}

void DXBCShaderTranslator::ROVPackUnitColor(u32 color_temp, xenos::ColorRenderTargetFormat format,
                                            u32 packed_temp, u32 packed_component) {
  using Format = xenos::ColorRenderTargetFormat;
  switch (format) {
    case Format::k_8_8_8_8:
      ROVFloatToUnorm(color_temp, 8, 8);
      break;
    case Format::k_8_8_8_8_GAMMA:
      // Rounded to 10-bit linear first, then through the curve.
      ROVFloatToUnorm(color_temp, 10, 8);
      ROVLinear10ToGamma8(color_temp);
      break;
    case Format::k_2_10_10_10:
      ROVFloatToUnorm(color_temp, 10, 2);
      break;
    default:
      // AS_10_10_10_10 converts the alpha to 10 bits and stores the top 2.
      ROVFloatToUnorm(color_temp, 10, 10);
      a_.OpUShR(dxbc::Dest::R(color_temp, 0b1000), dxbc::Src::R(color_temp, dxbc::Src::kWWWW),
                dxbc::Src::LU(8));
      break;
  }
  ROVPackFixedFields(color_temp, format, packed_temp, packed_component);
}

void DXBCShaderTranslator::ROVSourceToFixed10(u32 color_temp,
                                              xenos::ColorRenderTargetFormat format) {
  using Format = xenos::ColorRenderTargetFormat;
  switch (format) {
    case Format::k_8_8_8_8:
      ROVFloatToUnorm(color_temp, 8, 8);
      ROVWiden8To10(color_temp, 0b1111);
      break;
    case Format::k_8_8_8_8_GAMMA:
      // Through the stored gamma, then back to linear.
      ROVFloatToUnorm(color_temp, 10, 8);
      ROVLinear10ToGamma8(color_temp);
      ROVGamma8ToLinear10(color_temp);
      ROVWiden8To10(color_temp, 0b1000);
      break;
    case Format::k_2_10_10_10:
      ROVFloatToUnorm(color_temp, 10, 2);
      a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(color_temp, 0b1000),
                dxbc::Src::R(color_temp, dxbc::Src::kWWWW), dxbc::Src::LU(0x155));
      break;
    default:
      // AS_10_10_10_10 keeps the source alpha at 10 bits.
      ROVFloatToUnorm(color_temp, 10, 10);
      break;
  }
}

void DXBCShaderTranslator::ROVUnpackToFixed10(const dxbc::Src& packed,
                                              xenos::ColorRenderTargetFormat format, u32 temp) {
  const bool is_8bpc = interlock_fixed_blend::Is8bpc(format);
  if (is_8bpc) {
    a_.OpUBFE(dxbc::Dest::R(temp), dxbc::Src::LU(8), dxbc::Src::LU(0, 8, 16, 24), packed);
    const bool is_gamma = format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA;
    if (is_gamma) {
      ROVGamma8ToLinear10(temp);
    }
    ROVWiden8To10(temp, is_gamma ? 0b1000 : 0b1111);
  } else {
    a_.OpUBFE(dxbc::Dest::R(temp), dxbc::Src::LU(10, 10, 10, 2), dxbc::Src::LU(0, 10, 20, 30),
              packed);
    a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(temp, 0b1000), dxbc::Src::R(temp, dxbc::Src::kWWWW),
              dxbc::Src::LU(0x155));
  }
}

void DXBCShaderTranslator::ROVPackFixed10(u32 temp, xenos::ColorRenderTargetFormat format,
                                          u32 packed_temp, u32 packed_component) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      a_.OpUShR(dxbc::Dest::R(temp), dxbc::Src::R(temp), dxbc::Src::LU(2));
      break;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      ROVLinear10ToGamma8(temp);
      a_.OpUShR(dxbc::Dest::R(temp, 0b1000), dxbc::Src::R(temp, dxbc::Src::kWWWW),
                dxbc::Src::LU(2));
      break;
    default:
      a_.OpUShR(dxbc::Dest::R(temp, 0b1000), dxbc::Src::R(temp, dxbc::Src::kWWWW),
                dxbc::Src::LU(8));
      break;
  }
  ROVPackFixedFields(temp, format, packed_temp, packed_component);
}

void DXBCShaderTranslator::ROVBlendFactorFixed10(const dxbc::Src& factor, bool is_alpha,
                                                 u32 source_temp, u32 dest_temp, u32 constant_temp,
                                                 u32 factor_temp) {
  using Factor = xenos::BlendFactor;
  dxbc::Dest factor_dest(dxbc::Dest::R(factor_temp, is_alpha ? 0b1000 : 0b0111));
  dxbc::Src max_src(dxbc::Src::LI(1023));
  a_.OpSwitch(factor);
  const std::pair<u32, std::array<Factor, 4>> operands[] = {
      {source_temp,
       {Factor::kSrcColor, Factor::kOneMinusSrcColor, Factor::kSrcAlpha,
        Factor::kOneMinusSrcAlpha}},
      {dest_temp,
       {Factor::kDstColor, Factor::kOneMinusDstColor, Factor::kDstAlpha,
        Factor::kOneMinusDstAlpha}},
      {constant_temp,
       {Factor::kConstantColor, Factor::kOneMinusConstantColor, Factor::kConstantAlpha,
        Factor::kOneMinusConstantAlpha}},
  };
  for (const auto& [operand_temp, factors] : operands) {
    for (u32 i = 0; i < 4; ++i) {
      dxbc::Src operand(
          dxbc::Src::R(operand_temp, i & 2 ? u32{dxbc::Src::kWWWW} : u32{dxbc::Src::kXYZW}));
      a_.OpCase(dxbc::Src::LU(std::to_underlying(factors[i])));
      if (i & 1) {
        a_.OpIAdd(factor_dest, max_src, -operand);
      } else {
        a_.OpMov(factor_dest, operand);
      }
      a_.OpBreak();
    }
  }
  // min(source alpha, 1 - destination alpha), for the alpha too.
  a_.OpCase(dxbc::Src::LU(std::to_underlying(Factor::kSrcAlphaSaturate)));
  a_.OpIAdd(factor_dest, max_src, -dxbc::Src::R(dest_temp, dxbc::Src::kWWWW));
  a_.OpIMin(factor_dest, dxbc::Src::R(source_temp, dxbc::Src::kWWWW), dxbc::Src::R(factor_temp));
  a_.OpBreak();
  a_.OpCase(dxbc::Src::LU(std::to_underlying(Factor::kZero)));
  a_.OpMov(factor_dest, dxbc::Src::LU(0));
  a_.OpBreak();
  // kOne and anything unknown.
  a_.OpDefault();
  a_.OpMov(factor_dest, max_src);
  a_.OpBreak();
  a_.OpEndSwitch();
}

void DXBCShaderTranslator::ROVBlendFixed10(const dxbc::Src& factors_ops, u32 source_temp,
                                           u32 constant_temp, u32 dest_temp) {
  const u32 source_term_temp = PushSystemTemp();
  const u32 dest_term_temp = PushSystemTemp();
  const u32 scratch_temp = PushSystemTemp();
  dxbc::Dest scratch_x_dest(dxbc::Dest::R(scratch_temp, 0b0001));
  dxbc::Src scratch_x_src(dxbc::Src::R(scratch_temp, dxbc::Src::kXXXX));
  for (u32 i = 0; i < 4; ++i) {
    // The bits of the color and the alpha source and destination factors.
    a_.OpUBFE(scratch_x_dest, dxbc::Src::LU(5), dxbc::Src::LU(i * 8), factors_ops);
    ROVBlendFactorFixed10(scratch_x_src, i >= 2, source_temp, dest_temp, constant_temp,
                          i & 1 ? dest_term_temp : source_term_temp);
  }
  // A factor x applies as x + (x >> 9), so 1023 is an exact 1.0.
  for (u32 i = 0; i < 2; ++i) {
    const u32 term_temp = i ? dest_term_temp : source_term_temp;
    a_.OpUShR(dxbc::Dest::R(scratch_temp), dxbc::Src::R(term_temp), dxbc::Src::LU(9));
    a_.OpIAdd(dxbc::Dest::R(scratch_temp), dxbc::Src::R(term_temp), dxbc::Src::R(scratch_temp));
    a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(term_temp),
              dxbc::Src::R(i ? dest_temp : source_temp), dxbc::Src::R(scratch_temp));
  }
  dxbc::Src source_term(dxbc::Src::R(source_term_temp));
  dxbc::Src dest_term(dxbc::Src::R(dest_term_temp));
  const u32 ops_temp = PushSystemTemp();
  a_.OpUBFE(dxbc::Dest::R(ops_temp), dxbc::Src::LU(3), dxbc::Src::LU(5, 5, 5, 21), factors_ops);
  // kAdd and anything unknown. The factors apply before MIN and MAX too.
  const u32 result_temp = PushSystemTemp();
  dxbc::Dest result_dest(dxbc::Dest::R(result_temp));
  dxbc::Src result_src(dxbc::Src::R(result_temp));
  a_.OpIAdd(result_dest, source_term, dest_term);
  const u32 is_op_temp = PushSystemTemp();
  for (xenos::BlendOp op : {xenos::BlendOp::kSubtract, xenos::BlendOp::kRevSubtract,
                            xenos::BlendOp::kMin, xenos::BlendOp::kMax}) {
    dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp));
    if (op == xenos::BlendOp::kSubtract) {
      a_.OpIAdd(scratch_dest, source_term, -dest_term);
    } else if (op == xenos::BlendOp::kRevSubtract) {
      a_.OpIAdd(scratch_dest, dest_term, -source_term);
    } else if (op == xenos::BlendOp::kMin) {
      a_.OpIMin(scratch_dest, source_term, dest_term);
    } else {
      a_.OpIMax(scratch_dest, source_term, dest_term);
    }
    a_.OpIEq(dxbc::Dest::R(is_op_temp), dxbc::Src::R(ops_temp),
             dxbc::Src::LU(std::to_underlying(op)));
    a_.OpMovC(result_dest, dxbc::Src::R(is_op_temp), dxbc::Src::R(scratch_temp), result_src);
  }
  // One shift for the whole sum, then clamped to 10 bits.
  a_.OpIShR(result_dest, result_src, dxbc::Src::LU(10));
  a_.OpIMax(result_dest, result_src, dxbc::Src::LI(0));
  a_.OpIMin(dxbc::Dest::R(dest_temp), result_src, dxbc::Src::LI(1023));
  PopSystemTemp(6);
}

void DXBCShaderTranslator::ROVHandleColorBlendFactorCases(u32 src_temp, u32 dst_temp,
                                                          u32 factor_temp) {
  dxbc::Dest factor_dest(dxbc::Dest::R(factor_temp, 0b0111));
  dxbc::Src one_src(dxbc::Src::LF(1.0f));

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOne)));
  a_.OpMov(factor_dest, one_src);
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcColor)));
  if (factor_temp != src_temp) {
    a_.OpMov(factor_dest, dxbc::Src::R(src_temp));
  }
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusSrcColor)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(src_temp));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcAlpha)));
  a_.OpMov(factor_dest, dxbc::Src::R(src_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusSrcAlpha)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(src_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kDstColor)));
  if (factor_temp != dst_temp) {
    a_.OpMov(factor_dest, dxbc::Src::R(dst_temp));
  }
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusDstColor)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(dst_temp));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kDstAlpha)));
  a_.OpMov(factor_dest, dxbc::Src::R(dst_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusDstAlpha)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(dst_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kConstantColor)));
  a_.OpMov(factor_dest,
           LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                              offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kXYZW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusConstantColor)));
  a_.OpAdd(factor_dest, one_src,
           -LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                               offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kXYZW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kConstantAlpha)));
  a_.OpMov(factor_dest,
           LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                              offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusConstantAlpha)));
  a_.OpAdd(factor_dest, one_src,
           -LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                               offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcAlphaSaturate)));
  a_.OpAdd(dxbc::Dest::R(factor_temp, 0b0001), one_src, -dxbc::Src::R(dst_temp, dxbc::Src::kWWWW));
  a_.OpMin(factor_dest, dxbc::Src::R(src_temp, dxbc::Src::kWWWW),
           dxbc::Src::R(factor_temp, dxbc::Src::kXXXX));
  a_.OpBreak();

  a_.OpDefault();
  a_.OpMov(factor_dest, dxbc::Src::LF(0.0f));
  a_.OpBreak();
}

void DXBCShaderTranslator::ROVHandleAlphaBlendFactorCases(u32 src_temp, u32 dst_temp,
                                                          u32 factor_temp, u32 factor_component) {
  dxbc::Dest factor_dest(dxbc::Dest::R(factor_temp, 1 << factor_component));
  dxbc::Src one_src(dxbc::Src::LF(1.0f));

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOne)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcAlphaSaturate)));
  a_.OpMov(factor_dest, one_src);
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kSrcAlpha)));
  if (factor_temp != src_temp || factor_component != 3) {
    a_.OpMov(factor_dest, dxbc::Src::R(src_temp, dxbc::Src::kWWWW));
  }
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusSrcColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusSrcAlpha)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(src_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kDstColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kDstAlpha)));
  if (factor_temp != dst_temp || factor_component != 3) {
    a_.OpMov(factor_dest, dxbc::Src::R(dst_temp, dxbc::Src::kWWWW));
  }
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusDstColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusDstAlpha)));
  a_.OpAdd(factor_dest, one_src, -dxbc::Src::R(dst_temp, dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kConstantColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kConstantAlpha)));
  a_.OpMov(factor_dest,
           LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                              offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusConstantColor)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BlendFactor::kOneMinusConstantAlpha)));
  a_.OpAdd(factor_dest, one_src,
           -LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                               offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kWWWW));
  a_.OpBreak();

  a_.OpDefault();
  a_.OpMov(factor_dest, dxbc::Src::LF(0.0f));
  a_.OpBreak();
}

void DXBCShaderTranslator::ReplaceNaNWithInfinity(u32 color_temp, const dxbc::Src* condition) {
  const u32 nan_temp = PushSystemTemp();
  const u32 infinity_temp = PushSystemTemp();
  const dxbc::Src color_src(dxbc::Src::R(color_temp));
  // ne is unordered, so it is true for NaN.
  a_.OpNE(dxbc::Dest::R(nan_temp), color_src, color_src);
  if (condition) {
    a_.OpMovC(dxbc::Dest::R(nan_temp), *condition, dxbc::Src::R(nan_temp), dxbc::Src::LU(0));
  }
  // The sign is the console's only with its arithmetic. Otherwise all NaNs are like those that the
  // console generates, which are negative.
  if (RoundsTowardZero()) {
    a_.OpAnd(dxbc::Dest::R(infinity_temp), color_src, dxbc::Src::LU(0xFF800000));
  } else {
    a_.OpMov(dxbc::Dest::R(infinity_temp), dxbc::Src::LU(0xFF800000));
  }
  a_.OpMovC(dxbc::Dest::R(color_temp), dxbc::Src::R(nan_temp), dxbc::Src::R(infinity_temp),
            color_src);
  PopSystemTemp(2);
}

void DXBCShaderTranslator::ConvertHostRenderTargetColor(u32 color_temp, u32 rt_index) {
  const dxbc::Src packed_max(LoadSystemConstant(
      SystemConstants::Index::kColorConversion,
      offsetof(SystemConstants, color_conversion) + sizeof(u32) * rt_index, dxbc::Src::kXXXX));
  const u32 max_temp = PushSystemTemp();
  const u32 scale_temp = PushSystemTemp();
  const dxbc::Dest scale_dest(dxbc::Dest::R(scale_temp));
  const dxbc::Src max_src(dxbc::Src::R(max_temp));
  a_.OpIf(true, packed_max);
  a_.OpAnd(dxbc::Dest::R(max_temp, 0b0001), packed_max,
           dxbc::Src::LU(host_render_target_color::kFloat16));
  a_.OpIf(true, dxbc::Src::R(max_temp, dxbc::Src::kXXXX));
  Float32ToF16(color_temp, color_temp, 0b1111, float16::kIeeeMax);
  a_.OpF16ToF32(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp));
  a_.OpElse();
  // RGB in bits 0:15, alpha in bits 16:31.
  a_.OpUBFE(dxbc::Dest::R(max_temp), dxbc::Src::LU(16), dxbc::Src::LU(0, 0, 0, 16), packed_max);
  FloatToUnorm(color_temp, max_src);
  a_.OpUToF(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp));
  // The host converts the value times the reciprocal back to the same one.
  a_.OpIEq(scale_dest, max_src, dxbc::Src::LU(255));
  a_.OpIEq(dxbc::Dest::R(max_temp), max_src, dxbc::Src::LU(1023));
  a_.OpMovC(dxbc::Dest::R(max_temp), max_src, dxbc::Src::LF(1.0f / 1023.0f),
            dxbc::Src::LF(1.0f / 3.0f));
  a_.OpMovC(scale_dest, dxbc::Src::R(scale_temp), dxbc::Src::LF(1.0f / 255.0f), max_src);
  a_.OpMul(dxbc::Dest::R(color_temp), dxbc::Src::R(color_temp), dxbc::Src::R(scale_temp));
  a_.OpEndIf();
  a_.OpEndIf();
  PopSystemTemp(2);
}

void DXBCShaderTranslator::ConvertHostRenderTargetFloat16Bits(u32 color_temp, u32 rt_index) {
  const u32 mask_temp = PushSystemTemp();
  const dxbc::Dest color_dest(dxbc::Dest::R(color_temp));
  const dxbc::Src color_src(dxbc::Src::R(color_temp));
  a_.OpAnd(dxbc::Dest::R(mask_temp, 0b0001),
           LoadSystemConstant(SystemConstants::Index::kColorFloat16Bits,
                              offsetof(SystemConstants, color_float16_bits), dxbc::Src::kXXXX),
           dxbc::Src::LU(u32{1} << rt_index));
  a_.OpIf(true, dxbc::Src::R(mask_temp, dxbc::Src::kXXXX));
  Float32ToF16(color_temp, color_temp, 0b1111,
               float16_extended_range_render_targets_ ? float16::kExtendedMax : float16::kIeeeMax);
  a_.OpUToF(color_dest, color_src);
  a_.OpMul(color_dest, color_src, dxbc::Src::LF(float16_bits::kUnorm16Scale));
  a_.OpEndIf();
  PopSystemTemp();
}

void DXBCShaderTranslator::CompletePixelShaderWriteToRTVs() {
  u32 shader_writes_color_targets = GetCurrentShader().GetWritesColorTargets();
  if (!shader_writes_color_targets) {
    return;
  }

  u32 gamma_temp = PushSystemTemp();
  for (u32 i = 0; i < 4; ++i) {
    if (!(shader_writes_color_targets & (1 << i))) {
      continue;
    }
    u32 system_temp_color = system_temps_color_[i];
    const dxbc::Src color_exp_bias(LoadSystemConstant(
        SystemConstants::Index::kColorExpBias,
        offsetof(SystemConstants, color_exp_bias) + sizeof(f32) * i, dxbc::Src::kXXXX));
    const bool convert_fixed16 = options_.host_render_target_exact_color && options_.fixed16_s5_10;
    const dxbc::Src gamma_temp_x_src(dxbc::Src::R(gamma_temp, dxbc::Src::kXXXX));
    if (options_.host_render_target_exact_color) {
      // NaN is 0 in float16.
      a_.OpAnd(dxbc::Dest::R(gamma_temp, 0b0001),
               LoadSystemConstant(SystemConstants::Index::kColorConversion,
                                  offsetof(SystemConstants, color_conversion) + sizeof(u32) * i,
                                  dxbc::Src::kXXXX),
               dxbc::Src::LU(~host_render_target_color::kFloat16));
      ReplaceNaNWithInfinity(system_temp_color, &gamma_temp_x_src);
    }
    if (options_.fixed16_remap_per_channel) {
      if (i == 0 && IsRT0DualSourceBlendOutput()) {
        // Only needed with the color remapped, while the alpha may not be. The guest scale is the
        // exponent bias without the remap of the color.
        a_.OpMul(dxbc::Dest::R(gamma_temp, 0b0001), color_exp_bias,
                 dxbc::Src::LF(fixed16::GetHostRemapUndo(options_.fixed16_s5_10)));
        a_.OpMul(dxbc::Dest::O(1), dxbc::Src::R(system_temp_color),
                 dxbc::Src::R(gamma_temp, dxbc::Src::kXXXX));
      }
    }
    if (convert_fixed16) {
      // The scale is the exact power of 2 times 1024.
      a_.OpAnd(dxbc::Dest::R(gamma_temp, 0b0001),
               LoadSystemConstant(SystemConstants::Index::kColorConversion,
                                  offsetof(SystemConstants, color_conversion) + sizeof(u32) * i,
                                  dxbc::Src::kXXXX),
               dxbc::Src::LU(host_render_target_color::kFixed16));
      a_.OpIf(true, gamma_temp_x_src);
      a_.OpMul(dxbc::Dest::R(gamma_temp, 0b0001), color_exp_bias,
               dxbc::Src::LF(host_render_target_color::kFixed16Scale));
      a_.OpMAd(dxbc::Dest::R(system_temp_color), dxbc::Src::R(system_temp_color), gamma_temp_x_src,
               dxbc::Src::LF(0.5f));
      a_.OpRoundNI(dxbc::Dest::R(system_temp_color), dxbc::Src::R(system_temp_color));
      a_.OpMul(dxbc::Dest::R(system_temp_color), dxbc::Src::R(system_temp_color),
               dxbc::Src::LF(1.0f / host_render_target_color::kFixed16Scale));
      a_.OpElse();
    }
    if (options_.fixed16_remap_per_channel) {
      a_.OpMul(dxbc::Dest::R(system_temp_color, 0b0111), dxbc::Src::R(system_temp_color),
               color_exp_bias);
      a_.OpMul(dxbc::Dest::R(system_temp_color, 0b1000),
               dxbc::Src::R(system_temp_color, dxbc::Src::kWWWW),
               LoadSystemConstant(SystemConstants::Index::kColorAlphaExpBias,
                                  offsetof(SystemConstants, color_alpha_exp_bias) + sizeof(f32) * i,
                                  dxbc::Src::kXXXX));
    } else {
      a_.OpMul(dxbc::Dest::R(system_temp_color), dxbc::Src::R(system_temp_color), color_exp_bias);
    }
    if (options_.host_render_target_exact_color) {
      ConvertHostRenderTargetColor(system_temp_color, i);
    }
    if (convert_fixed16) {
      a_.OpEndIf();
    }
    if (gamma_render_target_as_unorm8_) {
      a_.OpAnd(dxbc::Dest::R(gamma_temp, 0b0001), LoadFlagsSystemConstant(),
               dxbc::Src::LU(kSysFlagConvertColor0ToGamma << i));
      a_.OpIf(true, dxbc::Src::R(gamma_temp, dxbc::Src::kXXXX));
      a_.OpMov(dxbc::Dest::R(system_temp_color, 0b0111), dxbc::Src::R(system_temp_color), true);
      for (u32 j = 0; j < 3; ++j) {
        PreSaturatedLinearToPWLGamma(a_, system_temp_color, j, system_temp_color, j, gamma_temp, 0,
                                     gamma_temp, 1);
      }
      a_.OpEndIf();
    }
    if (i == 0 && IsRT0DualSourceBlendOutput() && !options_.fixed16_remap_per_channel) {
      // The blend factors take the source without the 16-bit fixed remap in the exponent bias.
      a_.OpMul(dxbc::Dest::O(1), dxbc::Src::R(system_temp_color),
               dxbc::Src::LF(fixed16::GetHostRemapUndo(options_.fixed16_s5_10)));
    }
    const Modification::PixelShaderRTVModification pixel_modification =
        GetDXBCShaderModification().pixel_rtv;
    const bool premultiply_color = (pixel_modification.premultiply_color_by_source_alpha >> i) & 1;
    const bool premultiply_alpha = (pixel_modification.premultiply_alpha_by_source_alpha >> i) & 1;
    dxbc::Src source_alpha = dxbc::Src::R(system_temp_color, dxbc::Src::kWWWW);
    if ((premultiply_color || premultiply_alpha) &&
        ((pixel_modification.premultiply_source_alpha_fixed16_scaled >> i) & 1)) {
      // The guest factor is the alpha before the 16-bit fixed remap.
      a_.OpMul(dxbc::Dest::R(gamma_temp, 0b0001), source_alpha,
               dxbc::Src::LF(fixed16::GetHostRemapUndo(options_.fixed16_s5_10)));
      source_alpha = dxbc::Src::R(gamma_temp, dxbc::Src::kXXXX);
    }
    if (premultiply_color) {
      a_.OpMul(dxbc::Dest::R(system_temp_color, 0b0111), dxbc::Src::R(system_temp_color),
               source_alpha);
    }
    if (premultiply_alpha) {
      a_.OpMul(dxbc::Dest::R(system_temp_color, 0b1000),
               dxbc::Src::R(system_temp_color, dxbc::Src::kWWWW), source_alpha);
    }
    if (options_.float16_render_target_bits) {
      ConvertHostRenderTargetFloat16Bits(system_temp_color, i);
    }
    a_.OpMov(dxbc::Dest::O(i), dxbc::Src::R(system_temp_color));
  }
  PopSystemTemp();
}

void DXBCShaderTranslator::CompletePixelShaderDSVDepthTo24Bit() {
  bool shader_writes_depth = GetCurrentShader().IsDepthWritten();

  if (!IsDSVWritingFloat24Depth()) {
    if (shader_writes_depth) {
      // Float24 oDepth is scaled 0...1 to host 0...0.5, viewport scaling skips oDepth.
      a_.OpAnd(dxbc::Dest::R(system_temp_depth_stencil_, 0b0010), LoadFlagsSystemConstant(),
               dxbc::Src::LU(kSysFlagDepthFloat24));
      a_.OpIf(true, dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kYYYY));
      a_.OpMul(dxbc::Dest::R(system_temp_depth_stencil_, 0b0001),
               dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kXXXX), dxbc::Src::LF(0.5f));
      a_.OpEndIf();
      a_.OpMov(dxbc::Dest::ODepth(), dxbc::Src::R(system_temp_depth_stencil_, dxbc::Src::kXXXX));
    }
    return;
  }

  u32 temp;
  if (shader_writes_depth) {
    temp = system_temp_depth_stencil_;
  } else {
    // Remap the sample depth from host 0...0.5 back to 0...1 and saturate it for the conversion.
    temp = PushSystemTemp();
    in_position_used_ |= 0b0100;
    a_.OpMul(dxbc::Dest::R(temp, 0b0001), dxbc::Src::V1D(in_reg_ps_position_, dxbc::Src::kZZZZ),
             dxbc::Src::LF(2.0f), true);
  }

  dxbc::Dest temp_x_dest(dxbc::Dest::R(temp, 0b0001));
  dxbc::Src temp_x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));
  dxbc::Dest temp_y_dest(dxbc::Dest::R(temp, 0b0010));
  dxbc::Src temp_y_src(dxbc::Src::R(temp, dxbc::Src::kYYYY));

  if (GetDXBCShaderModification().pixel.depth_stencil_mode ==
      Modification::DepthStencilMode::kFloat24Truncating) {
    // 20e4 loses 3 mantissa bits at exponent -14 or above, up to 23 at -34, anything lower is 0.
    dxbc::Dest truncate_dest(shader_writes_depth ? dxbc::Dest::ODepth() : dxbc::Dest::ODepthLE());
    a_.OpUGE(temp_y_dest, temp_x_src, dxbc::Src::LU(0x2E800000));
    a_.OpIf(true, temp_y_src);
    {
      a_.OpUBFE(temp_y_dest, dxbc::Src::LU(8), dxbc::Src::LU(23), temp_x_src);
      a_.OpIAdd(temp_y_dest, dxbc::Src::LI(116), -temp_y_src);
      a_.OpIMax(temp_y_dest, temp_y_src, dxbc::Src::LI(3));
      a_.OpBFI(temp_x_dest, temp_y_src, dxbc::Src::LU(0), dxbc::Src::LU(0), temp_x_src);
      a_.OpMul(truncate_dest, temp_x_src, dxbc::Src::LF(0.5f));
    }
    a_.OpElse();
    a_.OpMov(truncate_dest, dxbc::Src::LF(0.0f));
    a_.OpEndIf();
  } else {
    PreClampedDepthTo20e4(a_, temp, 0, temp, 0, temp, 1, true, false);
    Depth20e4To32(a_, dxbc::Dest::ODepth(), temp, 0, 0, temp, 0, temp, 1, true);
  }

  if (!shader_writes_depth) {
    PopSystemTemp();
  }
}

void DXBCShaderTranslator::CompletePixelShaderAlphaToMaskSample(
    bool initialize, u32 sample_index, f32 threshold_base, dxbc::Src threshold_offset,
    f32 threshold_offset_scale, u32 coverage_temp, u32 coverage_temp_component, u32 temp,
    u32 temp_component) {
  dxbc::Dest temp_dest(dxbc::Dest::R(temp, 1 << temp_component));
  dxbc::Src temp_src(dxbc::Src::R(temp).Select(temp_component));
  a_.OpMAd(temp_dest, threshold_offset, dxbc::Src::LF(-threshold_offset_scale),
           dxbc::Src::LF(threshold_base));
  // A NaN alpha counts as not covered.
  a_.OpGE(temp_dest, dxbc::Src::R(system_temps_color_[0], dxbc::Src::kWWWW), temp_src);
  dxbc::Dest coverage_dest(dxbc::Dest::R(coverage_temp, 1 << coverage_temp_component));
  dxbc::Src coverage_src(dxbc::Src::R(coverage_temp).Select(coverage_temp_component));
  if (edram_rov_used_) {
    REX_ASSERT(coverage_temp != temp || coverage_temp_component != temp_component);
    // A failed alpha test clears both the coverage and the deferred depth/stencil write bits.
    a_.OpOr(temp_dest, temp_src, dxbc::Src::LU(~(static_cast<u32>(0b00010001) << sample_index)));
    a_.OpAnd(coverage_dest, coverage_src, temp_src);
  } else {
    if (initialize) {
      REX_ASSERT(coverage_temp != temp || coverage_temp_component != temp_component);
      a_.OpAnd(coverage_dest, temp_src, dxbc::Src::LU(static_cast<u32>(1) << sample_index));
    } else {
      a_.OpAnd(temp_dest, temp_src, dxbc::Src::LU(static_cast<u32>(1) << sample_index));
      a_.OpOr(coverage_dest, coverage_src, temp_src);
    }
  }
}

void DXBCShaderTranslator::CompletePixelShaderAlphaToMask() {
  if (!GetCurrentShader().IsColorTargetWritten(0) || IsForceEarlyDepthStencilGlobalFlagEnabled()) {
    return;
  }

  if (!edram_rov_used_) {
    a_.OpMov(dxbc::Dest::OMask(), dxbc::Src::LU(UINT32_MAX));
  }

  dxbc::Src alpha_to_mask_constant_src(LoadSystemConstant(SystemConstants::Index::kAlphaToMask,
                                                          offsetof(SystemConstants, alpha_to_mask),
                                                          dxbc::Src::kXXXX));
  a_.OpIf(true, alpha_to_mask_constant_src);

  u32 temp = PushSystemTemp();
  dxbc::Dest temp_x_dest(dxbc::Dest::R(temp, 0b0001));
  dxbc::Src temp_x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));

  in_position_used_ |= 0b0011;
  a_.OpFToU(dxbc::Dest::R(temp, 0b0011), dxbc::Src::V1D(in_reg_ps_position_));
  // Every host pixel of a guest pixel takes that guest pixel's offset, other than in draws at 1x.
  if (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1) {
    bool scale_temp_pushed;
    dxbc::Src scale_src(SelectResolutionScaleNative(
        dxbc::Src::LU(1), dxbc::Src::LU(draw_resolution_scale_x_, draw_resolution_scale_y_, 1, 1),
        scale_temp_pushed));
    a_.OpUDiv(dxbc::Dest::R(temp, 0b0011), dxbc::Dest::Null(), dxbc::Src::R(temp), scale_src);
    if (scale_temp_pushed) {
      PopSystemTemp();
    }
  }
  // The offset index in the quad is (x & 1) | ((y & 1) << 1).
  a_.OpAnd(temp_x_dest, temp_x_src, dxbc::Src::LU(1));
  a_.OpBFI(temp_x_dest, dxbc::Src::LU(1), dxbc::Src::LU(1), dxbc::Src::R(temp, dxbc::Src::kYYYY),
           temp_x_src);
  a_.OpIShL(temp_x_dest, temp_x_src, dxbc::Src::LU(1));
  a_.OpUBFE(temp_x_dest, dxbc::Src::LU(2), temp_x_src, alpha_to_mask_constant_src);
  a_.OpUToF(temp_x_dest, temp_x_src);

  u32 coverage_temp = edram_rov_used_ ? system_temp_rov_params_ : temp;
  u32 coverage_temp_component = edram_rov_used_ ? 0 : 2;

  // Always 0 without ROV, where the modification field holds a DepthStencilMode.
  const u32 sample_count = GetROVSampleCount();
  if (!sample_count) {
    a_.OpIf(true,
            LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                               offsetof(SystemConstants, sample_count_log2), dxbc::Src::kYYYY));
    a_.OpIf(true,
            LoadSystemConstant(SystemConstants::Index::kSampleCountLog2,
                               offsetof(SystemConstants, sample_count_log2), dxbc::Src::kXXXX));
  }
  if (!sample_count || sample_count == 4) {
    // Check sample 0 first, CompletePixelShaderAlphaToMaskSample initializes the result with it.
    // The thresholds rise in guest sample order. Without ROV, host samples 1 and 2 are swapped.
    const u32 sample_1 = edram_rov_used_ ? 1 : 2;
    CompletePixelShaderAlphaToMaskSample(true, 0, 0.25f, temp_x_src, 1.0f / 16.0f, coverage_temp,
                                         coverage_temp_component, temp, 1);
    CompletePixelShaderAlphaToMaskSample(false, sample_1, 0.5f, temp_x_src, 1.0f / 16.0f,
                                         coverage_temp, coverage_temp_component, temp, 1);
    CompletePixelShaderAlphaToMaskSample(false, 3 - sample_1, 0.75f, temp_x_src, 1.0f / 16.0f,
                                         coverage_temp, coverage_temp_component, temp, 1);
    CompletePixelShaderAlphaToMaskSample(false, 3, 1.0f, temp_x_src, 1.0f / 16.0f, coverage_temp,
                                         coverage_temp_component, temp, 1);
  }
  if (!sample_count) {
    a_.OpElse();
  }
  if (!sample_count || sample_count == 2) {
    // Without ROV, native 2x maps top to 1 and bottom to 0, 2x as 4x maps top to 0, bottom to 3.
    CompletePixelShaderAlphaToMaskSample(true, (!edram_rov_used_ && msaa_2x_supported_) ? 1 : 0,
                                         0.5f, temp_x_src, 1.0f / 8.0f, coverage_temp,
                                         coverage_temp_component, temp, 1);
    CompletePixelShaderAlphaToMaskSample(false, edram_rov_used_ ? 1 : (msaa_2x_supported_ ? 0 : 3),
                                         1.0f, temp_x_src, 1.0f / 8.0f, coverage_temp,
                                         coverage_temp_component, temp, 1);
  }
  if (!sample_count) {
    a_.OpEndIf();
    a_.OpElse();
  }
  if (!sample_count || sample_count == 1) {
    CompletePixelShaderAlphaToMaskSample(true, 0, 1.0f, temp_x_src, 1.0f / 4.0f, coverage_temp,
                                         coverage_temp_component, temp, 1);
  }
  if (!sample_count) {
    a_.OpEndIf();
  }

  if (edram_rov_used_) {
    // The mask covers bits 0:3 and 4:7 as stencil may need writing for samples removed in 0:3.
    a_.OpAnd(temp_x_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(0b11111111));
    a_.OpRetC(false, temp_x_src);
  } else {
    dxbc::Src coverage_src(dxbc::Src::R(coverage_temp, coverage_temp_component));
    a_.OpDiscard(false, coverage_src);
    a_.OpMov(dxbc::Dest::OMask(), coverage_src);
  }

  PopSystemTemp();

  a_.OpEndIf();
}

void DXBCShaderTranslator::CompletePixelShaderWriteToROV() {
  u32 temp = PushSystemTemp();
  dxbc::Dest temp_x_dest(dxbc::Dest::R(temp, 0b0001));
  dxbc::Src temp_x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));
  dxbc::Dest temp_y_dest(dxbc::Dest::R(temp, 0b0010));
  dxbc::Src temp_y_src(dxbc::Src::R(temp, dxbc::Src::kYYYY));
  dxbc::Dest temp_z_dest(dxbc::Dest::R(temp, 0b0100));
  dxbc::Src temp_z_src(dxbc::Src::R(temp, dxbc::Src::kZZZZ));
  dxbc::Dest temp_w_dest(dxbc::Dest::R(temp, 0b1000));
  dxbc::Src temp_w_src(dxbc::Src::R(temp, dxbc::Src::kWWWW));

  u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
  const u32 sample_count = GetROVSampleCount();
  const u32 sample_loop_count = sample_count ? sample_count : 4;

  if (IsROVDepthStencilEarly()) {
    for (u32 i = 0; i < sample_loop_count; ++i) {
      a_.OpAnd(temp_x_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
               dxbc::Src::LU(1 << (4 + i)));
      a_.OpIf(true, temp_x_src);
      {
        if (uav_index_edram_ == kBindingIndexUnallocated) {
          uav_index_edram_ = uav_count_++;
        }
        a_.OpStoreUAVTyped(dxbc::Dest::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM)),
                           dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), 1,
                           dxbc::Src::R(system_temp_depth_stencil_).Select(i));
      }
      a_.OpEndIf();
      // Samples are at +0, +(80*scale_x), +1 and +(80*scale_x+1).
      if (i + 1 < sample_loop_count) {
        a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                  dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                  dxbc::Src::LI((i & 1) ? -static_cast<i32>(tile_width) + 2 - static_cast<i32>(i)
                                        : static_cast<i32>(tile_width)));
      }
    }
  } else if (IsROVDepthStencilUsed()) {
    ROVDepthStencilTest();
  }

  if (!is_depth_only_pixel_shader_) {
    a_.OpAnd(temp_x_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
             dxbc::Src::LU(0b1111));
    a_.OpRetC(false, temp_x_src);
  }

  u32 shader_writes_color_targets = GetCurrentShader().GetWritesColorTargets();
  u32 edram_size_32bpp_samples = (xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y_) *
                                 tile_width * xenos::kEDRAMTileCount;
  for (u32 i = 0; i < 4; ++i) {
    if (!(shader_writes_color_targets & (1 << i))) {
      continue;
    }

    // Even render targets use XY and odd ones use ZW.
    dxbc::Src keep_mask_src(LoadSystemConstant(
        SystemConstants::Index::kEDRAMRTKeepMask,
        offsetof(SystemConstants, edram_rt_keep_mask) + sizeof(u32) * 2 * i, 0b0100));

    a_.OpAnd(temp_x_dest, keep_mask_src.SelectFromSwizzled(0), keep_mask_src.SelectFromSwizzled(1));
    a_.OpNot(temp_x_dest, temp_x_src);
    a_.OpMovC(temp_x_dest, temp_x_src, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
              dxbc::Src::LU(0));
    a_.OpAnd(temp_x_dest, temp_x_src, dxbc::Src::LU(1 << (8 + i)));
    a_.OpIf(true, temp_x_src);

    dxbc::Src rt_format_flags_src(LoadSystemConstant(
        SystemConstants::Index::kEDRAMRTFormatFlags,
        offsetof(SystemConstants, edram_rt_format_flags) + sizeof(u32) * i, dxbc::Src::kXXXX));

    // A format known at translation has its flags tested here instead of in the shader.
    const std::optional<xenos::ColorRenderTargetFormat> rt_format = GetROVColorFormat(i);
    const u32 rt_format_flags =
        rt_format ? RenderTargetCache::AddPSIColorFormatFlags(*rt_format) : 0;

    constexpr u32 kFixedPointFlags = RenderTargetCache::kPSIColorFormatFlagFixedPointColor |
                                     RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha;
    if (!rt_format) {
      a_.OpAnd(temp_x_dest, rt_format_flags_src, dxbc::Src::LU(kFixedPointFlags));
      ReplaceNaNWithInfinity(system_temps_color_[i], &temp_x_src);
    } else if (rt_format_flags & kFixedPointFlags) {
      ReplaceNaNWithInfinity(system_temps_color_[i], nullptr);
    }
    a_.OpMul(dxbc::Dest::R(system_temps_color_[i]), dxbc::Src::R(system_temps_color_[i]),
             LoadSystemConstant(SystemConstants::Index::kColorExpBias,
                                offsetof(SystemConstants, color_exp_bias) + sizeof(f32) * i,
                                dxbc::Src::kXXXX));

    const bool rt_64bpp = (rt_format_flags & RenderTargetCache::kPSIColorFormatFlag64bpp) != 0;
    // Tests a format flag into flag_dest in the shader.
    auto test_format_flag = [&](const dxbc::Dest& flag_dest, u32 flag) {
      if (!rt_format) {
        a_.OpAnd(flag_dest, rt_format_flags_src, dxbc::Src::LU(flag));
      }
    };
    // Returns whether to emit a block for a set format flag, opening it with an if in the shader.
    auto begin_format_flag = [&](const dxbc::Src& flag_src, u32 flag) {
      if (rt_format) {
        return (rt_format_flags & flag) != 0;
      }
      a_.OpIf(true, flag_src);
      return true;
    };
    auto end_format_flag = [&]() {
      if (!rt_format) {
        a_.OpEndIf();
      }
    };

    if (rt_format) {
      a_.OpMov(
          dxbc::Dest::R(system_temp_rov_params_, 0b0010),
          dxbc::Src::R(system_temp_rov_params_, rt_64bpp ? dxbc::Src::kWWWW : dxbc::Src::kZZZZ));
    } else {
      a_.OpAnd(dxbc::Dest::R(system_temp_rov_params_, 0b0010), rt_format_flags_src,
               dxbc::Src::LU(RenderTargetCache::kPSIColorFormatFlag64bpp));
      a_.OpMovC(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kWWWW),
                dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kZZZZ));
    }
    a_.OpIAdd(
        dxbc::Dest::R(system_temp_rov_params_, 0b0010),
        dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
        LoadSystemConstant(SystemConstants::Index::kEDRAMRTBaseDwordsScaled,
                           offsetof(SystemConstants, edram_rt_base_dwords_scaled) + sizeof(u32) * i,
                           dxbc::Src::kXXXX));
    a_.OpUDiv(dxbc::Dest::Null(), dxbc::Dest::R(system_temp_rov_params_, 0b0010),
              dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
              dxbc::Src::LU(edram_size_32bpp_samples));

    dxbc::Src rt_blend_factors_ops_src(LoadSystemConstant(
        SystemConstants::Index::kEDRAMRTBlendFactorsOps,
        offsetof(SystemConstants, edram_rt_blend_factors_ops) + sizeof(u32) * i, dxbc::Src::kXXXX));
    dxbc::Src rt_clamp_vec_src(LoadSystemConstant(
        SystemConstants::Index::kEDRAMRTClamp,
        offsetof(SystemConstants, edram_rt_clamp) + sizeof(f32) * 4 * i, dxbc::Src::kXYZW));
    // The formats blended in 10-bit integers, tested in the shader if the format isn't known.
    const bool fixed10_possible = IsROVFixed10BlendPossible(i);
    u32 is_fixed10_temp = UINT32_MAX;
    if (fixed10_possible && !rt_format) {
      is_fixed10_temp = PushSystemTemp();
      const auto flags_of = [](xenos::ColorRenderTargetFormat format) {
        return RenderTargetCache::AddPSIColorFormatFlags(format);
      };
      a_.OpIEq(
          dxbc::Dest::R(is_fixed10_temp), rt_format_flags_src,
          dxbc::Src::LU(flags_of(xenos::ColorRenderTargetFormat::k_8_8_8_8),
                        flags_of(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA),
                        flags_of(xenos::ColorRenderTargetFormat::k_2_10_10_10),
                        flags_of(xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10)));
      a_.OpOr(dxbc::Dest::R(is_fixed10_temp, 0b0011), dxbc::Src::R(is_fixed10_temp),
              dxbc::Src::R(is_fixed10_temp, 0b1110));
      a_.OpOr(dxbc::Dest::R(is_fixed10_temp, 0b0001),
              dxbc::Src::R(is_fixed10_temp, dxbc::Src::kXXXX),
              dxbc::Src::R(is_fixed10_temp, dxbc::Src::kYYYY));
    }
    // Emits the integer or the float variant, both under an if when the format isn't known.
    const auto emit_fixed10_or_float = [&](auto&& emit_fixed10, auto&& emit_float) {
      if (!fixed10_possible) {
        emit_float();
        return;
      }
      if (rt_format) {
        emit_fixed10();
        return;
      }
      a_.OpIf(true, dxbc::Src::R(is_fixed10_temp, dxbc::Src::kXXXX));
      emit_fixed10();
      a_.OpElse();
      emit_float();
      a_.OpEndIf();
    };
    u32 blend_constant_fixed10_temp = UINT32_MAX;
    // Without blending, the color is packed once for all samples.
    const bool no_blend = IsROVNoBlend();
    if (fixed10_possible && !no_blend) {
      blend_constant_fixed10_temp = PushSystemTemp();
    }
    if (!no_blend) {
      a_.OpIEq(temp_x_dest, rt_blend_factors_ops_src,
               dxbc::Src::LU(draw_state::kBlendControlNoBlend));
      a_.OpIf(true, temp_x_src);
    }
    emit_fixed10_or_float(
        [&]() {
          ROVFixed10FormatCases(i, [&](xenos::ColorRenderTargetFormat format) {
            ROVPackUnitColor(system_temps_color_[i], format, temp, 0);
          });
          a_.OpMov(temp_y_dest, dxbc::Src::LU(0));
        },
        [&]() {
          a_.OpMax(dxbc::Dest::R(system_temps_color_[i]), dxbc::Src::R(system_temps_color_[i]),
                   rt_clamp_vec_src.Swizzle(0b01000000));
          a_.OpMin(dxbc::Dest::R(system_temps_color_[i]), dxbc::Src::R(system_temps_color_[i]),
                   rt_clamp_vec_src.Swizzle(0b11101010));
          ROVPackPreClampedColor(i, system_temps_color_[i], temp, 0, temp, 2, temp, 3);
        });
    if (!no_blend) {
      a_.OpElse();
      const auto convert_fixed10_source = [&]() {
        a_.OpMov(
            dxbc::Dest::R(blend_constant_fixed10_temp),
            LoadSystemConstant(SystemConstants::Index::kEDRAMBlendConstant,
                               offsetof(SystemConstants, edram_blend_constant), dxbc::Src::kXYZW));
        ROVFloatToUnorm(blend_constant_fixed10_temp, 10, 10);
        ROVFixed10FormatCases(i, [&](xenos::ColorRenderTargetFormat format) {
          ROVSourceToFixed10(system_temps_color_[i], format);
        });
      };
      emit_fixed10_or_float(convert_fixed10_source, [&]() {
        test_format_flag(temp_x_dest, RenderTargetCache::kPSIColorFormatFlagFixedPointColor);
        if (begin_format_flag(temp_x_src, RenderTargetCache::kPSIColorFormatFlagFixedPointColor)) {
          a_.OpMax(dxbc::Dest::R(system_temps_color_[i], 0b0111),
                   dxbc::Src::R(system_temps_color_[i]), rt_clamp_vec_src.Select(0));
          a_.OpMin(dxbc::Dest::R(system_temps_color_[i], 0b0111),
                   dxbc::Src::R(system_temps_color_[i]), rt_clamp_vec_src.Select(2));
          end_format_flag();
        }

        test_format_flag(temp_x_dest, RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha);
        if (begin_format_flag(temp_x_src, RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha)) {
          a_.OpMax(dxbc::Dest::R(system_temps_color_[i], 0b1000),
                   dxbc::Src::R(system_temps_color_[i], dxbc::Src::kWWWW),
                   rt_clamp_vec_src.Select(1));
          a_.OpMin(dxbc::Dest::R(system_temps_color_[i], 0b1000),
                   dxbc::Src::R(system_temps_color_[i], dxbc::Src::kWWWW),
                   rt_clamp_vec_src.Select(3));
          end_format_flag();
        }
      });
      a_.OpMov(dxbc::Dest::R(temp, 0b0011), dxbc::Src::LU(0));
      a_.OpEndIf();
    }

    for (u32 j = 0; j < sample_loop_count; ++j) {
      a_.OpAnd(temp_z_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
               dxbc::Src::LU(1 << j));

      a_.OpIf(true, temp_z_src);

      a_.OpOr(temp_z_dest, keep_mask_src.SelectFromSwizzled(0),
              keep_mask_src.SelectFromSwizzled(1));
      if (!no_blend) {
        a_.OpMovC(temp_z_dest, temp_z_src, dxbc::Src::LU(0), rt_blend_factors_ops_src);
        a_.OpINE(temp_z_dest, temp_z_src, dxbc::Src::LU(draw_state::kBlendControlNoBlend));
      }
      a_.OpIf(true, temp_z_src);
      {
        if (uav_index_edram_ == kBindingIndexUnallocated) {
          uav_index_edram_ = uav_count_++;
        }
        a_.OpLdUAVTyped(temp_z_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), 1,
                        dxbc::Src::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM),
                                     dxbc::Src::kXXXX));
        test_format_flag(temp_w_dest, RenderTargetCache::kPSIColorFormatFlag64bpp);
        if (!rt_format) {
          a_.OpIf(true, temp_w_src);
        }
        if (!rt_format || rt_64bpp) {
          a_.OpIAdd(temp_w_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                    dxbc::Src::LU(1));
          if (uav_index_edram_ == kBindingIndexUnallocated) {
            uav_index_edram_ = uav_count_++;
          }
          a_.OpLdUAVTyped(temp_w_dest, temp_w_src, 1,
                          dxbc::Src::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM),
                                       dxbc::Src::kXXXX));
        }
        if (!rt_format) {
          a_.OpElse();
        }
        if (!rt_format || !rt_64bpp) {
          a_.OpMov(temp_w_dest, dxbc::Src::LU(0));
        }
        end_format_flag();

        u32 color_temp = PushSystemTemp();
        dxbc::Dest color_temp_rgb_dest(dxbc::Dest::R(color_temp, 0b0111));
        dxbc::Dest color_temp_a_dest(dxbc::Dest::R(color_temp, 0b1000));
        dxbc::Src color_temp_src(dxbc::Src::R(color_temp));
        dxbc::Src color_temp_a_src(dxbc::Src::R(color_temp, dxbc::Src::kWWWW));

        if (!no_blend) {
          a_.OpINE(dxbc::Dest::R(color_temp, 0b0001), rt_blend_factors_ops_src,
                   dxbc::Src::LU(draw_state::kBlendControlNoBlend));
          a_.OpIf(true, dxbc::Src::R(color_temp, dxbc::Src::kXXXX));
          const auto blend_fixed10 = [&]() {
            ROVFixed10FormatCases(i, [&](xenos::ColorRenderTargetFormat format) {
              ROVUnpackToFixed10(temp_z_src, format, color_temp);
            });
            ROVBlendFixed10(rt_blend_factors_ops_src, system_temps_color_[i],
                            blend_constant_fixed10_temp, color_temp);
            ROVFixed10FormatCases(i, [&](xenos::ColorRenderTargetFormat format) {
              ROVPackFixed10(color_temp, format, temp, 0);
            });
            a_.OpMov(temp_y_dest, dxbc::Src::LU(0));
          };
          emit_fixed10_or_float(blend_fixed10, [&]() {
            ROVUnpackColor(i, temp, 2, color_temp, temp, 0, temp, 1);

            // The factors apply to MIN and MAX as well.
            {
              u32 blend_src_temp = PushSystemTemp();
              dxbc::Dest blend_src_temp_rgb_dest(dxbc::Dest::R(blend_src_temp, 0b0111));
              dxbc::Src blend_src_temp_src(dxbc::Src::R(blend_src_temp));

              a_.OpAnd(temp_x_dest, rt_blend_factors_ops_src, dxbc::Src::LU((1 << 5) - 1));
              a_.OpIf(true, temp_x_src);
              {
                a_.OpSwitch(temp_x_src);
                ROVHandleColorBlendFactorCases(system_temps_color_[i], color_temp, blend_src_temp);
                a_.OpEndSwitch();
                test_format_flag(temp_x_dest,
                                 RenderTargetCache::kPSIColorFormatFlagFixedPointColor);
                if (begin_format_flag(temp_x_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointColor)) {
                  a_.OpMax(blend_src_temp_rgb_dest, blend_src_temp_src, rt_clamp_vec_src.Select(0));
                  a_.OpMin(blend_src_temp_rgb_dest, blend_src_temp_src, rt_clamp_vec_src.Select(2));
                  end_format_flag();
                }
                a_.OpMul(blend_src_temp_rgb_dest, dxbc::Src::R(system_temps_color_[i]),
                         blend_src_temp_src);
                if (begin_format_flag(temp_x_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointColor)) {
                  a_.OpMax(blend_src_temp_rgb_dest, blend_src_temp_src, rt_clamp_vec_src.Select(0));
                  a_.OpMin(blend_src_temp_rgb_dest, blend_src_temp_src, rt_clamp_vec_src.Select(2));
                  end_format_flag();
                }
                // The host replaces the operations above REV_SUBTRACT with ADD, so only
                // REV_SUBTRACT has bit 2 set.
                a_.OpAnd(temp_x_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << (5 + 2)));
                a_.OpMovC(blend_src_temp_rgb_dest, temp_x_src, -blend_src_temp_src,
                          blend_src_temp_src);
              }
              a_.OpElse();
              { a_.OpMov(blend_src_temp_rgb_dest, dxbc::Src::LF(0.0f)); }
              a_.OpEndIf();

              a_.OpUBFE(temp_x_dest, dxbc::Src::LU(5), dxbc::Src::LU(8), rt_blend_factors_ops_src);
              a_.OpIf(true, temp_x_src);
              {
                u32 blend_dest_factor_temp = PushSystemTemp();
                dxbc::Src blend_dest_factor_temp_src(dxbc::Src::R(blend_dest_factor_temp));
                a_.OpSwitch(temp_x_src);
                ROVHandleColorBlendFactorCases(system_temps_color_[i], color_temp,
                                               blend_dest_factor_temp);
                a_.OpEndSwitch();
                test_format_flag(temp_x_dest,
                                 RenderTargetCache::kPSIColorFormatFlagFixedPointColor);
                if (begin_format_flag(temp_x_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointColor)) {
                  a_.OpMax(dxbc::Dest::R(blend_dest_factor_temp, 0b0111),
                           blend_dest_factor_temp_src, rt_clamp_vec_src.Select(0));
                  a_.OpMin(dxbc::Dest::R(blend_dest_factor_temp, 0b0111),
                           blend_dest_factor_temp_src, rt_clamp_vec_src.Select(2));
                  end_format_flag();
                }
                a_.OpMul(color_temp_rgb_dest, color_temp_src, blend_dest_factor_temp_src);
                PopSystemTemp();
                if (begin_format_flag(temp_x_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointColor)) {
                  a_.OpMax(color_temp_rgb_dest, color_temp_src, rt_clamp_vec_src.Select(0));
                  a_.OpMin(color_temp_rgb_dest, color_temp_src, rt_clamp_vec_src.Select(2));
                  end_format_flag();
                }
              }
              a_.OpElse();
              { a_.OpMov(color_temp_rgb_dest, dxbc::Src::LF(0.0f)); }
              a_.OpEndIf();

              // Bit 1 of the operation is set for MIN and MAX, bit 0 then selects MAX.
              a_.OpAnd(temp_x_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << (5 + 1)));
              a_.OpIf(false, temp_x_src);
              {
                a_.OpAnd(temp_x_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << 5));
                a_.OpMovC(temp_x_dest, temp_x_src, dxbc::Src::LF(-1.0f), dxbc::Src::LF(1.0f));
                a_.OpMAd(color_temp_rgb_dest, color_temp_src, temp_x_src, blend_src_temp_src);
              }
              a_.OpElse();
              {
                a_.OpAnd(temp_x_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << 5));
                a_.OpIf(true, temp_x_src);
                { a_.OpMax(color_temp_rgb_dest, blend_src_temp_src, color_temp_src); }
                a_.OpElse();
                { a_.OpMin(color_temp_rgb_dest, blend_src_temp_src, color_temp_src); }
                a_.OpEndIf();
              }
              a_.OpEndIf();

              PopSystemTemp();

              a_.OpMax(color_temp_rgb_dest, color_temp_src, rt_clamp_vec_src.Select(0));
              a_.OpMin(color_temp_rgb_dest, color_temp_src, rt_clamp_vec_src.Select(2));
            }

            {
              a_.OpUBFE(temp_x_dest, dxbc::Src::LU(5), dxbc::Src::LU(16), rt_blend_factors_ops_src);
              a_.OpIf(true, temp_x_src);
              {
                a_.OpSwitch(temp_x_src);
                ROVHandleAlphaBlendFactorCases(system_temps_color_[i], color_temp, temp, 0);
                a_.OpEndSwitch();
                test_format_flag(temp_y_dest,
                                 RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha);
                if (begin_format_flag(temp_y_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha)) {
                  a_.OpMax(temp_x_dest, temp_x_src, rt_clamp_vec_src.Select(1));
                  a_.OpMin(temp_x_dest, temp_x_src, rt_clamp_vec_src.Select(3));
                  end_format_flag();
                }
                a_.OpMul(temp_x_dest, dxbc::Src::R(system_temps_color_[i], dxbc::Src::kWWWW),
                         temp_x_src);
                if (begin_format_flag(temp_y_src,
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha)) {
                  a_.OpMax(temp_x_dest, temp_x_src, rt_clamp_vec_src.Select(1));
                  a_.OpMin(temp_x_dest, temp_x_src, rt_clamp_vec_src.Select(3));
                  end_format_flag();
                }
                a_.OpAnd(temp_y_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << (21 + 2)));
                a_.OpMovC(temp_x_dest, temp_y_src, -temp_x_src, temp_x_src);
              }
              a_.OpElse();
              { a_.OpMov(temp_x_dest, dxbc::Src::LF(0.0f)); }
              a_.OpEndIf();

              a_.OpUBFE(temp_y_dest, dxbc::Src::LU(5), dxbc::Src::LU(24), rt_blend_factors_ops_src);
              a_.OpIf(true, temp_y_src);
              {
                a_.OpSwitch(temp_y_src);
                ROVHandleAlphaBlendFactorCases(system_temps_color_[i], color_temp, temp, 1);
                a_.OpEndSwitch();
                u32 alpha_is_fixed_temp = PushSystemTemp();
                test_format_flag(dxbc::Dest::R(alpha_is_fixed_temp, 0b0001),
                                 RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha);
                if (begin_format_flag(dxbc::Src::R(alpha_is_fixed_temp, dxbc::Src::kXXXX),
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha)) {
                  a_.OpMax(temp_y_dest, temp_y_src, rt_clamp_vec_src.Select(1));
                  a_.OpMin(temp_y_dest, temp_y_src, rt_clamp_vec_src.Select(3));
                  end_format_flag();
                }
                a_.OpMul(color_temp_a_dest, color_temp_a_src, temp_y_src);
                const bool alpha_clamped =
                    begin_format_flag(dxbc::Src::R(alpha_is_fixed_temp, dxbc::Src::kXXXX),
                                      RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha);
                PopSystemTemp();
                if (alpha_clamped) {
                  a_.OpMax(color_temp_a_dest, color_temp_a_src, rt_clamp_vec_src.Select(1));
                  a_.OpMin(color_temp_a_dest, color_temp_a_src, rt_clamp_vec_src.Select(3));
                  end_format_flag();
                }
              }
              a_.OpElse();
              { a_.OpMov(color_temp_a_dest, dxbc::Src::LF(0.0f)); }
              a_.OpEndIf();

              a_.OpAnd(temp_y_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << (21 + 1)));
              a_.OpIf(false, temp_y_src);
              {
                a_.OpAnd(temp_y_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << 21));
                a_.OpMovC(temp_y_dest, temp_y_src, dxbc::Src::LF(-1.0f), dxbc::Src::LF(1.0f));
                a_.OpMAd(color_temp_a_dest, color_temp_a_src, temp_y_src, temp_x_src);
              }
              a_.OpElse();
              {
                a_.OpAnd(temp_y_dest, rt_blend_factors_ops_src, dxbc::Src::LU(1 << 21));
                a_.OpIf(true, temp_y_src);
                { a_.OpMax(color_temp_a_dest, temp_x_src, color_temp_a_src); }
                a_.OpElse();
                { a_.OpMin(color_temp_a_dest, temp_x_src, color_temp_a_src); }
                a_.OpEndIf();
              }
              a_.OpEndIf();

              a_.OpMax(color_temp_a_dest, color_temp_a_src, rt_clamp_vec_src.Select(1));
              a_.OpMin(color_temp_a_dest, color_temp_a_src, rt_clamp_vec_src.Select(3));
            }

            u32 color_pack_temp = PushSystemTemp();
            ROVPackPreClampedColor(i, color_temp, temp, 0, color_pack_temp, 0, color_pack_temp, 1);
            PopSystemTemp();
          });
          a_.OpEndIf();
        }

        a_.OpAnd(dxbc::Dest::R(temp, 0b1100), dxbc::Src::R(temp),
                 keep_mask_src.SwizzleSwizzled(0b0100 << 4));
        a_.OpNot(dxbc::Dest::R(color_temp, 0b0011), keep_mask_src);
        PopSystemTemp();
        a_.OpAnd(dxbc::Dest::R(temp, 0b0011), dxbc::Src::R(temp), dxbc::Src::R(color_temp));
        a_.OpOr(dxbc::Dest::R(temp, 0b0011), dxbc::Src::R(temp), dxbc::Src::R(temp, 0b1110));
      }
      a_.OpEndIf();

      if (uav_index_edram_ == kBindingIndexUnallocated) {
        uav_index_edram_ = uav_count_++;
      }
      a_.OpStoreUAVTyped(dxbc::Dest::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM)),
                         dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), 1, temp_x_src);
      test_format_flag(temp_z_dest, RenderTargetCache::kPSIColorFormatFlag64bpp);
      if (begin_format_flag(temp_z_src, RenderTargetCache::kPSIColorFormatFlag64bpp)) {
        // temp.x must be preserved since packing is done once for all samples when not blending.
        a_.OpIAdd(temp_z_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                  dxbc::Src::LU(1));
        if (uav_index_edram_ == kBindingIndexUnallocated) {
          uav_index_edram_ = uav_count_++;
        }
        a_.OpStoreUAVTyped(dxbc::Dest::U(uav_index_edram_, std::to_underlying(UAVRegister::kEDRAM)),
                           temp_z_src, 1, temp_y_src);
        end_format_flag();
      }

      a_.OpEndIf();

      // Samples are at +0, +(80*scale_x), +dwpp and +(80*scale_x+dwpp).
      if (j + 1 < sample_loop_count) {
        if ((j & 1) && rt_format) {
          a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                    dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                    dxbc::Src::LI(-static_cast<i32>(tile_width) +
                                  (rt_64bpp ? 2 : 1) * (2 - static_cast<i32>(j))));
        } else if (j & 1) {
          a_.OpAnd(temp_z_dest, rt_format_flags_src,
                   dxbc::Src::LU(RenderTargetCache::kPSIColorFormatFlag64bpp));
          a_.OpMovC(temp_z_dest, temp_z_src,
                    dxbc::Src::LI(-static_cast<i32>(tile_width) + 2 * (2 - static_cast<i32>(j))),
                    dxbc::Src::LI(-static_cast<i32>(tile_width) + (2 - static_cast<i32>(j))));
          a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                    dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY), temp_z_src);
        } else {
          a_.OpIAdd(dxbc::Dest::R(system_temp_rov_params_, 0b0010),
                    dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kYYYY),
                    dxbc::Src::LU(tile_width));
        }
      }
    }

    if (blend_constant_fixed10_temp != UINT32_MAX) {
      PopSystemTemp();
    }
    if (is_fixed10_temp != UINT32_MAX) {
      PopSystemTemp();
    }
    a_.OpEndIf();
  }

  PopSystemTemp();

  if (IsROVZpdCounterUsed()) {
    ROVAddZpdSamples();
  }
}

void DXBCShaderTranslator::ROVAddZpdSamples() {
  REX_ASSERT(IsROVZpdCounterUsed());
  const u32 temp = PushSystemTemp();
  const dxbc::Dest samples_dest(dxbc::Dest::R(temp, 0b0001));
  const dxbc::Src samples_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));
  const dxbc::Dest address_dest(dxbc::Dest::R(temp, 0b0010));
  const dxbc::Src address_src(dxbc::Src::R(temp, dxbc::Src::kYYYY));
  const dxbc::Src counter_index_src(LoadSystemConstant(SystemConstants::Index::kZpdCounterIndex,
                                                       offsetof(SystemConstants, zpd_counter_index),
                                                       dxbc::Src::kXXXX));

  // Bits 0:3 are the samples that passed, 4:7 the deferred depth and stencil writes.
  a_.OpAnd(samples_dest, dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX),
           dxbc::Src::LU(0b1111));
  a_.OpCountBits(samples_dest, samples_src);
  a_.OpINE(address_dest, counter_index_src, dxbc::Src::LU(zpd_interlock_counter::kNoSlot));
  a_.OpMovC(address_dest, address_src, samples_src, dxbc::Src::LU(0));
  a_.OpIf(true, address_src);

  // The copy of the pixel's position in a 4x4 tile.
  in_position_used_ |= 0b0011;
  a_.OpFToU(dxbc::Dest::R(temp, 0b0110), dxbc::Src::V1D(in_reg_ps_position_, 0b00010000));
  a_.OpAnd(address_dest, address_src, dxbc::Src::LU(3));
  a_.OpBFI(address_dest, dxbc::Src::LU(2), dxbc::Src::LU(2), dxbc::Src::R(temp, dxbc::Src::kZZZZ),
           address_src);
  a_.OpUMAd(address_dest, counter_index_src, dxbc::Src::LU(zpd_interlock_counter::kCopies),
            address_src);
  a_.OpUMul(dxbc::Dest::Null(), address_dest, address_src,
            dxbc::Src::LU(zpd_interlock_counter::kCopyStrideBytes));

  if (uav_index_zpd_counter_ == kBindingIndexUnallocated) {
    uav_index_zpd_counter_ = uav_count_++;
  }
  a_.OpAtomicIAdd(
      dxbc::Dest::U(uav_index_zpd_counter_, std::to_underlying(UAVRegister::kZpdCounter), 0),
      address_src, 0b0001, samples_src);
  a_.OpEndIf();
  PopSystemTemp();
}

void DXBCShaderTranslator::CompletePixelShader() {
  if (is_depth_only_pixel_shader_) {
    if (edram_rov_used_) {
      CompletePixelShaderWriteToROV();
    } else if (IsDSVWritingFloat24Depth()) {
      CompletePixelShaderDSVDepthTo24Bit();
    }
    return;
  }

  if (GetCurrentShader().IsColorTargetWritten(0) && !IsForceEarlyDepthStencilGlobalFlagEnabled()) {
    if (edram_rov_used_) {
      u32 rt_0_written_temp = PushSystemTemp();
      a_.OpAnd(dxbc::Dest::R(rt_0_written_temp, 0b0001),
               dxbc::Src::R(system_temp_rov_params_, dxbc::Src::kXXXX), dxbc::Src::LU(1 << 8));
      a_.OpIf(true, dxbc::Src::R(rt_0_written_temp, dxbc::Src::kXXXX));
      PopSystemTemp();
    }

    u32 alpha_test_temp = PushSystemTemp();
    dxbc::Dest alpha_test_mask_dest(dxbc::Dest::R(alpha_test_temp, 0b0001));
    dxbc::Src alpha_test_mask_src(dxbc::Src::R(alpha_test_temp, dxbc::Src::kXXXX));
    dxbc::Dest alpha_test_op_dest(dxbc::Dest::R(alpha_test_temp, 0b0010));
    dxbc::Src alpha_test_op_src(dxbc::Src::R(alpha_test_temp, dxbc::Src::kYYYY));
    dxbc::Dest alpha_test_fuzzy_diff_dest(dxbc::Dest::R(alpha_test_temp, 0b0100));
    dxbc::Src alpha_test_fuzzy_diff_src(dxbc::Src::R(alpha_test_temp, dxbc::Src::kZZZZ));
    a_.OpUBFE(alpha_test_mask_dest, dxbc::Src::LU(3), dxbc::Src::LU(kSysFlagAlphaPassIfLessShift),
              LoadFlagsSystemConstant());
    a_.OpINE(alpha_test_op_dest, alpha_test_mask_src,
             dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kAlways)));
    a_.OpIf(true, alpha_test_op_src);
    {
      dxbc::Src alpha_src(dxbc::Src::R(system_temps_color_[0], dxbc::Src::kWWWW));
      dxbc::Src alpha_test_reference_src(
          LoadSystemConstant(SystemConstants::Index::kAlphaTestReference,
                             offsetof(SystemConstants, alpha_test_reference), dxbc::Src::kXXXX));
      if (options_.fuzzy_alpha_epsilon) {
        dxbc::Src fuzzy_epsilon = dxbc::Src::LF(1e-3f);
        // Not equal must be true for NaN, unlike less or greater.
        a_.OpIEq(alpha_test_op_dest, alpha_test_mask_src,
                 dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kNotEqual)));
        a_.OpIf(true, alpha_test_op_src);
        a_.OpAdd(alpha_test_fuzzy_diff_dest, alpha_src, -alpha_test_reference_src);
        a_.OpLT(alpha_test_mask_dest, alpha_test_fuzzy_diff_src.Abs(), fuzzy_epsilon);
        a_.OpNot(alpha_test_mask_dest, alpha_test_mask_src);
        a_.OpElse();
        a_.OpAdd(alpha_test_fuzzy_diff_dest, alpha_src, -fuzzy_epsilon);
        a_.OpLT(alpha_test_op_dest, alpha_test_fuzzy_diff_src, alpha_test_reference_src);
        a_.OpOr(alpha_test_op_dest, alpha_test_op_src, dxbc::Src::LU(~static_cast<u32>(1 << 0)));
        a_.OpAnd(alpha_test_mask_dest, alpha_test_mask_src, alpha_test_op_src);
        a_.OpAdd(alpha_test_fuzzy_diff_dest, alpha_src, -alpha_test_reference_src);
        a_.OpLT(alpha_test_op_dest, alpha_test_fuzzy_diff_src.Abs(), fuzzy_epsilon);
        a_.OpOr(alpha_test_op_dest, alpha_test_op_src, dxbc::Src::LU(~static_cast<u32>(1 << 1)));
        a_.OpAnd(alpha_test_mask_dest, alpha_test_mask_src, alpha_test_op_src);
        a_.OpAdd(alpha_test_fuzzy_diff_dest, alpha_src, fuzzy_epsilon);
        a_.OpLT(alpha_test_op_dest, alpha_test_reference_src, alpha_test_fuzzy_diff_src);
        a_.OpOr(alpha_test_op_dest, alpha_test_op_src, dxbc::Src::LU(~static_cast<u32>(1 << 2)));
        a_.OpAnd(alpha_test_mask_dest, alpha_test_mask_src, alpha_test_op_src);
        a_.OpEndIf();
      } else {
        // As SPIRVShaderTranslator::AlphaTest.
        const u32 bits_temp = PushSystemTemp();
        const auto bits_dest = [&](u32 i) { return dxbc::Dest::R(bits_temp, 1 << i); };
        const auto bits_src = [&](u32 i) { return dxbc::Src::R(bits_temp).Select(i); };
        a_.OpAnd(bits_dest(0), alpha_src, dxbc::Src::LU(0x7FFFFFFF));
        a_.OpAnd(bits_dest(1), alpha_test_reference_src, dxbc::Src::LU(0x7FFFFFFF));
        // X - whether a NaN is compared.
        a_.OpUMax(bits_dest(2), bits_src(0), bits_src(1));
        a_.OpOr(bits_dest(1), bits_src(0), bits_src(1));
        a_.OpULT(bits_dest(0), dxbc::Src::LU(0x7F800000), bits_src(2));
        // Y - whether the alpha is equal.
        a_.OpIEq(bits_dest(1), bits_src(1), dxbc::Src::LU(0));
        a_.OpIEq(bits_dest(2), alpha_src, alpha_test_reference_src);
        a_.OpOr(bits_dest(1), bits_src(1), bits_src(2));
        // Z - whether the alpha is less if not equal.
        a_.OpAnd(bits_dest(2), alpha_src, alpha_test_reference_src);
        a_.OpILT(bits_dest(2), bits_src(2), dxbc::Src::LI(0));
        a_.OpILT(bits_dest(3), alpha_src, alpha_test_reference_src);
        a_.OpOr(bits_dest(2), bits_src(2), bits_src(3));
        a_.OpMovC(bits_dest(2), bits_src(2), dxbc::Src::LU(0b001), dxbc::Src::LU(0b100));
        a_.OpMovC(bits_dest(1), bits_src(1), dxbc::Src::LU(0b010), bits_src(2));
        a_.OpAnd(bits_dest(1), bits_src(1), alpha_test_mask_src);
        a_.OpIEq(alpha_test_mask_dest, alpha_test_mask_src,
                 dxbc::Src::LU(std::to_underlying(xenos::CompareFunction::kNotEqual)));
        a_.OpMovC(alpha_test_mask_dest, bits_src(0), alpha_test_mask_src, bits_src(1));
        PopSystemTemp();
      }
      if (edram_rov_used_) {
        a_.OpRetC(false, alpha_test_mask_src);
      } else {
        a_.OpDiscard(false, alpha_test_mask_src);
      }
    }
    a_.OpEndIf();
    PopSystemTemp();

    CompletePixelShaderAlphaToMask();

    if (edram_rov_used_) {
      a_.OpEndIf();
    }
  }

  if (edram_rov_used_) {
    CompletePixelShaderWriteToROV();
  } else {
    CompletePixelShaderWriteToRTVs();
    CompletePixelShaderDSVDepthTo24Bit();
  }
}

void DXBCShaderTranslator::Float32ToF16(u32 dest_temp, u32 src_temp, u32 components,
                                        std::optional<f32> max_value) {
  const u32 abs_temp = PushSystemTemp();
  const u32 sign_temp = PushSystemTemp();
  const u32 half_temp = PushSystemTemp();
  const u32 mask_temp = PushSystemTemp();
  const dxbc::Dest abs_dest(dxbc::Dest::R(abs_temp, components));
  const dxbc::Dest sign_dest(dxbc::Dest::R(sign_temp, components));
  const dxbc::Dest half_dest(dxbc::Dest::R(half_temp, components));
  const dxbc::Dest mask_dest(dxbc::Dest::R(mask_temp, components));
  const dxbc::Src abs_src(dxbc::Src::R(abs_temp));
  const dxbc::Src sign_src(dxbc::Src::R(sign_temp));
  const dxbc::Src half_src(dxbc::Src::R(half_temp));
  const dxbc::Src mask_src(dxbc::Src::R(mask_temp));
  dxbc::Src value_src(dxbc::Src::R(src_temp));
  if (max_value) {
    // ne is unordered, so it is true for NaN.
    a_.OpNE(mask_dest, value_src, value_src);
    a_.OpMovC(sign_dest, mask_src, dxbc::Src::LU(0), value_src);
    value_src = sign_src;
  }
  a_.OpAnd(abs_dest, value_src, dxbc::Src::LU(0x7FFFFFFF));
  a_.OpUShR(sign_dest, value_src, dxbc::Src::LU(16));
  if (max_value) {
    a_.OpMin(abs_dest, abs_src, dxbc::Src::LF(*max_value));
  }
  // From 2^-14, the exponent bias goes from 127 to 15 and 13 bits are rounded away.
  a_.OpUBFE(half_dest, dxbc::Src::LU(1), dxbc::Src::LU(13), abs_src);
  a_.OpIAdd(half_dest, half_src, abs_src);
  a_.OpIAdd(half_dest, half_src, dxbc::Src::LI(0xFFF - 0x38000000));
  a_.OpUShR(half_dest, half_src, dxbc::Src::LU(13));
  if (!max_value) {
    a_.OpUMin(half_dest, half_src, dxbc::Src::LU(float16::kExponentMask));
    a_.OpULT(mask_dest, dxbc::Src::LU(0x7F800000), abs_src);
    a_.OpMovC(half_dest, mask_src, dxbc::Src::LU(0x7E00), half_src);
  }
  a_.OpULT(mask_dest, abs_src, dxbc::Src::LU(0x38800000));
  // Below, the last bit is 2^-24 in a denormal float16, as in a float32 from 0.5.
  a_.OpAdd(abs_dest, abs_src, dxbc::Src::LF(0.5f));
  a_.OpIAdd(abs_dest, abs_src, dxbc::Src::LI(-0x3F000000));
  a_.OpMovC(half_dest, mask_src, abs_src, half_src);
  a_.OpBFI(dxbc::Dest::R(dest_temp, components), dxbc::Src::LU(15), dxbc::Src::LU(0), half_src,
           sign_src);
  PopSystemTemp(4);
}

void DXBCShaderTranslator::F16ExtendedRangeToFloat32(u32 dest_temp, u32 src_temp, u32 components) {
  u32 value_temp = PushSystemTemp();
  u32 mask_temp = PushSystemTemp();
  dxbc::Dest value_dest(dxbc::Dest::R(value_temp, components));
  dxbc::Src value_src(dxbc::Src::R(value_temp));
  dxbc::Dest mask_dest(dxbc::Dest::R(mask_temp, components));
  dxbc::Src mask_src(dxbc::Src::R(mask_temp));
  // Exponent 31 is finite. Move it down one exponent to convert, then double.
  a_.OpAnd(mask_dest, dxbc::Src::R(src_temp), dxbc::Src::LU(float16::kExponentMask));
  a_.OpIEq(mask_dest, mask_src, dxbc::Src::LU(float16::kExponentMask));
  a_.OpIAdd(value_dest, dxbc::Src::R(src_temp),
            dxbc::Src::LI(-static_cast<i32>(float16::kExponentOne)));
  a_.OpMovC(value_dest, mask_src, value_src, dxbc::Src::R(src_temp));
  a_.OpF16ToF32(value_dest, value_src);
  a_.OpMovC(mask_dest, mask_src, dxbc::Src::LF(2.0f), dxbc::Src::LF(1.0f));
  a_.OpMul(dxbc::Dest::R(dest_temp, components), value_src, mask_src);
  PopSystemTemp(2);
}

void DXBCShaderTranslator::PreClampedFloat32To7e3(dxbc::Assembler& a, u32 f10_temp,
                                                  u32 f10_temp_component, u32 f32_temp,
                                                  u32 f32_temp_component, u32 scratch_temp,
                                                  u32 temp_temp_component) {
  REX_ASSERT(scratch_temp != f10_temp || temp_temp_component != f10_temp_component);
  REX_ASSERT(scratch_temp != f32_temp || temp_temp_component != f32_temp_component);
  // Source and destination may be the same.
  dxbc::Dest f10_dest(dxbc::Dest::R(f10_temp, 1 << f10_temp_component));
  dxbc::Src f10_src(dxbc::Src::R(f10_temp).Select(f10_temp_component));
  dxbc::Src f32_src(dxbc::Src::R(f32_temp).Select(f32_temp_component));
  dxbc::Dest temp_dest(dxbc::Dest::R(scratch_temp, 1 << temp_temp_component));
  dxbc::Src temp_src(dxbc::Src::R(scratch_temp).Select(temp_temp_component));

  // The color must be clamped to [0, 31.875].

  a.OpULT(temp_dest, f32_src, dxbc::Src::LU(0x3E800000));
  a.OpIf(true, temp_src);
  {
    a.OpUShR(temp_dest, f32_src, dxbc::Src::LU(23));
    a.OpIAdd(temp_dest, dxbc::Src::LI(125), -temp_src);
    // DXBC shifts use the lower 5 bits of the amount, so clamp it to avoid overflow.
    a.OpUMin(temp_dest, temp_src, dxbc::Src::LU(24));
    a.OpBFI(f10_dest, dxbc::Src::LU(9), dxbc::Src::LU(23), dxbc::Src::LU(1), f32_src);
    a.OpUShR(f10_dest, f10_src, temp_src);
  }
  a.OpElse();
  { a.OpIAdd(f10_dest, f32_src, dxbc::Src::LU(0xC2000000u)); }
  a.OpEndIf();
  a.OpUBFE(temp_dest, dxbc::Src::LU(1), dxbc::Src::LU(16), f10_src);
  a.OpIAdd(f10_dest, f10_src, dxbc::Src::LU(0x7FFF));
  a.OpIAdd(f10_dest, f10_src, temp_src);
  a.OpUBFE(f10_dest, dxbc::Src::LU(10), dxbc::Src::LU(16), f10_src);
}

void DXBCShaderTranslator::UnclampedFloat32To7e3(dxbc::Assembler& a, u32 f10_temp,
                                                 u32 f10_temp_component, u32 f32_temp,
                                                 u32 f32_temp_component, u32 temp_temp,
                                                 u32 temp_temp_component) {
  // Source and destination may be the same, clamp to the destination and use it as the source.
  a.OpMax(dxbc::Dest::R(f10_temp, 1 << f10_temp_component),
          dxbc::Src::R(f32_temp).Select(f32_temp_component), dxbc::Src::LF(0.0f));
  a.OpMin(dxbc::Dest::R(f10_temp, 1 << f10_temp_component),
          dxbc::Src::R(f10_temp).Select(f10_temp_component), dxbc::Src::LF(31.875f));
  PreClampedFloat32To7e3(a, f10_temp, f10_temp_component, f10_temp, f10_temp_component, temp_temp,
                         temp_temp_component);
}

void DXBCShaderTranslator::Float7e3To32(dxbc::Assembler& a, const dxbc::Dest& f32, u32 f10_temp,
                                        u32 f10_temp_component, u32 f10_shift, u32 temp1_temp,
                                        u32 temp1_temp_component, u32 temp2_temp,
                                        u32 temp2_temp_component) {
  REX_ASSERT(f10_shift <= (32 - 10));
  REX_ASSERT(temp1_temp != temp2_temp || temp1_temp_component != temp2_temp_component);
  // Source may be the same as temp1 or temp2.
  dxbc::Dest exponent_dest(dxbc::Dest::R(temp1_temp, 1 << temp1_temp_component));
  dxbc::Src exponent_src(dxbc::Src::R(temp1_temp).Select(temp1_temp_component));
  dxbc::Dest mantissa_dest(dxbc::Dest::R(temp2_temp, 1 << temp2_temp_component));
  dxbc::Src mantissa_src(dxbc::Src::R(temp2_temp).Select(temp2_temp_component));

  if (!(f10_temp == temp1_temp && f10_temp_component == temp1_temp_component)) {
    // Unpack the exponent and the mantissa in the order that does not overwrite the source.
    a.OpUBFE(exponent_dest, dxbc::Src::LU(3), dxbc::Src::LU(f10_shift + 7),
             dxbc::Src::R(f10_temp).Select(f10_temp_component));
  }
  a.OpUBFE(mantissa_dest, dxbc::Src::LU(7), dxbc::Src::LU(f10_shift),
           dxbc::Src::R(f10_temp).Select(f10_temp_component));
  if (f10_temp == temp1_temp && f10_temp_component == temp1_temp_component) {
    a.OpUBFE(exponent_dest, dxbc::Src::LU(3), dxbc::Src::LU(f10_shift + 7),
             dxbc::Src::R(f10_temp).Select(f10_temp_component));
  }
  a.OpIf(false, exponent_src);
  {
    a.OpIf(true, mantissa_src);
    {
      // firstbithigh(x) is 31 - firstbit_hi(x) for non zero x and -1 for zero in DXBC.
      a.OpFirstBitHi(exponent_dest, mantissa_src);
      a.OpIAdd(exponent_dest, exponent_src, dxbc::Src::LI(7 - 31));
      a.OpIShL(mantissa_dest, mantissa_src, exponent_src);
      a.OpIAdd(exponent_dest, dxbc::Src::LI(1), -exponent_src);
    }
    a.OpElse();
    { a.OpMov(exponent_dest, dxbc::Src::LI(-124)); }
    a.OpEndIf();
  }
  a.OpEndIf();
  a.OpIMAd(exponent_dest, exponent_src, dxbc::Src::LI(1 << 23), dxbc::Src::LI(124 << 23));
  a.OpBFI(f32, dxbc::Src::LU(7), dxbc::Src::LU(23 - 7), mantissa_src, exponent_src);
}

void DXBCShaderTranslator::PreClampedDepthTo20e4(
    dxbc::Assembler& a, u32 f24_temp, u32 f24_temp_component, u32 f32_temp, u32 f32_temp_component,
    u32 temp_temp, u32 temp_temp_component, bool round_to_nearest_even, bool remap_from_0_to_0_5) {
  REX_ASSERT(temp_temp != f24_temp || temp_temp_component != f24_temp_component);
  REX_ASSERT(temp_temp != f32_temp || temp_temp_component != f32_temp_component);
  // Source and destination may be the same.
  dxbc::Dest f24_dest(dxbc::Dest::R(f24_temp, 1 << f24_temp_component));
  dxbc::Src f24_src(dxbc::Src::R(f24_temp).Select(f24_temp_component));
  dxbc::Src f32_src(dxbc::Src::R(f32_temp).Select(f32_temp_component));
  dxbc::Dest temp_dest(dxbc::Dest::R(temp_temp, 1 << temp_temp_component));
  dxbc::Src temp_src(dxbc::Src::R(temp_temp).Select(temp_temp_component));

  // The depth must be clamped to [0, 2).

  u32 remap_bias = static_cast<u32>(remap_from_0_to_0_5);

  a.OpULT(temp_dest, f32_src, dxbc::Src::LU(0x38800000 - (remap_bias << 23)));
  a.OpIf(true, temp_src);
  {
    a.OpUShR(temp_dest, f32_src, dxbc::Src::LU(23));
    a.OpIAdd(temp_dest, dxbc::Src::LI(113 - static_cast<i32>(remap_bias)), -temp_src);
    // DXBC shifts use the lower 5 bits of the amount, so clamp it to avoid overflow.
    a.OpUMin(temp_dest, temp_src, dxbc::Src::LU(24));
    a.OpBFI(f24_dest, dxbc::Src::LU(9), dxbc::Src::LU(23), dxbc::Src::LU(1), f32_src);
    a.OpUShR(f24_dest, f24_src, temp_src);
  }
  a.OpElse();
  { a.OpIAdd(f24_dest, f32_src, dxbc::Src::LU(0xC8000000u + (remap_bias << 23))); }
  a.OpEndIf();
  if (round_to_nearest_even) {
    a.OpUBFE(temp_dest, dxbc::Src::LU(1), dxbc::Src::LU(3), f24_src);
    a.OpIAdd(f24_dest, f24_src, dxbc::Src::LU(3));
    a.OpIAdd(f24_dest, f24_src, temp_src);
  }
  a.OpUBFE(f24_dest, dxbc::Src::LU(24), dxbc::Src::LU(3), f24_src);
}

void DXBCShaderTranslator::Depth20e4To32(dxbc::Assembler& a, const dxbc::Dest& f32, u32 f24_temp,
                                         u32 f24_temp_component, u32 f24_shift, u32 temp1_temp,
                                         u32 temp1_temp_component, u32 temp2_temp,
                                         u32 temp2_temp_component, bool remap_to_0_to_0_5) {
  REX_ASSERT(f24_shift <= (32 - 24));
  REX_ASSERT(temp1_temp != temp2_temp || temp1_temp_component != temp2_temp_component);
  // Source may be the same as temp1 or temp2.
  dxbc::Dest exponent_dest(dxbc::Dest::R(temp1_temp, 1 << temp1_temp_component));
  dxbc::Src exponent_src(dxbc::Src::R(temp1_temp).Select(temp1_temp_component));
  dxbc::Dest mantissa_dest(dxbc::Dest::R(temp2_temp, 1 << temp2_temp_component));
  dxbc::Src mantissa_src(dxbc::Src::R(temp2_temp).Select(temp2_temp_component));

  u32 remap_bias = static_cast<u32>(remap_to_0_to_0_5);

  if (!(f24_temp == temp1_temp && f24_temp_component == temp1_temp_component)) {
    // Unpack the exponent and the mantissa in the order that does not overwrite the source.
    a.OpUBFE(exponent_dest, dxbc::Src::LU(4), dxbc::Src::LU(f24_shift + 20),
             dxbc::Src::R(f24_temp).Select(f24_temp_component));
  }
  a.OpUBFE(mantissa_dest, dxbc::Src::LU(20), dxbc::Src::LU(f24_shift),
           dxbc::Src::R(f24_temp).Select(f24_temp_component));
  if (f24_temp == temp1_temp && f24_temp_component == temp1_temp_component) {
    a.OpUBFE(exponent_dest, dxbc::Src::LU(4), dxbc::Src::LU(f24_shift + 20),
             dxbc::Src::R(f24_temp).Select(f24_temp_component));
  }
  a.OpIf(false, exponent_src);
  {
    a.OpIf(true, mantissa_src);
    {
      // firstbithigh(x) is 31 - firstbit_hi(x) for non zero x and -1 for zero in DXBC.
      a.OpFirstBitHi(exponent_dest, mantissa_src);
      a.OpIAdd(exponent_dest, exponent_src, dxbc::Src::LI(20 - 31));
      a.OpIShL(mantissa_dest, mantissa_src, exponent_src);
      a.OpIAdd(exponent_dest, dxbc::Src::LI(1), -exponent_src);
    }
    a.OpElse();
    { a.OpMov(exponent_dest, dxbc::Src::LI(-static_cast<i32>(112 - remap_bias))); }
    a.OpEndIf();
  }
  a.OpEndIf();
  a.OpIMAd(exponent_dest, exponent_src, dxbc::Src::LI(1 << 23),
           dxbc::Src::LI(static_cast<i32>((112 - remap_bias) << 23)));
  a.OpBFI(f32, dxbc::Src::LU(20), dxbc::Src::LU(23 - 20), mantissa_src, exponent_src);
}

void DXBCShaderTranslator::ROVDepthTo24Bit(u32 d24_temp, u32 d24_temp_component, u32 d32_temp,
                                           u32 d32_temp_component, u32 temp_temp,
                                           u32 temp_temp_component) {
  REX_ASSERT(temp_temp != d32_temp || temp_temp_component != d32_temp_component);
  // Source and destination may be the same.

  a_.OpAnd(dxbc::Dest::R(temp_temp, 1 << temp_temp_component), LoadFlagsSystemConstant(),
           dxbc::Src::LU(kSysFlagDepthFloat24));
  a_.OpIf(true, dxbc::Src::R(temp_temp).Select(temp_temp_component));
  {
    PreClampedDepthTo20e4(a_, d24_temp, d24_temp_component, d32_temp, d32_temp_component, temp_temp,
                          temp_temp_component, true, false);
  }
  a_.OpElse();
  {
    dxbc::Dest d24_dest(dxbc::Dest::R(d24_temp, 1 << d24_temp_component));
    dxbc::Src d24_src(dxbc::Src::R(d24_temp).Select(d24_temp_component));
    a_.OpMul(d24_dest, dxbc::Src::R(d32_temp).Select(d32_temp_component),
             dxbc::Src::LF(static_cast<f32>(0xFFFFFF)));
    // Round to the nearest even integer, truncation gives 0xFF instead of 0x100 for clears.
    a_.OpRoundNE(d24_dest, d24_src);
    a_.OpFToU(d24_dest, d24_src);
  }
  a_.OpEndIf();
}

}  // namespace rex::gpu
