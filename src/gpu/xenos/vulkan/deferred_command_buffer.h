/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include <rex/assert.h>
#include <rex/math.h>
#include "gpu/xenos/host/vulkan/api.h"
#include "gpu/xenos/host/deferred_stream.h"

namespace rex::gpu::vulkan {

class VulkanCommandProcessor;

class DeferredCommandBuffer {
 public:
  DeferredCommandBuffer(const VulkanCommandProcessor& command_processor,
                        size_t initial_size_bytes = size_t{1024} * 1024);

  void Reset();
  void Execute(VkCommandBuffer command_buffer);

  /** Debug utils labels, which Execute drops when the instance lacks VK_EXT_debug_utils. */
  void CmdVkBeginDebugUtilsLabel(std::string_view label) {
    WriteDebugUtilsLabel(Command::kVkBeginDebugUtilsLabel, label);
  }
  void CmdVkEndDebugUtilsLabel() { WriteCommand(Command::kVkEndDebugUtilsLabel, 0); }
  void CmdVkInsertDebugUtilsLabel(std::string_view label) {
    WriteDebugUtilsLabel(Command::kVkInsertDebugUtilsLabel, label);
  }

  // render_pass_begin->pNext must be null. sample_locations, for the subpass and the initial
  // layout of the depth attachment 0 if has_depth_attachment, must outlive the execution.
  void CmdVkBeginRenderPass(const VkRenderPassBeginInfo* render_pass_begin,
                            VkSubpassContents contents,
                            const VkSampleLocationsInfoEXT* sample_locations = nullptr,
                            bool has_depth_attachment = false) {
    REX_ASSERT(render_pass_begin->pNext == nullptr);
    size_t arguments_size = sizeof(ArgsVkBeginRenderPass);
    u32 clear_value_count = render_pass_begin->clearValueCount;
    size_t clear_values_offset = 0;
    if (clear_value_count) {
      arguments_size = rex::RoundUpPow2(arguments_size, alignof(VkClearValue));
      clear_values_offset = arguments_size;
      arguments_size += sizeof(VkClearValue) * clear_value_count;
    }
    u8* args_ptr = reinterpret_cast<u8*>(WriteCommand(Command::kVkBeginRenderPass, arguments_size));
    auto& args = *reinterpret_cast<ArgsVkBeginRenderPass*>(args_ptr);
    args.render_pass = render_pass_begin->renderPass;
    args.framebuffer = render_pass_begin->framebuffer;
    args.render_area = render_pass_begin->renderArea;
    args.clear_value_count = clear_value_count;
    args.contents = contents;
    args.sample_locations = sample_locations;
    args.has_depth_attachment = has_depth_attachment;
    if (clear_value_count) {
      std::memcpy(args_ptr + clear_values_offset, render_pass_begin->pClearValues,
                  sizeof(VkClearValue) * clear_value_count);
    }
  }

  void CmdVkBindDescriptorSets(VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                               u32 first_set, u32 descriptor_set_count,
                               const VkDescriptorSet* descriptor_sets, u32 dynamic_offset_count,
                               const u32* dynamic_offsets) {
    size_t arguments_size =
        rex::RoundUpPow2(sizeof(ArgsVkBindDescriptorSets), alignof(VkDescriptorSet));
    size_t descriptor_sets_offset = arguments_size;
    arguments_size += sizeof(VkDescriptorSet) * descriptor_set_count;
    size_t dynamic_offsets_offset = 0;
    if (dynamic_offset_count) {
      arguments_size = rex::RoundUpPow2(arguments_size, alignof(u32));
      dynamic_offsets_offset = arguments_size;
      arguments_size += sizeof(u32) * dynamic_offset_count;
    }
    u8* args_ptr =
        reinterpret_cast<u8*>(WriteCommand(Command::kVkBindDescriptorSets, arguments_size));
    auto& args = *reinterpret_cast<ArgsVkBindDescriptorSets*>(args_ptr);
    args.pipeline_bind_point = pipeline_bind_point;
    args.layout = layout;
    args.first_set = first_set;
    args.descriptor_set_count = descriptor_set_count;
    args.dynamic_offset_count = dynamic_offset_count;
    std::memcpy(args_ptr + descriptor_sets_offset, static_cast<const void*>(descriptor_sets),
                sizeof(VkDescriptorSet) * descriptor_set_count);
    if (dynamic_offset_count) {
      std::memcpy(args_ptr + dynamic_offsets_offset, dynamic_offsets,
                  sizeof(u32) * dynamic_offset_count);
    }
  }

