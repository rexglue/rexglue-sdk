/**
 * @file        gpu/xenos/host/vulkan/vulkan_settings.h
 * @brief       Settings of the Vulkan driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>

namespace rex::gpu::vulkan {

/** The Vulkan graphics driver owns one. */
class VulkanSettings : public SettingOwner {
 public:
  VulkanSettings() : SettingOwner("gpu.vulkan") {}

  REX_SETTING(i32, device, -1, "Physical device index, -1 selects automatically", Range{-1, 15},
              kInitOnly);
  REX_SETTING(bool, readback_resolve, false, "Read render to texture results on the CPU");
  REX_SETTING(bool, readback_memexport, false,
              "Read data written by memory export in shaders on the CPU");
  REX_SETTING(bool, readback_transfer_queue, false,
              "Copy fast and some resolve readback into host memory on a queue apart from the "
              "graphics queue: a transfer only queue family when the device has one, otherwise "
              "another family",
              kInitOnly);
  REX_SETTING(bool, async_skip_incomplete_frames, true,
              "Skip presenting frames that skipped draws whose pipelines were still being "
              "created");
  REX_SETTING(bool, submit_on_primary_buffer_end, true,
              "Submit command buffer when PM4 primary buffer ends");
  REX_SETTING(bool, dynamic_rendering, true,
              "Use VK_KHR_dynamic_rendering when the device supports it, render passes otherwise");
  REX_SETTING(bool, zpd_in_pass_segments, false,
              "With gpu.xenos.zpd_query_lifecycle, measure occlusion queries inside render passes "
              "instead of ending the render pass at each begin and end report");
  REX_SETTING(i32, pipeline_creation_threads, -1,
              "Number of pipeline creation threads for async pipeline creation, -1 for auto",
              Range{-1, 32}, kRequiresRestart);
  REX_SETTING(i32, early_submission_draws, 0,
              "End the submission being recorded once it holds this many draws and at most one "
              "earlier submission is still queued, so the GPU runs them while a long burst is "
              "recorded. 0 turns it off",
              Range{0, 4096});
  REX_SETTING(bool, pipeline_cache_storage, false,
              "Keep the driver's Vulkan pipeline cache with the shader storage, so pipelines "
              "created in an earlier run are created faster",
              kRequiresRestart);
  REX_SETTING(bool, late_bind_awaited_pipelines, false,
              "Create the pipelines of draws that cannot be skipped on the pipeline creation "
              "threads, binding them when the submission is executed, instead of creating each "
              "one on the draw thread");
  REX_SETTING(bool, resolution_scale_wide_lines, false,
              "With draw resolution scaling, draw lines one guest pixel wide, as quads from a "
              "geometry shader, instead of one host pixel wide. Needs geometry shaders",
              kRequiresRestart);
  REX_SETTING(bool, async_shader_translation, false,
              "Translate the shaders of a new pipeline on the pipeline creation threads, skipping "
              "its draws until the pipeline exists. Needs gpu.xenos.async_shader_compilation");
  REX_SETTING(bool, async_vertex_only_pipelines, false,
              "Create the pipelines of draws without a pixel shader on the pipeline creation "
              "threads too, skipping their draws until the pipeline exists, except when the "
              "vertex shader exports to memory. Needs gpu.xenos.async_shader_compilation");
  REX_SETTING(bool, async_await_kept_targets, false,
              "Draws into a render target at most 160 pixels wide or not drawn in the 4 frames "
              "before wait for their pipeline instead of being skipped while it is created, as "
              "such a render target keeps the output past the frame. Needs "
              "gpu.xenos.async_shader_compilation");
  REX_SETTING(bool, tessellation_wireframe, false, "Render tessellation as wireframe");
  REX_SETTING(bool, force_expand_point_sprites_in_vs, false,
              "Force point sprite expansion in the vertex shader, even when geometry shaders are "
              "available",
              kInitOnly);
  REX_SETTING(bool, force_expand_rectangle_lists_in_vs, false,
              "Force rectangle list expansion in the vertex shader, even when geometry shaders "
              "are available",
              kInitOnly);
  REX_SETTING(bool, force_convert_quad_lists_to_triangle_lists, false,
              "Force quad list conversion to triangle lists in primitive processing, even when "
              "geometry shaders are available",
              kInitOnly);
  REX_SETTING(bool, tessellate_lines, false,
              "Tessellate line lists, line strips and line patches as isolines on devices that "
              "support them, instead of dropping them",
              kInitOnly);
  REX_SETTING(std::string, render_target_path, "",
              "Render target implementation path. When empty, the driver uses host framebuffers",
              Allowed("", "fbo", "fsi"), kInitOnly);
  REX_SETTING(bool, sparse_shared_memory, true, "Use sparse shared memory", kRequiresRestart);
  REX_SETTING(bool, moltenvk_interlock_workarounds, false,
              "On MoltenVK, draw the fragment shader interlock path with render passes rather "
              "than dynamic rendering, which MoltenVK rasterizes at 1 sample without attachments, "
              "and keep whole quads executing after the early depth test with quad swaps rather "
              "than fine derivatives",
              kInitOnly);
  REX_SETTING(bool, depth_bias_control, false,
              "Apply the depth bias in constant units with VK_EXT_depth_bias_control when the "
              "device supports it, so the bias keeps its size at every depth on float depth");
  REX_SETTING(bool, sample_locations, false,
              "Rasterize 2x and 4x MSAA host render targets at the Xenos sample positions with "
              "VK_EXT_sample_locations when the device supports it",
              kInitOnly);
  REX_SETTING(bool, center_sample_locations, false,
              "Rasterize draws that clear PA_SU_SC_MODE_CNTL msaa_enable into 2x and 4x MSAA host "
              "render targets with every sample at the pixel center, with "
              "VK_EXT_sample_locations when the device supports variable sample locations",
              kInitOnly);
  REX_SETTING(bool, dual_source_blend, false,
              "Blend a single 16-bit fixed RT0 with source factors from a second pixel shader "
              "output, undoing the divide by 32 of the -32 to 32 range, when the device supports "
              "dual-source blending");
  REX_SETTING(bool, float16_render_target_bits, false,
              "Write 16_16_FLOAT and 16_16_16_16_FLOAT render targets that a draw doesn't blend as "
              "float16 bits through a 16-bit unorm view, converted as on fsi, instead of with the "
              "host's float16 conversion, when the device supports the views",
              kRequiresRestart);
  REX_SETTING(bool, fixed16_render_target_s5_10, false,
              "Store 16-bit fixed render target components in the EDRAM with 10 fraction bits, "
              "rounded half up, from -32 to 32767/1024, instead of -32 to 32 scaled to -32767 to "
              "32767, in fsi, framebuffer objects and resolves",
              kRequiresRestart);
  REX_SETTING(bool, fixed16_remap_per_channel, false,
              "Remap the color and the alpha of 16-bit fixed framebuffer objects into -1 to 1 "
              "separately: an alpha the target doesn't store or the draw doesn't write, and a "
              "color or alpha whose source blend factor reads the destination, keep the guest "
              "scale",
              kRequiresRestart);
  REX_SETTING(bool, fragment_barycentric, false,
              "Interpolate pixel shader inputs from their vertex values with "
              "VK_KHR_fragment_shader_barycentric when the device supports it, so inputs equal "
              "at every vertex of a triangle stay exactly equal");
  REX_SETTING(bool, subgroup_vote_control_flow, false,
              "Decide predicated execs, calls, jumps and loop breaks for the whole subgroup with "
              "subgroup votes, as the console decides them for each vector of 64 pixels or "
              "vertices, in the shader stages where the device supports subgroup votes",
              kRequiresRestart);
  REX_SETTING(bool, cover_whole_guest_pixels, false,
              "With draw resolution scaling, move the edges of screen-aligned rectangle lists "
              "and, with geometry shaders, of draws of a single quad, such as full-screen passes, "
              "to guest pixel boundaries so they cover whole guest pixels, and skip the half pixel "
              "offset fill of resolves");
  REX_SETTING(bool, flat_interpolation, false,
              "Flat shade the pixel shader inputs with a clear SQ_INTERPOLATOR_CNTL param_shade "
              "bit from the first vertex of each primitive, or the last with PA_SU_SC_MODE_CNTL "
              "provoking_vtx_last and VK_EXT_provoking_vertex, through Flat copies of the "
              "interpolators. Not on the fragment shader interlock");
  REX_SETTING(bool, vertex_gen_index, false,
              "Write a vertex serial number to r2.x of vertex shaders for draws that set "
              "SQ_PROGRAM_CNTL gen_index_vtx: the vertex index before the base offset, masked to "
              "24 bits. Not in tessellation domain shaders");
  REX_SETTING(bool, screen_space_interpolation, false,
              "Interpolate the pixel shader inputs linearly in screen space for draws that set "
              "PA_SU_SC_MODE_CNTL persp_corr_dis, by dividing each vertex position and its clip "
              "distances by |W|");
  REX_SETTING(std::string, cull_distance_emulation, "off",
              "Cull primitives by vertex kill with AND and by cull-only user clip planes with "
              "clip distances: auto on devices without cull distances, always on every device "
              "with clip distances",
              Allowed("off", "auto", "always"));
  REX_SETTING(bool, debug_markers, false,
              "Label the command buffers with VK_EXT_debug_utils for tools like RenderDoc. Turns "
              "on when RenderDoc is detected",
              kInitOnly);
  REX_SETTING(
      bool, device_fault, false,
      "Enable VK_EXT_device_fault when the device supports it and log the driver's fault "
      "description, addresses and vendor codes, and the last 16 submissions, when the device "
      "is lost",
      kInitOnly);
  REX_SETTING(bool, cube_map_edge_filtering_off, false,
              "Sample cube maps without edge filtering across faces");
  REX_SETTING(bool, compute_blit_upload, false,
              "Move loaded texture data into 2D, array and cube textures with a compute shader "
              "and an image copy instead of a buffer to image copy");
  REX_SETTING(bool, require_geometry_shader, !REX_PLATFORM_MAC,
              "Require geometryShader support, disable to allow the fallback primitive emulation "
              "paths",
              kInitOnly);
  REX_SETTING(bool, require_fill_mode_non_solid, !REX_PLATFORM_MAC,
              "Require fillModeNonSolid support, disable to allow the fallback to solid fill for "
              "line and point polygon modes",
              kInitOnly);
  REX_SETTING(bool, log_debug_messages, true, "Log Vulkan debug messages");
  REX_SETTING(bool, render_pass_clear, true, "Clear render pass during presentation");
  REX_SETTING(bool, allow_present_mode_immediate, true,
              "Allow immediate present mode (may tear). Also used with gpu.vsync when mailbox is "
              "unavailable. Disable it and mailbox to get blocking FIFO presentation");
  REX_SETTING(bool, allow_present_mode_mailbox, true,
              "Allow mailbox present mode (triple buffering)");
  REX_SETTING(bool, allow_present_mode_fifo_relaxed, true, "Allow FIFO relaxed present mode");
  REX_SETTING(bool, validation, false, "Enable Vulkan validation layers", kInitOnly);
  REX_SETTING(bool, prefer_geometry_shader, true,
              "Prefer physical devices supporting geometryShader when selecting automatically",
              kInitOnly);
  REX_SETTING(bool, prefer_fragment_stores_and_atomics, true,
              "Prefer physical devices supporting fragmentStoresAndAtomics when selecting "
              "automatically",
              kInitOnly);
  REX_SETTING(bool, prefer_vertex_pipeline_stores_and_atomics, true,
              "Prefer physical devices supporting vertexPipelineStoresAndAtomics when selecting "
              "automatically",
              kInitOnly);
  REX_SETTING(bool, prefer_fill_mode_non_solid, true,
              "Prefer physical devices supporting fillModeNonSolid when selecting automatically",
              kInitOnly);
};

}  // namespace rex::gpu::vulkan
