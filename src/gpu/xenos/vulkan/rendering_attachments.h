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
 * @modified    Rien Gupta, 2026 - Moved the dynamic rendering attachment setup out of
 *                                 VulkanRenderTargetCache
 */

#pragma once

#include <bit>

#include <rex/types.h>
#include <rex/xenos/state.h>

// The same core header configuration as gpu/xenos/host/vulkan/api.h, without the platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan_core.h>

namespace rex::gpu::vulkan {

/** Color attachment count of a render pass key's depth_and_color_used (bit 0 depth, 1-4 color). */
constexpr u32 GetRenderingColorAttachmentCount(u32 depth_and_color_used) {
  return static_cast<u32>(std::bit_width((depth_and_color_used >> 1) & 0b1111));
}

/** Image views of the host render targets bound for a draw, VK_NULL_HANDLE where none is. */
struct RenderingAttachmentViews {
  VkImageView depth_stencil = VK_NULL_HANDLE;
  VkImageView color[xenos::kMaxColorRenderTargets] = {};
};

inline VkRenderingAttachmentInfo MakeRenderingAttachment(VkImageView view, VkImageLayout layout) {
  VkRenderingAttachmentInfo attachment = {};
  attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
  attachment.imageView = view;
  attachment.imageLayout = view != VK_NULL_HANDLE ? layout : VK_IMAGE_LAYOUT_UNDEFINED;
  attachment.resolveMode = VK_RESOLVE_MODE_NONE;
  attachment.resolveImageView = VK_NULL_HANDLE;
  attachment.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  return attachment;
}

/**
 * Dynamic rendering attachments for a render pass key's depth_and_color_used. The slots match what
 * the pipelines declare for the key: every color slot below the returned count, and depth and
 * stencil if bit 0 is set, is a valid attachment, with VK_NULL_HANDLE where no view is bound.
 * A depth or stencil attachment left zeroed (sType 0) is not used.
 */
inline u32 BuildRenderingAttachments(u32 depth_and_color_used,
                                     const RenderingAttachmentViews& views,
                                     VkImageLayout depth_layout, VkImageLayout color_layout,
                                     VkRenderingAttachmentInfo* color_attachments,
                                     VkRenderingAttachmentInfo* depth_attachment,
                                     VkRenderingAttachmentInfo* stencil_attachment) {
  *depth_attachment = {};
  *stencil_attachment = {};
  if (depth_and_color_used & 0b1) {
    *depth_attachment = MakeRenderingAttachment(views.depth_stencil, depth_layout);
    *stencil_attachment = *depth_attachment;
  }
  u32 color_attachment_count = GetRenderingColorAttachmentCount(depth_and_color_used);
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    color_attachments[i] = {};
    if (i >= color_attachment_count) {
      continue;
    }
    // Unused slots below the count still need a valid structure, with no view.
    color_attachments[i] = MakeRenderingAttachment(
        (depth_and_color_used & (1u << (1 + i))) ? views.color[i] : VK_NULL_HANDLE, color_layout);
  }
  return color_attachment_count;
}

}  // namespace rex::gpu::vulkan
