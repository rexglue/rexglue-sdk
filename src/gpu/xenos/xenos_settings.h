/**
 * @file        gpu/xenos/xenos_settings.h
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

namespace rex::gpu {

/** The gpu.xenos settings. The Xenos graphics driver derives from it. */
class XenosSettings : public SettingOwner {
 public:
  REX_SETTING(bool, present_letterbox, true, "Keep the title's aspect ratio when presenting");
  REX_SETTING(std::string, present_aspect, "",
              "Aspect ratio to present at as W:H, such as 16:9. When empty, the image has the "
              "ratio of the video mode. "
              "Title code can set it while content of another ratio shows",
              kNoSave);
  REX_SETTING(i32, present_safe_area_x, 90, "Horizontal title safe area percent", Range{50, 100});
  REX_SETTING(i32, present_safe_area_y, 90, "Vertical title safe area percent", Range{50, 100});
  REX_SETTING(bool, present_dither, false, "Dither when presenting to an 8 bit swap chain");
  REX_SETTING(bool, present_allow_overscan_cutoff, false, "Allow cutting off overscan");
  REX_SETTING(std::string, readback_resolve, "none",
              "Controls CPU readback of render to texture resolve results",
              Allowed("none", "fast", "some", "full", "on_access"));
  REX_SETTING(bool, readback_memexport, true,
              "Enable CPU readback of shader memexport writes. Keeps guest memory coherent and "
              "adds GPU and CPU sync cost");
  REX_SETTING(i32, query_occlusion_fake_sample_count, 1000,
              "Fake sample count for occlusion queries", Range{1, 100000});
  REX_SETTING(bool, allow_invalid_fetch_constants, false, "Allow invalid fetch constants");
  REX_SETTING(std::string, dump_shaders, "", "Path to dump shaders to");
  REX_SETTING(std::string, swap_post_effect, "none", "Swap post effect",
              Allowed("none", "fxaa", "fxaa_extreme"), kRequiresRestart);
  REX_SETTING(bool, store_shaders, true,
              "Keep compiled shaders on disk and load them on later runs to avoid stutter");
  REX_SETTING(bool, mrt_edram_used_range_clamp_to_min, true,
              "Clamp MRT EDRAM used range to minimum");
  REX_SETTING(bool, render_target_ranges_from_scissor_top, false,
              "Start the EDRAM range a draw takes in each render target at the window scissor top "
              "when the scissor starts below the top row, without clamping it to the next render "
              "target's base, instead of at the render target's base");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu_for_psi_render_backend, true,
              "Execute the unclipped draw vertex shader on the CPU for the pixel shader interlock "
              "render backend");
  REX_SETTING(i32, texture_cache_memory_limit_render_to_texture, 24,
              "Texture cache memory limit for render to texture (MB)", Range{1, 256},
              kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_soft, 384, "Soft texture cache memory limit (MB)",
              Range{64, 4096}, kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_hard, 768, "Hard texture cache memory limit (MB)",
              Range{128, 8192}, kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_soft_lifetime, 30,
              "Soft texture cache memory limit lifetime (seconds)", Range{1, 3600});
  REX_SETTING(bool, texture_compare_texels, false,
              "Hash the texels of a texture that a CPU write outdates and keep the loaded texture "
              "when they are unchanged, as after a write to other data in its pages. Ranges the "
              "GPU wrote and scaled resolves always load. Off with zero_copy_shared_memory");
  REX_SETTING(bool, pre_mask_resolve_l2_block, true,
              "Mask scaled resolve L2 blocks to the write range before iterating");
  REX_SETTING(bool, force_convert_line_loops_to_strips, false,
              "Force convert line loops to strips");
  REX_SETTING(bool, force_convert_quad_lists_to_triangle_lists, false,
              "Force convert quad lists to triangle lists");
  REX_SETTING(bool, force_convert_triangle_fans_to_lists, false,
              "Force convert triangle fans to lists");
  REX_SETTING(bool, convert_2d_strips, false,
              "Draw 2D line and triangle strips as line and triangle strips instead of dropping "
              "them");
  REX_SETTING(bool, convert_quad_strips_and_polygons, false,
              "Draw quad strips and polygons as triangle lists, and tessellated quad strips as "
              "quad lists, instead of dropping them");
  REX_SETTING(i32, primitive_processor_cache_min_indices, 0,
              "Minimum indices for primitive processor cache", Range{0, 1000000});
  REX_SETTING(bool, half_pixel_offset, true, "Enable half pixel offset");
  REX_SETTING(bool, resolve_resolution_scale_fill_half_pixel_offset, true,
              "Fill half pixel offset during resolution scale resolve");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu, true,
              "Execute the unclipped draw vertex shader on the CPU");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu_with_scissor, false,
              "Execute the unclipped draw vertex shader on the CPU with scissor");
  REX_SETTING(bool, clear_memory_page_state, true,
              "Refresh the page valid state from GPU written memory at frame end. Turning it off "
              "lowers CPU cost but may break memory coherency");
  REX_SETTING(bool, exact_write_invalidation, false,
              "Invalidate only the pages a CPU write touches instead of up to 64 pages around it. "
              "Fewer texture reloads, more write faults",
              kRequiresRestart);
  REX_SETTING(bool, vertex_buffer_cpu_write_sync, false,
              "Request the vertex buffers of a draw again after a CPU write to guest memory, even "
              "when their fetch constants are unchanged. Off requests each vertex fetch constant "
              "once per frame until it is rewritten, so a CPU write between draws can be missed");
  REX_SETTING(bool, index_range_requests, false,
              "Request only the vertex buffer elements a draw can fetch, from its lowest to its "
              "highest vertex index, when every fetch from the buffer uses the vertex index. Fewer "
              "uploads and write faults for buffers filled draw by draw, one range request per "
              "such buffer per draw");
  REX_SETTING(bool, occlusion_query_enable, true, "Enable host occlusion query handling");
  REX_SETTING(bool, zpd_query_lifecycle, false,
              "Measure each occlusion query from its begin to its end report with host queries, "
              "across submissions. Off keeps one host query per report address");
  REX_SETTING(bool, zpd_async_retire, false,
              "With zpd_query_lifecycle, write an occlusion query result once the GPU finishes it "
              "instead of waiting for the GPU at the end report");
  REX_SETTING(bool, zpd_await_pending_pipelines, true,
              "With zpd_query_lifecycle, a draw inside an occlusion query waits for its pipeline "
              "instead of being skipped while async_shader_compilation creates it");
  REX_SETTING(bool, zpd_running_counter, false,
              "With zpd_query_lifecycle, write every occlusion report with a running sample count "
              "measured between reports, so overlapping queries each get their own count");
  REX_SETTING(bool, zpd_interlock_counter, false,
              "On the interlock render target path, count occlusion query samples that pass the "
              "depth and stencil test in the pixel shader instead of with host occlusion queries, "
              "which count samples whatever the test",
              kRequiresRestart);
  REX_SETTING(bool, viz_predication, false,
              "Measure visibility query surveys with host occlusion queries and skip the draws "
              "conditional on an ID they found not visible, on the GPU. Off draws them all");
  REX_SETTING(bool, screen_extent_init_empty, false,
              "Screen extent queries report the empty box when nothing was drawn since they began, "
              "and the full screen and Z range otherwise. Off reports the full screen with Z 0 to "
              "1 every time");
  REX_SETTING(bool, screen_extent_draw_bounds, false,
              "Screen extent queries report the bounds of the draws since SCREEN_EXT_INIT, from "
              "their vertices where the vertex shader can run on the CPU, otherwise from the "
              "viewport and the scissor");
  REX_SETTING(bool, fill_lacking_components, false,
              "Read the components 2- and 3-component texture formats lack from their own, as the "
              "console does: 2-component formats as RGRG, 3-component ones as RGBR",
              kRequiresRestart);
  REX_SETTING(f64, depth_bias_decal_clamp, 0.0,
              "Smallest positive polygon offset on host render targets, against z-fighting decals. "
              "0 leaves the offset as the title sets it",
              Range{0.0, 1.0});
  REX_SETTING(bool, cp_counter_vblank_only, false,
              "Advance the command processor counter only on vblank, not also on each swap");
  REX_SETTING(bool, v_counter_scanout, false,
              "Advance the D1MODE_V_COUNTER display line through each frame from the vblank "
              "timing, instead of always reading the first blank line");
  REX_SETTING(bool, register_reset_defaults, false,
              "Start the context registers that reset to non-zero values on the console at those "
              "values when a title attaches, instead of at 0",
              kRequiresRestart);
  REX_SETTING(bool, readback_resolve_mirror, false,
              "With draw resolution scaling and resolve readback, also write the scaled down "
              "resolve to GPU shared memory, so a CPU write into part of it reloads all of it");
  REX_SETTING(bool, readback_resolve_half_pixel_offset, false,
              "When draw resolution scaling is active, sample from the center of each scaled block "
              "during resolve readback downscale");
  REX_SETTING(bool, readback_memexport_fast, true,
              "Use fast double buffered memexport readback when possible, with automatic fallback "
              "to full synchronous readback");
  REX_SETTING(bool, readback_memexport_changed_bytes, false,
              "Memexport readback writes only the bytes a draw changed, so CPU writes to the rest "
              "of an export range since the draw are kept. Adds a copy of each range before the "
              "draw");
  REX_SETTING(bool, readback_memexport_await_at_sync, false,
              "Memexport readback copies at the draw but writes guest memory at the next guest "
              "sync point (fence, interrupt, coherency request or frame end), after one GPU wait, "
              "instead of at the draw. Replaces the fast and full readback while on");
  REX_SETTING(bool, readback_memexport_sync_vertex_exports, true,
              "With readback_memexport_await_at_sync, vertex shader exports are also written at "
              "fences, interrupts and coherency requests. Off leaves them for the frame end");
  REX_SETTING(bool, zero_copy_shared_memory, false,
              "Import guest memory as the GPU shared memory buffer when the device can, so "
              "nothing is uploaded and resolve and memexport output lands in guest memory by "
              "itself. Readback then waits instead of copying: full at the command, the other "
              "modes at the next guest sync point (none and fast never with "
              "zero_copy_unordered_output). Fast on unified memory GPUs, slow on discrete ones",
              kRequiresRestart);
  REX_SETTING(bool, zero_copy_await_gpu_reads, false,
              "With zero_copy_shared_memory, fences, interrupts and coherency requests also wait "
              "for every recorded GPU command, since the GPU reads guest memory when its commands "
              "run, so data the guest reuses after a fence may otherwise still be read");
  REX_SETTING(bool, zero_copy_unordered_output, false,
              "With zero_copy_shared_memory, resolve and memexport output with readback none or "
              "fast is not awaited at the next guest sync point, so it may land in guest memory "
              "after the guest reused it");
  REX_SETTING(bool, memexport_unknown_streams, false,
              "Do memory exports whose eA is not a MAD with a stream constant addend. Each draw "
              "that may do one marks all of guest memory as GPU written. Off drops those exports",
              kRequiresRestart);
  REX_SETTING(bool, memexport_console_conversion, false,
              "Convert memory export data with the console model: NaN saturates by sign, "
              "normalized channels round from 23 bit fixed point, integer channels round half up, "
              "and swap_rb makes 32_FLOAT export alpha and 32_32_FLOAT red and alpha. Off uses the "
              "Direct3D conversion rules",
              kRequiresRestart);
  REX_SETTING(bool, memexport_index_ranges, false,
              "Bound the memory export ranges of a vertex shader to the elements the draw can "
              "write, when the shader computes the export index from the vertex index outside "
              "conditions and loops. Less guest memory is requested, marked GPU written and read "
              "back. Vulkan only");
  REX_SETTING(
      bool, async_shader_compilation, true,
      "Compile shaders and create pipelines asynchronously in background threads. This reduces "
      "stutter but may cause brief visual artifacts while pipelines are being prepared");
  REX_SETTING(bool, async_memexport_sync, false,
              "With async_shader_compilation, create the pipeline of a memexport draw at the draw "
              "instead of skipping the draw until a background thread creates it, as a skipped "
              "draw loses its guest memory writes. The first such draw of each pipeline may hitch");
  REX_SETTING(bool, async_await_kept_targets, true,
              "Draws into a render target at most 160 pixels wide or not drawn in the 4 frames "
              "before wait for their pipeline instead of being skipped while it is created, as "
              "such a render target keeps the output past the frame. Needs "
              "async_shader_compilation");
  REX_SETTING(bool, async_expedite, false,
              "When a draw that must not be skipped needs a pipeline still queued for a background "
              "thread, create that pipeline at the draw, or wait only for the thread building it, "
              "instead of waiting for every queued pipeline. Applies to async_memexport_sync");
  REX_SETTING(bool, pipeline_storage_background_warmup, false,
              "Create the pipelines loaded from the shader storage on background threads while the "
              "title starts, instead of before the first draw. Draws wait for a stored pipeline "
              "still being created, and no draw is skipped while the warm-up runs",
              kRequiresRestart);
  REX_SETTING(bool, native_2x_msaa, true, "Enable native 2x MSAA");
  REX_SETTING(bool, depth_float24_round, false, "Round float24 depth values");
  REX_SETTING(bool, depth_float24_convert_in_pixel_shader, false,
              "Convert float24 depth in pixel shader");
  REX_SETTING(bool, depth_float24_guest_precision, false,
              "Convert the depth of draws testing float24 depth that has only the guest's "
              "precision, such as depth loaded from a color render target, to float24 in the pixel "
              "shader, so the same geometry compares equal",
              kRequiresRestart);
  REX_SETTING(bool, window_offset_in_edram_base, false,
              "Put whole tile negative window offsets, which predicated tiling sets for each "
              "tile, in the render target EDRAM bases and draw at window offset 0, so every tile "
              "rasterizes like a full surface pass",
              kRequiresRestart);
  REX_SETTING(bool, aliased_depth_read_only, false,
              "Keep the depth render target bound read-only, instead of dropping it, for draws "
              "testing depth without writing it or testing stencil under color render targets at "
              "its EDRAM base that write none of its depth bits, such as data in the stencil "
              "byte. The interlock paths keep the depth test of such draws",
              kRequiresRestart);
  REX_SETTING(bool, depth_transfer_not_equal_test, true,
              "Use the not equal test for depth transfer");
  REX_SETTING(bool, gamma_render_target_as_unorm16, true,
              "Use R16G16B16A16_UNORM for gamma render targets (more accurate than sRGB)");
  REX_SETTING(bool, resolve_pwl_gamma_decode, false,
              "Full resolves of 8_8_8_8_GAMMA render targets decode the samples to linear before "
              "averaging, and encode back to gamma only for 8_8_8_8 destinations");
  REX_SETTING(bool, snorm16_render_target_full_range, true,
              "Use full range for SNORM16 render targets");
  REX_SETTING(bool, float16_render_target_bits, false,
              "Write 16_16_FLOAT and 16_16_16_16_FLOAT render targets that a draw doesn't blend as "
              "float16 bits through a 16-bit unorm view, converted as on the interlock "
              "path, instead of with the host's float16 conversion, when the device supports the "
              "views",
              kRequiresRestart);
  REX_SETTING(bool, fixed16_render_target_s5_10, false,
              "Store 16-bit fixed render target components in the EDRAM with 10 fraction bits, "
              "rounded half up, from -32 to 32767/1024, instead of -32 to 32 scaled to -32767 to "
              "32767, in render targets, on the interlock path and in resolves",
              kRequiresRestart);
  REX_SETTING(bool, fixed16_remap_per_channel, false,
              "Remap the color and the alpha of 16-bit fixed host render targets into -1 to 1 "
              "separately: an alpha the target doesn't store or the draw doesn't write, and a "
              "color or alpha whose source blend factor reads the destination, keep the guest "
              "scale",
              kRequiresRestart);
  REX_SETTING(bool, direct_host_resolve, false,
              "Resolve from host render targets to shared memory when possible");
  REX_SETTING(bool, direct_host_resolve_scaled, false,
              "With direct_host_resolve and draw resolution scaling, also resolve from host "
              "render targets straight into the resolution-scaled resolve memory");
  REX_SETTING(u32, draw_resolution_scale_threshold, 0,
              "With draw resolution scaling, keep render targets whose pitch, aligned to EDRAM "
              "tiles, is at most this many pixels at 1x, such as small bloom or depth of field "
              "surfaces. 0 scales every render target. Host render targets only",
              Range{0, 8192}, kRequiresRestart);
  REX_SETTING(bool, draw_resolution_scale_learn_volumes, false,
              "With draw resolution scaling, once a scaled resolve fills two or more slices of a "
              "3D or stacked texture, such as a color grading table, keep the render targets of "
              "the pitch and sample count of its source at 1x. Host render targets only",
              kRequiresRestart);
  REX_SETTING(bool, draw_resolution_scale_learn_downsamples, false,
              "With draw resolution scaling, once a draw reads a scaled color texture at least 1.5 "
              "times its size, as blur and luminance chains do, keep the render targets of its "
              "pitch and sample count at 1x from the next draw on, if they are narrower than half "
              "of the widest drawn with color. Host render targets only",
              kRequiresRestart);
  REX_SETTING(bool, texture_3d_to_2d, true, "Sample 3D textures as 2D textures");
  REX_SETTING(bool, draw_resolution_scaled_texture_offsets, true,
              "With draw resolution scaling, take the texture fetch offsets and getWeights of "
              "resolution scaled textures in host texels instead of guest texels",
              kRequiresRestart);
  REX_SETTING(bool, texture_fetch_2d_as_3d, false,
              "Fetch 3D and stacked textures of 2D texture fetches as 3D fetches with Z from the "
              "third source component, instead of from a copy of slice 0",
              kRequiresRestart);
  REX_SETTING(bool, texture_fixed_guest_values, false,
              "Convert fixed-point texture fetches to the console's values: point sampled 4 to 6 "
              "bit unsigned components expanded by repeating their bits, unsigned normalized "
              "results rounded to 16 fractional bits, unsigned-biased components decoded as "
              "signed offset binary, and point sampled integer results rounded",
              kRequiresRestart);
  REX_SETTING(bool, texture_point_snap, false,
              "Fetch point sampled normalized 2D textures at the center of the texel the "
              "coordinates fall in, instead of with a 1.5/1024 texel rounding offset",
              kRequiresRestart);
  REX_SETTING(bool, texture_gamma_before_filter, false,
              "Convert the gamma components of filtered textures of up to 10 bits per component to "
              "linear when loading them, as 16 bits per component, so they are filtered as linear "
              "values like on the console instead of converted after filtering. Takes 2 times the "
              "memory of 8_8_8_8 and 16 times that of DXT1",
              kRequiresRestart);
  REX_SETTING(bool, texture_tri_clamp, false,
              "Apply the trilinear threshold of the fetch constant (tri_clamp) to linear mip "
              "filtered texture fetches: within 1/6, 1/4 or 3/8 of a level only that level is "
              "sampled, and the levels are blended only between those ranges",
              kRequiresRestart);
  REX_SETTING(bool, resolution_scale_mips, false,
              "With draw resolution scaling, generate the mips of a scaled texture from its base "
              "where the title did not resolve them, instead of loading unresolved memory");
  REX_SETTING(bool, resolution_scale_unfit_textures_at_1x, false,
              "With draw resolution scaling, load at 1x the textures over scaled resolve data "
              "that the scaled layout does not fit, such as packed-block ones, from the center "
              "sample of each resolved pixel, instead of loading them scaled or from memory the "
              "resolve did not write");
  REX_SETTING(bool, cover_whole_guest_pixels, false,
              "With draw resolution scaling, move the edges of screen-aligned rectangle lists "
              "and, with geometry shaders, of draws of a single quad, such as full-screen passes, "
              "to guest pixel boundaries so they cover whole guest pixels, and skip the half pixel "
              "offset fill of resolves");
  REX_SETTING(bool, resolution_scale_wide_lines, false,
              "With draw resolution scaling, draw lines one guest pixel wide, as quads from a "
              "geometry shader, instead of one host pixel wide. Needs geometry shaders",
              kRequiresRestart);
  REX_SETTING(bool, resolution_scale_param_gen_guest_pixel, false,
              "With draw resolution scaling, give pixel shaders that round the X or Y of the "
              "PsParamGen position the guest pixel's position instead of the host pixel's, and "
              "restore the host pixel's place within the guest texel for fetches at that position "
              "from scaled resolves the size of the scissor",
              kRequiresRestart);
  REX_SETTING(bool, resolution_scale_param_gen_texel_fraction, false,
              "With draw resolution scaling, keep a fraction of a guest texel added to the "
              "PsParamGen position within the host texel in fetches mapping the host pixels to the "
              "host texels one to one, instead of scaling it to host texels",
              kRequiresRestart);
  REX_SETTING(bool, resolution_scale_vertex_fetch_guest_center, false,
              "With draw resolution scaling, take pixel shader interpolants that may reach a "
              "vertex fetch address at the guest pixel center instead of the host pixel",
              kRequiresRestart);
  REX_SETTING(bool, texture_packed_mip_2x1_along_x, false,
              "Place the packed mip tail levels of 2x1 textures along X like square textures, "
              "instead of along Y as XGraphics does",
              kRequiresRestart);
  REX_SETTING(bool, texture_register_gradient_aniso, false,
              "Filter 2D texture fetches with register gradients with the console's anisotropic "
              "LOD and taps along the major axis, each sampled with an explicit LOD, instead of "
              "the host's anisotropic filtering",
              kRequiresRestart);
  REX_SETTING(bool, interlock_fixed_point_blend, false,
              "On the interlock render target path, blend 8_8_8_8, 8_8_8_8_GAMMA, 2_10_10_10 and "
              "2_10_10_10_AS_10_10_10_10 in 10-bit integers as the console's render backend does, "
              "and convert unblended writes to them exactly, instead of in floats",
              kRequiresRestart);
  REX_SETTING(bool, host_render_target_exact_unorm, false,
              "On the host render target path, convert colors written to 8_8_8_8, 2_10_10_10 and "
              "2_10_10_10_AS_10_10_10_10 render targets to their unorm value in the shader, "
              "truncated to 23 fraction bits and rounded half up, instead of leaving the rounding "
              "to the host",
              kRequiresRestart);
  REX_SETTING(bool, scalar_b_from_z_with_3src_vector, false,
              "Read the second component of a two component scalar operation from the Z swizzle "
              "instead of X when the co-issued vector operation reads three sources",
              kRequiresRestart);
  REX_SETTING(bool, alu_exact_scalar_estimates, false,
              "Compute RCP, RSQ, SQRT, EXP and LOG in vertex shaders as the console's estimate "
              "instead of the host result rounded to 21 mantissa bits",
              kRequiresRestart);
  REX_SETTING(bool, alu_round_toward_zero, false,
              "Round vertex shader sums and products toward zero, unfused and with overflow "
              "saturating, instead of to nearest even",
              kRequiresRestart);
  REX_SETTING(bool, alu_precision_all_vertex_results, false,
              "Apply alu_exact_scalar_estimates and alu_round_toward_zero to every vertex shader "
              "result, not only those that may reach an index, an address, a memory export, a "
              "floor or the position's Z or W",
              kRequiresRestart);
  REX_SETTING(bool, float16_extended_range, false,
              "Convert 16 bit floats of memory exports with the console's extended range, where "
              "the largest exponent holds finite values up to 131008 instead of infinity and NaN, "
              "as vertex fetches always do",
              kRequiresRestart);
  REX_SETTING(bool, float16_extended_range_render_targets, false,
              "With float16_extended_range, also use the extended range for float16 render "
              "targets on the interlock path, and in draws that "
              "float16_render_target_bits writes as bits. Resolves that convert, "
              "average or bias the data still read the largest exponent as infinity or NaN",
              kRequiresRestart);
  REX_SETTING(bool, guard_band, false,
              "Clip X and Y at the guest guard band rather than at the viewport, cull past the "
              "discard band, clip Z before the vertex position format conversion, and draw "
              "rectangle lists unclipped with clamped depth");
  REX_SETTING(bool, point_size_by_export_mode, false,
              "Size points from the vertex shader only in the sprite export modes of "
              "SQ_PROGRAM_CNTL, and from PA_SU_POINT_SIZE otherwise");
  REX_SETTING(bool, tessellate_lines, false,
              "Tessellate line lists, line strips and line patches as isolines on devices that "
              "support them, instead of dropping them",
              kInitOnly);
  REX_SETTING(bool, vertex_gen_index, false,
              "Write a vertex serial number to r2.x of vertex shaders for draws that set "
              "SQ_PROGRAM_CNTL gen_index_vtx: the vertex index before the base offset, masked to "
              "24 bits. Not in tessellation domain shaders");
  REX_SETTING(bool, flat_interpolation, false,
              "Flat shade the pixel shader inputs with a clear SQ_INTERPOLATOR_CNTL param_shade "
              "bit from the first vertex of each primitive, or, on Vulkan, from the last with "
              "PA_SU_SC_MODE_CNTL provoking_vtx_last and VK_EXT_provoking_vertex. Not on the "
              "Vulkan fragment shader interlock");
  REX_SETTING(bool, screen_space_interpolation, false,
              "Interpolate the pixel shader inputs linearly in screen space for draws that set "
              "PA_SU_SC_MODE_CNTL persp_corr_dis, by dividing each vertex position and its clip "
              "distances by |W|");

 protected:
  XenosSettings() : SettingOwner("gpu.xenos") {}
};

}  // namespace rex::gpu
