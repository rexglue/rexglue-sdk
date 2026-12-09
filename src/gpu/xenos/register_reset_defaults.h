/**
 * @file        gpu/xenos/register_reset_defaults.h
 * @brief       Non-zero values that Xenos context registers hold after a reset.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>

#include <rex/types.h>
#include <rex/xenos/register.h>

namespace rex::gpu {

struct RegisterResetDefault {
  xenos::Register reg;
  u32 value;
};

/**
 * Context registers that come up non-zero, from a console register read matching the R6xx
 * context init values. VGT_VERTEX_REUSE_BLOCK_CNTL and VGT_OUT_DEALLOC_CNTL also match the
 * values d3d9gpu.h says to always use (GPU_VERTEX_REUSE_DEPTH, GPU_DEALLOC_DIST). The
 * tessellation levels, 1.0 on reset, are left out: the backends add 1.0 to them.
 */
inline constexpr std::array<RegisterResetDefault, 16> kRegisterResetDefaults{{
    {xenos::Register::VGT_MAX_VTX_INDX, 0x0000FFFF},
    {xenos::Register::VGT_MULTI_PRIM_IB_RESET_INDX, 0x0000FFFF},
    {xenos::Register::PA_SC_SCREEN_SCISSOR_BR, 0x20002000},  // 8192 x 8192
    {xenos::Register::RB_STENCILREFMASK_BF, 0x00FFFF00},
    {xenos::Register::PA_SU_POINT_SIZE, 0x00080008},
    {xenos::Register::PA_SU_POINT_MINMAX, 0x04000010},
    {xenos::Register::PA_SU_LINE_CNTL, 0x00000008},
    {xenos::Register::PA_SC_LINE_CNTL, 0x00000400},  // last pixel
    {xenos::Register::VGT_HOS_REUSE_DEPTH, 0x0000000E},
    {xenos::Register::VGT_VERTEX_REUSE_BLOCK_CNTL, 0x0000000E},
    {xenos::Register::VGT_OUT_DEALLOC_CNTL, 0x00000010},
    {xenos::Register::PA_CL_GB_VERT_CLIP_ADJ, 0x40000000},  // 2.0f
    {xenos::Register::PA_CL_GB_VERT_DISC_ADJ, 0x3F800000},  // 1.0f
    {xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ, 0x40000000},  // 2.0f
    {xenos::Register::PA_CL_GB_HORZ_DISC_ADJ, 0x3F800000},  // 1.0f
    {xenos::Register::PA_SC_AA_MASK, 0x0000FFFF},
}};

/** Writes the reset values into a register file and leaves every other register as it is. */
inline void ApplyRegisterResetDefaults(xenos::RegisterFile& regs) {
  for (const RegisterResetDefault& entry : kRegisterResetDefaults) {
    regs[entry.reg] = entry.value;
  }
}

}  // namespace rex::gpu
