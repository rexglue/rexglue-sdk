/**
 * @file        gpu/xenos/host/d3d12/d3d12_settings.h
 * @brief       Settings of the Direct3D 12 driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/setting.h>
#include <rex/types.h>

namespace rex::gpu::d3d12 {

/** The gpu.d3d12 settings. The D3D12 graphics driver owns one. */
class D3D12Settings : public SettingOwner {
 public:
  D3D12Settings() : SettingOwner("gpu.d3d12") {}

  REX_SETTING(i32, adapter, -1, "Adapter index, -1 picks the first hardware adapter, -2 picks WARP",
              Range{-2, 15}, kInitOnly);
  REX_SETTING(bool, debug_markers, false,
              "Insert debug markers into GPU command streams for tools like PIX and RenderDoc. "
              "Turns on when RenderDoc is detected");
  REX_SETTING(bool, bindless, true, "Use bindless resources where available", kRequiresRestart);
  REX_SETTING(bool, readback_memexport, false,
              "Read data written by memory export in shaders on the CPU");
  REX_SETTING(bool, readback_resolve, false, "Read render to texture results on the CPU");
  REX_SETTING(bool, submit_on_primary_buffer_end, true,
              "Submit command list when PM4 primary buffer ends");
  REX_SETTING(bool, dxbc_disasm, false, "Dump DXBC disassembly");
  REX_SETTING(bool, dxbc_disasm_dxilconv, false, "Dump DXIL conversion disassembly");
  REX_SETTING(i32, pipeline_creation_threads, -1,
              "Number of pipeline creation threads, -1 for auto", Range{-1, 32}, kRequiresRestart);
  REX_SETTING(bool, tessellation_wireframe, false, "Render tessellation as wireframe");
  REX_SETTING(bool, native_stencil_value_output, true, "Enable native stencil value output");
  REX_SETTING(bool, use_fuzzy_alpha_epsilon, false,
              "Use approximate compare for alpha test values to prevent flickering on NVIDIA "
              "graphics cards");
  REX_SETTING(bool, dxbc_switch, true, "Use switch statements in DXBC");
  REX_SETTING(bool, dxbc_source_map, false, "Generate source maps for DXBC");
  REX_SETTING(bool, native_stencil_value_output_intel, false,
              "Native stencil value output for Intel adapters older than Arc");
  REX_SETTING(std::string, render_target_path, "",
              "Render target implementation path. When empty, the driver chooses by the adapter",
              Allowed("", "rtv", "rov"), kInitOnly);
  REX_SETTING(bool, tiled_shared_memory, true, "Use tiled shared memory", kRequiresRestart);
  REX_SETTING(bool, sample_positions, false,
              "Rasterize 2x and 4x MSAA render target views at the Xenos sample positions with "
              "programmable sample positions when the device supports them",
              kInitOnly);
  REX_SETTING(
      bool, rov_sample_positions, true,
      "Rasterize at the Xenos 2x and 4x MSAA sample positions with rasterizer ordered views, "
      "with programmable sample positions when the device supports them",
      kInitOnly);
  REX_SETTING(
      bool, center_sample_positions, false,
      "Rasterize draws that clear PA_SU_SC_MODE_CNTL msaa_enable into 2x and 4x MSAA render "
      "target views, without depth or stencil, with every sample at the pixel center, with "
      "programmable sample positions when the device supports them",
      kInitOnly);
  REX_SETTING(bool, dual_source_blend, false,
              "Blend a single 16-bit fixed RT0 with source factors from a second pixel shader "
              "output, undoing the divide by 32 of the -32 to 32 range");
  REX_SETTING(bool, allow_tearing, true, "Allow variable refresh rate and tearing");
  REX_SETTING(bool, debug, false, "Enable Direct3D 12 and DXGI debug layer", kInitOnly);
  REX_SETTING(bool, break_on_error, false, "Break on Direct3D 12 validation errors");
  REX_SETTING(bool, break_on_warning, false, "Break on Direct3D 12 validation warnings");
  REX_SETTING(i32, queue_priority, 1,
              "Graphics command queue priority, 0 for normal, 1 for high, 2 for realtime",
              Range{0, 2});
};

}  // namespace rex::gpu::d3d12
