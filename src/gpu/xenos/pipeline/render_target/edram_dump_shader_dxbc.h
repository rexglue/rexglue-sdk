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
 * @modified    Rien Gupta, 2026 - Moved the DXBC EDRAM dump emitter out of the render target cache
 */

#pragma once

#include <vector>

#include <rex/types.h>

#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"

namespace rex::gpu {

/** Constant buffer registers of the DXBC EDRAM dump and direct resolve shaders. */
enum EDRAMDumpShaderDXBCCbuffer : u8 {
  kEDRAMDumpShaderDXBCCbufferOffsets,
  kEDRAMDumpShaderDXBCCbufferPitches,
  kEDRAMDumpShaderDXBCCbufferCount,
  /**
   * The resolve constants of the direct resolve shaders, the push constants from
   * kEDRAMDumpShaderPushConstantResolveEDRAMInfo on.
   */
  kEDRAMDumpShaderDXBCCbufferDirectResolve = kEDRAMDumpShaderDXBCCbufferCount,
};

/** Host properties the DXBC EDRAM dump shaders depend on. */
struct EDRAMDumpShaderDXBCOptions {
  u32 resolution_scale_x = 1;
  u32 resolution_scale_y = 1;
  /** Whether 2x MSAA is supported, for the guest to host sample index conversion. */
  bool msaa_2x_supported = true;
  /** Whether 20e4 depth is rounded to the nearest, ties up, when converted in the shader. */
  bool depth_float24_round = false;
  /** Whether the color render target is read through an integer view. */
  bool source_is_uint = false;
};

/**
 * Builds the DXBC container of the compute shader dumping a host render target to the EDRAM
 * buffer (t0, t1 stencil for depth, u0, b0 offsets, b1 pitches), or with direct_resolve in the key,
 * resolving it straight into shared memory viewed as uint4 (adding b2 resolve constants).
 *
 * @return False with an empty container if the key is not supported with the options.
 */
bool BuildEDRAMDumpShaderDXBC(EDRAMDumpShaderKey key, const EDRAMDumpShaderDXBCOptions& options,
                              std::vector<u32>& shader_out);

}  // namespace rex::gpu
