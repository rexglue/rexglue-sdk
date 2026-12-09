/**
 * @file        tests/unit/gpu/vulkan_rendering_attachments_test.cpp
 * @brief       Vulkan dynamic rendering attachments against the pipeline's declared slots.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/vulkan/rendering_attachments.h"

using rex::u32;
using rex::gpu::vulkan::BuildRenderingAttachments;
using rex::gpu::vulkan::GetRenderingColorAttachmentCount;
using rex::gpu::vulkan::RenderingAttachmentViews;

namespace {

constexpr VkImageLayout kDepthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout kColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

VkImageView FakeView(uintptr_t value) {
  // NOLINTNEXTLINE(performance-no-int-to-ptr): a handle that nothing uses
  return reinterpret_cast<VkImageView>(value);
}

struct Attachments {
  VkRenderingAttachmentInfo color[rex::xenos::kMaxColorRenderTargets];
  VkRenderingAttachmentInfo depth;
  VkRenderingAttachmentInfo stencil;
  u32 color_count;
};

Attachments Build(u32 depth_and_color_used, const RenderingAttachmentViews& views) {
  Attachments a;
  a.color_count = BuildRenderingAttachments(depth_and_color_used, views, kDepthLayout, kColorLayout,
                                            a.color, &a.depth, &a.stencil);
  return a;
}

// Views for every render target the key uses, as the render target cache binds them.
RenderingAttachmentViews ViewsForKey(u32 depth_and_color_used) {
  RenderingAttachmentViews views;
  if (depth_and_color_used & 0b1) {
    views.depth_stencil = FakeView(0x10);
  }
  for (u32 i = 0; i < rex::xenos::kMaxColorRenderTargets; ++i) {
    if (depth_and_color_used & (1u << (1 + i))) {
      views.color[i] = FakeView(0x20 + i);
    }
  }
  return views;
}

}  // namespace

REX_TEST_CASE("The dynamic rendering color count is one past the highest used color slot",
              "[gpu][vulkan]") {
  CHECK(GetRenderingColorAttachmentCount(0b00000) == 0);
  CHECK(GetRenderingColorAttachmentCount(0b00001) == 0);
  CHECK(GetRenderingColorAttachmentCount(0b00010) == 1);
  CHECK(GetRenderingColorAttachmentCount(0b01010) == 3);
  CHECK(GetRenderingColorAttachmentCount(0b10001) == 4);
  CHECK(GetRenderingColorAttachmentCount(0b11111) == 4);
}

REX_TEST_CASE("Every dynamic rendering color slot below the count is a valid attachment",
              "[gpu][vulkan]") {
  // A VkRenderingInfo color array element must be a valid structure even with no view.
  for (u32 key = 0; key < 32; ++key) {
    CAPTURE(key);
    Attachments a = Build(key, ViewsForKey(key));
    REQUIRE(a.color_count == GetRenderingColorAttachmentCount(key));
    for (u32 i = 0; i < rex::xenos::kMaxColorRenderTargets; ++i) {
      CAPTURE(i);
      if (i >= a.color_count) {
        CHECK(a.color[i].sType == VkStructureType(0));
        continue;
      }
      CHECK(a.color[i].sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
      CHECK(a.color[i].pNext == nullptr);
      CHECK(a.color[i].resolveMode == VK_RESOLVE_MODE_NONE);
      if (key & (1u << (1 + i))) {
        CHECK(a.color[i].imageView == FakeView(0x20 + i));
        CHECK(a.color[i].imageLayout == kColorLayout);
        CHECK(a.color[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
        CHECK(a.color[i].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      } else {
        CHECK(a.color[i].imageView == VK_NULL_HANDLE);
      }
    }
  }
}

REX_TEST_CASE("A gap between dynamic rendering color slots has no view", "[gpu][vulkan]") {
  // Color 0 and 2 bound, color 1 masked out.
  Attachments a = Build(0b01010, ViewsForKey(0b01010));
  REQUIRE(a.color_count == 3);
  CHECK(a.color[0].imageView == FakeView(0x20));
  CHECK(a.color[1].sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
  CHECK(a.color[1].imageView == VK_NULL_HANDLE);
  CHECK(a.color[2].imageView == FakeView(0x22));
  CHECK(a.depth.sType == VkStructureType(0));
  CHECK(a.stencil.sType == VkStructureType(0));
}

REX_TEST_CASE("Dynamic rendering slots follow the key even without a bound view", "[gpu][vulkan]") {
  // The pipeline declares its slots from the key alone, so the begin info must too.
  RenderingAttachmentViews views;
  views.color[0] = FakeView(0x20);
  Attachments a = Build(0b10011, views);
  REQUIRE(a.color_count == 4);
  CHECK(a.color[0].imageView == FakeView(0x20));
  CHECK(a.color[3].sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
  CHECK(a.color[3].imageView == VK_NULL_HANDLE);
  CHECK(a.color[3].imageLayout == VK_IMAGE_LAYOUT_UNDEFINED);
  CHECK(a.depth.sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
  CHECK(a.depth.imageView == VK_NULL_HANDLE);
  CHECK(a.stencil.sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
}

REX_TEST_CASE("Dynamic rendering depth and stencil share the depth view", "[gpu][vulkan]") {
  Attachments a = Build(0b00001, ViewsForKey(0b00001));
  CHECK(a.color_count == 0);
  CHECK(a.depth.sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
  CHECK(a.depth.imageView == FakeView(0x10));
  CHECK(a.depth.imageLayout == kDepthLayout);
  CHECK(a.stencil.imageView == FakeView(0x10));
  CHECK(a.stencil.imageLayout == kDepthLayout);
}