  void CmdVkBindIndexBuffer(VkBuffer buffer, VkDeviceSize offset, VkIndexType index_type) {
    auto& args = *reinterpret_cast<ArgsVkBindIndexBuffer*>(
        WriteCommand(Command::kVkBindIndexBuffer, sizeof(ArgsVkBindIndexBuffer)));
    args.buffer = buffer;
    args.offset = offset;
    args.index_type = index_type;
  }

  void CmdVkBindPipeline(VkPipelineBindPoint pipeline_bind_point, VkPipeline pipeline) {
    auto& args = *reinterpret_cast<ArgsVkBindPipeline*>(
        WriteCommand(Command::kVkBindPipeline, sizeof(ArgsVkBindPipeline)));
    args.pipeline_bind_point = pipeline_bind_point;
    args.pipeline = pipeline;
  }

  /**
   * Binds what |pipeline| holds when the commands are executed, by which time it must be final.
   * Draws are dropped until the next bind if it holds VK_NULL_HANDLE, which a failed creation
   * leaves.
   */
  void CmdVkBindPipelineLate(VkPipelineBindPoint pipeline_bind_point,
                             const std::atomic<VkPipeline>* pipeline) {
    auto& args = *reinterpret_cast<ArgsVkBindPipelineLate*>(
        WriteCommand(Command::kVkBindPipelineLate, sizeof(ArgsVkBindPipelineLate)));
    args.pipeline_bind_point = pipeline_bind_point;
    args.pipeline = pipeline;
  }

  void CmdVkBindVertexBuffers(u32 first_binding, u32 binding_count, const VkBuffer* buffers,
                              const VkDeviceSize* offsets) {
    size_t arguments_size = rex::RoundUpPow2(sizeof(ArgsVkBindVertexBuffers), alignof(VkBuffer));
    size_t buffers_offset = arguments_size;
    arguments_size =
        rex::RoundUpPow2(arguments_size + sizeof(VkBuffer) * binding_count, alignof(VkDeviceSize));
    size_t offsets_offset = arguments_size;
    arguments_size += sizeof(VkDeviceSize) * binding_count;
    u8* args_ptr =
        reinterpret_cast<u8*>(WriteCommand(Command::kVkBindVertexBuffers, arguments_size));
    auto& args = *reinterpret_cast<ArgsVkBindVertexBuffers*>(args_ptr);
    args.first_binding = first_binding;
    args.binding_count = binding_count;
    std::memcpy(args_ptr + buffers_offset, static_cast<const void*>(buffers),
                sizeof(VkBuffer) * binding_count);
    std::memcpy(args_ptr + offsets_offset, offsets, sizeof(VkDeviceSize) * binding_count);
  }

  void CmdVkClearAttachmentsEmplace(u32 attachment_count, VkClearAttachment*& attachments_out,
                                    u32 rect_count, VkClearRect*& rects_out) {
    size_t arguments_size =
        rex::RoundUpPow2(sizeof(ArgsVkClearAttachments), alignof(VkClearAttachment));
    size_t attachments_offset = arguments_size;
    arguments_size = rex::RoundUpPow2(arguments_size + sizeof(VkClearAttachment) * attachment_count,
                                      alignof(VkClearRect));
    size_t rects_offset = arguments_size;
    arguments_size += sizeof(VkClearRect) * rect_count;
    u8* args_ptr =
        reinterpret_cast<u8*>(WriteCommand(Command::kVkClearAttachments, arguments_size));
    auto& args = *reinterpret_cast<ArgsVkClearAttachments*>(args_ptr);
    args.attachment_count = attachment_count;
    args.rect_count = rect_count;
    attachments_out = reinterpret_cast<VkClearAttachment*>(args_ptr + attachments_offset);
    rects_out = reinterpret_cast<VkClearRect*>(args_ptr + rects_offset);
  }
  void CmdVkClearAttachments(u32 attachment_count, const VkClearAttachment* attachments,
                             u32 rect_count, const VkClearRect* rects) {
    VkClearAttachment* attachments_arg;
    VkClearRect* rects_arg;
    CmdVkClearAttachmentsEmplace(attachment_count, attachments_arg, rect_count, rects_arg);
    std::memcpy(attachments_arg, attachments, sizeof(VkClearAttachment) * attachment_count);
    std::memcpy(rects_arg, rects, sizeof(VkClearRect) * rect_count);
  }

  VkImageSubresourceRange* CmdVkClearColorImageEmplace(VkImage image, VkImageLayout image_layout,
                                                       const VkClearColorValue* color,
                                                       u32 range_count) {
    const size_t header_size =
        rex::RoundUpPow2(sizeof(ArgsVkClearColorImage), alignof(VkImageSubresourceRange));
    u8* args_ptr = reinterpret_cast<u8*>(WriteCommand(
        Command::kVkClearColorImage, header_size + sizeof(VkImageSubresourceRange) * range_count));
    auto& args = *reinterpret_cast<ArgsVkClearColorImage*>(args_ptr);
    args.image = image;
    args.image_layout = image_layout;
    args.color = *color;
    args.range_count = range_count;
    return reinterpret_cast<VkImageSubresourceRange*>(args_ptr + header_size);
  }
  void CmdVkClearColorImage(VkImage image, VkImageLayout image_layout,
                            const VkClearColorValue* color, u32 range_count,
                            const VkImageSubresourceRange* ranges) {
    std::memcpy(CmdVkClearColorImageEmplace(image, image_layout, color, range_count), ranges,
                sizeof(VkImageSubresourceRange) * range_count);
  }

  VkBufferCopy* CmdVkCopyBufferEmplace(VkBuffer src_buffer, VkBuffer dst_buffer, u32 region_count) {
    const size_t header_size = rex::RoundUpPow2(sizeof(ArgsVkCopyBuffer), alignof(VkBufferCopy));
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkCopyBuffer, header_size + sizeof(VkBufferCopy) * region_count));
    auto& args = *reinterpret_cast<ArgsVkCopyBuffer*>(args_ptr);
    args.src_buffer = src_buffer;
    args.dst_buffer = dst_buffer;
    args.region_count = region_count;
    return reinterpret_cast<VkBufferCopy*>(args_ptr + header_size);
  }
  void CmdVkCopyBuffer(VkBuffer src_buffer, VkBuffer dst_buffer, u32 region_count,
                       const VkBufferCopy* regions) {
    std::memcpy(CmdVkCopyBufferEmplace(src_buffer, dst_buffer, region_count), regions,
                sizeof(VkBufferCopy) * region_count);
  }

  void CmdVkBeginQuery(VkQueryPool query_pool, u32 query, VkQueryControlFlags flags) {
    auto& args = *reinterpret_cast<ArgsVkBeginQuery*>(
        WriteCommand(Command::kVkBeginQuery, sizeof(ArgsVkBeginQuery)));
    args.query_pool = query_pool;
    args.query = query;
    args.flags = flags;
  }

  VkBufferImageCopy* CmdVkCopyBufferToImageEmplace(VkBuffer src_buffer, VkImage dst_image,
                                                   VkImageLayout dst_image_layout,
                                                   u32 region_count) {
    const size_t header_size =
        rex::RoundUpPow2(sizeof(ArgsVkCopyBufferToImage), alignof(VkBufferImageCopy));
    u8* args_ptr = reinterpret_cast<u8*>(WriteCommand(
        Command::kVkCopyBufferToImage, header_size + sizeof(VkBufferImageCopy) * region_count));
    auto& args = *reinterpret_cast<ArgsVkCopyBufferToImage*>(args_ptr);
    args.src_buffer = src_buffer;
    args.dst_image = dst_image;
    args.dst_image_layout = dst_image_layout;
    args.region_count = region_count;
    return reinterpret_cast<VkBufferImageCopy*>(args_ptr + header_size);
  }
  void CmdVkCopyBufferToImage(VkBuffer src_buffer, VkImage dst_image,
                              VkImageLayout dst_image_layout, u32 region_count,
                              const VkBufferImageCopy* regions) {
    std::memcpy(
        CmdVkCopyBufferToImageEmplace(src_buffer, dst_image, dst_image_layout, region_count),
        regions, sizeof(VkBufferImageCopy) * region_count);
  }

  VkImageBlit* CmdVkBlitImageEmplace(VkImage src_image, VkImageLayout src_image_layout,
                                     VkImage dst_image, VkImageLayout dst_image_layout,
                                     u32 region_count, VkFilter filter) {
    const size_t header_size = rex::RoundUpPow2(sizeof(ArgsVkBlitImage), alignof(VkImageBlit));
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkBlitImage, header_size + sizeof(VkImageBlit) * region_count));
    auto& args = *reinterpret_cast<ArgsVkBlitImage*>(args_ptr);
    args.src_image = src_image;
    args.src_image_layout = src_image_layout;
    args.dst_image = dst_image;
    args.dst_image_layout = dst_image_layout;
    args.region_count = region_count;
    args.filter = filter;
    return reinterpret_cast<VkImageBlit*>(args_ptr + header_size);
  }
  void CmdVkBlitImage(VkImage src_image, VkImageLayout src_image_layout, VkImage dst_image,
                      VkImageLayout dst_image_layout, u32 region_count, const VkImageBlit* regions,
                      VkFilter filter) {
    std::memcpy(CmdVkBlitImageEmplace(src_image, src_image_layout, dst_image, dst_image_layout,
                                      region_count, filter),
                regions, sizeof(VkImageBlit) * region_count);
  }

  VkImageCopy* CmdVkCopyImageEmplace(VkImage src_image, VkImageLayout src_image_layout,
                                     VkImage dst_image, VkImageLayout dst_image_layout,
                                     u32 region_count) {
    const size_t header_size = rex::RoundUpPow2(sizeof(ArgsVkCopyImage), alignof(VkImageCopy));
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkCopyImage, header_size + sizeof(VkImageCopy) * region_count));
    auto& args = *reinterpret_cast<ArgsVkCopyImage*>(args_ptr);
    args.src_image = src_image;
    args.src_image_layout = src_image_layout;
    args.dst_image = dst_image;
    args.dst_image_layout = dst_image_layout;
    args.region_count = region_count;
    return reinterpret_cast<VkImageCopy*>(args_ptr + header_size);
  }
  void CmdVkCopyImage(VkImage src_image, VkImageLayout src_image_layout, VkImage dst_image,
                      VkImageLayout dst_image_layout, u32 region_count,
                      const VkImageCopy* regions) {
    std::memcpy(CmdVkCopyImageEmplace(src_image, src_image_layout, dst_image, dst_image_layout,
                                      region_count),
                regions, sizeof(VkImageCopy) * region_count);
  }

  void CmdVkCopyQueryPoolResults(VkQueryPool query_pool, u32 first_query, u32 query_count,
                                 VkBuffer dst_buffer, VkDeviceSize dst_offset, VkDeviceSize stride,
                                 VkQueryResultFlags flags) {
    auto& args = *reinterpret_cast<ArgsVkCopyQueryPoolResults*>(
        WriteCommand(Command::kVkCopyQueryPoolResults, sizeof(ArgsVkCopyQueryPoolResults)));
    args.query_pool = query_pool;
    args.first_query = first_query;
    args.query_count = query_count;
    args.dst_buffer = dst_buffer;
    args.dst_offset = dst_offset;
    args.stride = stride;
    args.flags = flags;
  }

  void CmdVkDispatch(u32 group_count_x, u32 group_count_y, u32 group_count_z) {
    auto& args = *reinterpret_cast<ArgsVkDispatch*>(
        WriteCommand(Command::kVkDispatch, sizeof(ArgsVkDispatch)));
    args.group_count_x = group_count_x;
    args.group_count_y = group_count_y;
    args.group_count_z = group_count_z;
  }

  void CmdVkDraw(u32 vertex_count, u32 instance_count, u32 first_vertex, u32 first_instance) {
    auto& args = *reinterpret_cast<ArgsVkDraw*>(WriteCommand(Command::kVkDraw, sizeof(ArgsVkDraw)));
    args.vertex_count = vertex_count;
    args.instance_count = instance_count;
    args.first_vertex = first_vertex;
    args.first_instance = first_instance;
  }

  void CmdVkDrawIndexed(u32 index_count, u32 instance_count, u32 first_index, i32 vertex_offset,
                        u32 first_instance) {
    auto& args = *reinterpret_cast<ArgsVkDrawIndexed*>(
        WriteCommand(Command::kVkDrawIndexed, sizeof(ArgsVkDrawIndexed)));
    args.index_count = index_count;
    args.instance_count = instance_count;
    args.first_index = first_index;
    args.vertex_offset = vertex_offset;
    args.first_instance = first_instance;
  }

  // Requires VK_EXT_conditional_rendering.
  void CmdVkBeginConditionalRenderingEXT(VkBuffer buffer, VkDeviceSize offset,
                                         VkConditionalRenderingFlagsEXT flags) {
    auto& args = *reinterpret_cast<ArgsVkBeginConditionalRendering*>(WriteCommand(
        Command::kVkBeginConditionalRendering, sizeof(ArgsVkBeginConditionalRendering)));
    args.buffer = buffer;
    args.offset = offset;
    args.flags = flags;
  }
  void CmdVkEndConditionalRenderingEXT() { WriteCommand(Command::kVkEndConditionalRendering, 0); }

  void CmdVkEndQuery(VkQueryPool query_pool, u32 query) {
    auto& args = *reinterpret_cast<ArgsVkEndQuery*>(
        WriteCommand(Command::kVkEndQuery, sizeof(ArgsVkEndQuery)));
    args.query_pool = query_pool;
    args.query = query;
  }

  void CmdVkEndRenderPass() { WriteCommand(Command::kVkEndRenderPass, 0); }

  void CmdVkFillBuffer(VkBuffer dst_buffer, VkDeviceSize dst_offset, VkDeviceSize size, u32 data) {
    auto& args = *reinterpret_cast<ArgsVkFillBuffer*>(
        WriteCommand(Command::kVkFillBuffer, sizeof(ArgsVkFillBuffer)));
    args.dst_buffer = dst_buffer;
    args.dst_offset = dst_offset;
    args.size = size;
    args.data = data;
  }

  // Requires VK_KHR_dynamic_rendering or Vulkan 1.3.
  void CmdVkBeginRendering(const VkRenderingInfo* rendering_info);
  void CmdVkEndRendering() { WriteCommand(Command::kVkEndRendering, 0); }

  void CmdVkResetQueryPool(VkQueryPool query_pool, u32 first_query, u32 query_count) {
    auto& args = *reinterpret_cast<ArgsVkResetQueryPool*>(
        WriteCommand(Command::kVkResetQueryPool, sizeof(ArgsVkResetQueryPool)));
    args.query_pool = query_pool;
    args.first_query = first_query;
    args.query_count = query_count;
  }

  // pNext of all barriers must be null, except a VkSampleLocationsInfoEXT of an image barrier,
  // which must outlive the execution.
  void CmdVkPipelineBarrier(VkPipelineStageFlags src_stage_mask,
                            VkPipelineStageFlags dst_stage_mask, VkDependencyFlags dependency_flags,
                            u32 memory_barrier_count, const VkMemoryBarrier* memory_barriers,
                            u32 buffer_memory_barrier_count,
                            const VkBufferMemoryBarrier* buffer_memory_barriers,
                            u32 image_memory_barrier_count,
                            const VkImageMemoryBarrier* image_memory_barriers);

  void CmdVkPushConstants(VkPipelineLayout layout, VkShaderStageFlags stage_flags, u32 offset,
                          u32 size, const void* values) {
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkPushConstants, sizeof(ArgsVkPushConstants) + size));
    auto& args = *reinterpret_cast<ArgsVkPushConstants*>(args_ptr);
    args.layout = layout;
    args.stage_flags = stage_flags;
    args.offset = offset;
    args.size = size;
    std::memcpy(args_ptr + sizeof(ArgsVkPushConstants), values, size);
  }

  void CmdVkSetBlendConstants(const f32* blend_constants) {
    auto& args = *reinterpret_cast<ArgsVkSetBlendConstants*>(
        WriteCommand(Command::kVkSetBlendConstants, sizeof(ArgsVkSetBlendConstants)));
    std::memcpy(args.blend_constants, blend_constants, sizeof(f32) * 4);
  }

  void CmdVkSetDepthBias(f32 depth_bias_constant_factor, f32 depth_bias_clamp,
                         f32 depth_bias_slope_factor) {
    auto& args = *reinterpret_cast<ArgsVkSetDepthBias*>(
        WriteCommand(Command::kVkSetDepthBias, sizeof(ArgsVkSetDepthBias)));
    args.depth_bias_constant_factor = depth_bias_constant_factor;
    args.depth_bias_clamp = depth_bias_clamp;
    args.depth_bias_slope_factor = depth_bias_slope_factor;
  }

  /** VK_EXT_depth_bias_control, needs vkCmdSetDepthBias2EXT. */
  void CmdVkSetDepthBias2EXT(f32 depth_bias_constant_factor, f32 depth_bias_clamp,
                             f32 depth_bias_slope_factor,
                             VkDepthBiasRepresentationEXT depth_bias_representation,
                             bool depth_bias_exact) {
    auto& args = *reinterpret_cast<ArgsVkSetDepthBias2EXT*>(
        WriteCommand(Command::kVkSetDepthBias2EXT, sizeof(ArgsVkSetDepthBias2EXT)));
    args.depth_bias_constant_factor = depth_bias_constant_factor;
    args.depth_bias_clamp = depth_bias_clamp;
    args.depth_bias_slope_factor = depth_bias_slope_factor;
    args.depth_bias_representation = depth_bias_representation;
    args.depth_bias_exact = depth_bias_exact ? VK_TRUE : VK_FALSE;
  }

  void CmdVkSetScissor(u32 first_scissor, u32 scissor_count, const VkRect2D* scissors) {
    const size_t header_size = rex::RoundUpPow2(sizeof(ArgsVkSetScissor), alignof(VkRect2D));
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkSetScissor, header_size + sizeof(VkRect2D) * scissor_count));
    auto& args = *reinterpret_cast<ArgsVkSetScissor*>(args_ptr);
    args.first_scissor = first_scissor;
    args.scissor_count = scissor_count;
    std::memcpy(args_ptr + header_size, scissors, sizeof(VkRect2D) * scissor_count);
  }

  void CmdVkSetStencilCompareMask(VkStencilFaceFlags face_mask, u32 compare_mask) {
    auto& args = *reinterpret_cast<ArgsVkSetStencilMaskReference*>(
        WriteCommand(Command::kVkSetStencilCompareMask, sizeof(ArgsVkSetStencilMaskReference)));
    args.face_mask = face_mask;
    args.mask_reference = compare_mask;
  }

  void CmdVkSetStencilReference(VkStencilFaceFlags face_mask, u32 reference) {
    auto& args = *reinterpret_cast<ArgsVkSetStencilMaskReference*>(
        WriteCommand(Command::kVkSetStencilReference, sizeof(ArgsVkSetStencilMaskReference)));
    args.face_mask = face_mask;
    args.mask_reference = reference;
  }

  void CmdVkSetStencilWriteMask(VkStencilFaceFlags face_mask, u32 write_mask) {
    auto& args = *reinterpret_cast<ArgsVkSetStencilMaskReference*>(
        WriteCommand(Command::kVkSetStencilWriteMask, sizeof(ArgsVkSetStencilMaskReference)));
    args.face_mask = face_mask;
    args.mask_reference = write_mask;
  }

  void CmdVkSetViewport(u32 first_viewport, u32 viewport_count, const VkViewport* viewports) {
    const size_t header_size = rex::RoundUpPow2(sizeof(ArgsVkSetViewport), alignof(VkViewport));
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(Command::kVkSetViewport, header_size + sizeof(VkViewport) * viewport_count));
    auto& args = *reinterpret_cast<ArgsVkSetViewport*>(args_ptr);
    args.first_viewport = first_viewport;
    args.viewport_count = viewport_count;
    std::memcpy(args_ptr + header_size, viewports, sizeof(VkViewport) * viewport_count);
  }

 private:
  enum class Command : u8 {
    kVkBeginRenderPass,
    kVkBeginQuery,
    kVkBindDescriptorSets,
    kVkBindIndexBuffer,
    kVkBindPipeline,
    kVkBindPipelineLate,
    kVkBindVertexBuffers,
    kVkBlitImage,
    kVkClearAttachments,
    kVkClearColorImage,
    kVkCopyBuffer,
    kVkCopyBufferToImage,
    kVkCopyImage,
    kVkCopyQueryPoolResults,
    kVkDispatch,
    kVkDraw,
    kVkDrawIndexed,
    kVkEndQuery,
    kVkEndRenderPass,
    kVkFillBuffer,
    kVkBeginRendering,
    kVkEndRendering,
    kVkPipelineBarrier,
    kVkPushConstants,
    kVkResetQueryPool,
    kVkSetBlendConstants,
    kVkSetDepthBias,
    kVkSetDepthBias2EXT,
    kVkSetScissor,
    kVkSetStencilCompareMask,
    kVkSetStencilReference,
    kVkSetStencilWriteMask,
    kVkSetViewport,
    kVkBeginConditionalRendering,
    kVkEndConditionalRendering,
    kVkBeginDebugUtilsLabel,
    kVkEndDebugUtilsLabel,
    kVkInsertDebugUtilsLabel,
  };

  /** A label's length, followed by its characters and a terminating zero. */
  struct ArgsDebugUtilsLabel {
    u32 length;
  };

  void WriteDebugUtilsLabel(Command command, std::string_view label) {
    u8* args_ptr = reinterpret_cast<u8*>(
        WriteCommand(command, sizeof(ArgsDebugUtilsLabel) + label.size() + 1));
    reinterpret_cast<ArgsDebugUtilsLabel*>(args_ptr)->length = static_cast<u32>(label.size());
    std::memcpy(args_ptr + sizeof(ArgsDebugUtilsLabel), label.data(), label.size());
    args_ptr[sizeof(ArgsDebugUtilsLabel) + label.size()] = 0;
  }

  using Stream = gpu::DeferredStream<Command>;
  using CommandHeader = Stream::Header;
  static constexpr size_t kCommandHeaderSizeElements = Stream::kHeaderSizeElements;

  struct ArgsVkBeginRenderPass {
    VkRenderPass render_pass;
    VkFramebuffer framebuffer;
    VkRect2D render_area;
    u32 clear_value_count;
    VkSubpassContents contents;
    const VkSampleLocationsInfoEXT* sample_locations;
    bool has_depth_attachment;
    // Followed by aligned optional VkClearValue[].
    static_assert(alignof(VkClearValue) <= alignof(uintmax_t));
  };

  struct ArgsVkBeginRendering {
    VkRenderingFlags flags;
    VkRect2D render_area;
    u32 layer_count;
    u32 view_mask;
    u32 color_attachment_count;
    bool has_depth_attachment;
    bool has_stencil_attachment;
    // Followed by a VkRenderingAttachmentInfo per color, then depth and stencil if present.
    static_assert(alignof(VkRenderingAttachmentInfo) <= alignof(uintmax_t));
  };

  struct ArgsVkBeginConditionalRendering {
    VkBuffer buffer;
    VkDeviceSize offset;
    VkConditionalRenderingFlagsEXT flags;
  };

  struct ArgsVkBeginQuery {
    VkQueryPool query_pool;
    u32 query;
    VkQueryControlFlags flags;
  };

  struct ArgsVkBindDescriptorSets {
    VkPipelineBindPoint pipeline_bind_point;
    VkPipelineLayout layout;
    u32 first_set;
    u32 descriptor_set_count;
    u32 dynamic_offset_count;
    // Followed by aligned VkDescriptorSet[], optional uint32_t[].
    static_assert(alignof(VkDescriptorSet) <= alignof(uintmax_t));
  };

  struct ArgsVkBindIndexBuffer {
    VkBuffer buffer;
    VkDeviceSize offset;
    VkIndexType index_type;
  };

  struct ArgsVkBindPipeline {
    VkPipelineBindPoint pipeline_bind_point;
    VkPipeline pipeline;
  };

  struct ArgsVkBindPipelineLate {
    VkPipelineBindPoint pipeline_bind_point;
    const std::atomic<VkPipeline>* pipeline;
  };

  struct ArgsVkBindVertexBuffers {
    u32 first_binding;
    u32 binding_count;
    // Followed by aligned VkBuffer[], VkDeviceSize[].
    static_assert(alignof(VkBuffer) <= alignof(uintmax_t));
    static_assert(alignof(VkDeviceSize) <= alignof(uintmax_t));
  };

  struct ArgsVkClearAttachments {
    u32 attachment_count;
    u32 rect_count;
    // Followed by aligned VkClearAttachment[], VkClearRect[].
    static_assert(alignof(VkClearAttachment) <= alignof(uintmax_t));
    static_assert(alignof(VkClearRect) <= alignof(uintmax_t));
  };

  struct ArgsVkClearColorImage {
    VkImage image;
    VkImageLayout image_layout;
    VkClearColorValue color;
    u32 range_count;
    // Followed by aligned VkImageSubresourceRange[].
    static_assert(alignof(VkImageSubresourceRange) <= alignof(uintmax_t));
  };

  struct ArgsVkCopyBuffer {
    VkBuffer src_buffer;
    VkBuffer dst_buffer;
    u32 region_count;
    // Followed by aligned VkBufferCopy[].
    static_assert(alignof(VkBufferCopy) <= alignof(uintmax_t));
  };

  struct ArgsVkBlitImage {
    VkImage src_image;
    VkImageLayout src_image_layout;
    VkImage dst_image;
    VkImageLayout dst_image_layout;
    u32 region_count;
    VkFilter filter;
    // Followed by aligned VkImageBlit[].
    static_assert(alignof(VkImageBlit) <= alignof(uintmax_t));
  };

  struct ArgsVkCopyImage {
    VkImage src_image;
    VkImageLayout src_image_layout;
    VkImage dst_image;
    VkImageLayout dst_image_layout;
    u32 region_count;
    // Followed by aligned VkImageCopy[].
    static_assert(alignof(VkImageCopy) <= alignof(uintmax_t));
  };

  struct ArgsVkCopyBufferToImage {
    VkBuffer src_buffer;
    VkImage dst_image;
    VkImageLayout dst_image_layout;
    u32 region_count;
    // Followed by aligned VkBufferImageCopy[].
    static_assert(alignof(VkBufferImageCopy) <= alignof(uintmax_t));
  };

  struct ArgsVkCopyQueryPoolResults {
    VkQueryPool query_pool;
    u32 first_query;
    u32 query_count;
    VkBuffer dst_buffer;
    VkDeviceSize dst_offset;
    VkDeviceSize stride;
    VkQueryResultFlags flags;
  };

  struct ArgsVkFillBuffer {
    VkBuffer dst_buffer;
    VkDeviceSize dst_offset;
    VkDeviceSize size;
    u32 data;
  };

  struct ArgsVkDispatch {
    u32 group_count_x;
    u32 group_count_y;
    u32 group_count_z;
  };

  struct ArgsVkDraw {
    u32 vertex_count;
    u32 instance_count;
    u32 first_vertex;
    u32 first_instance;
  };

  struct ArgsVkDrawIndexed {
    u32 index_count;
    u32 instance_count;
    u32 first_index;
    i32 vertex_offset;
    u32 first_instance;
  };

  struct ArgsVkEndQuery {
    VkQueryPool query_pool;
    u32 query;
  };

  struct ArgsVkResetQueryPool {
    VkQueryPool query_pool;
    u32 first_query;
    u32 query_count;
  };

  struct ArgsVkPipelineBarrier {
    VkPipelineStageFlags src_stage_mask;
    VkPipelineStageFlags dst_stage_mask;
    VkDependencyFlags dependency_flags;
    u32 memory_barrier_count;
    u32 buffer_memory_barrier_count;
    u32 image_memory_barrier_count;
    // Followed by aligned optional memory, buffer memory and image memory barrier arrays.
    static_assert(alignof(VkMemoryBarrier) <= alignof(uintmax_t));
    static_assert(alignof(VkBufferMemoryBarrier) <= alignof(uintmax_t));
    static_assert(alignof(VkImageMemoryBarrier) <= alignof(uintmax_t));
  };

  struct ArgsVkPushConstants {
    VkPipelineLayout layout;
    VkShaderStageFlags stage_flags;
    u32 offset;
    u32 size;
    // Followed by `size` bytes of values.
  };

  struct ArgsVkSetBlendConstants {
    f32 blend_constants[4];
  };

  struct ArgsVkSetDepthBias {
    f32 depth_bias_constant_factor;
    f32 depth_bias_clamp;
    f32 depth_bias_slope_factor;
  };

  struct ArgsVkSetDepthBias2EXT {
    f32 depth_bias_constant_factor;
    f32 depth_bias_clamp;
    f32 depth_bias_slope_factor;
    VkDepthBiasRepresentationEXT depth_bias_representation;
    VkBool32 depth_bias_exact;
  };

  struct ArgsVkSetScissor {
    u32 first_scissor;
    u32 scissor_count;
    // Followed by aligned VkRect2D[].
    static_assert(alignof(VkRect2D) <= alignof(uintmax_t));
  };

  struct ArgsVkSetStencilMaskReference {
    VkStencilFaceFlags face_mask;
    u32 mask_reference;
  };

  struct ArgsVkSetViewport {
    u32 first_viewport;
    u32 viewport_count;
    // Followed by aligned VkViewport[].
    static_assert(alignof(VkViewport) <= alignof(uintmax_t));
  };

  void* WriteCommand(Command command, size_t arguments_size_bytes);

  const VulkanCommandProcessor& command_processor_;

  /** uintmax_t elements give uint64_t and pointer alignment to all structures. */
  Stream command_stream_;
};

}  // namespace rex::gpu::vulkan
