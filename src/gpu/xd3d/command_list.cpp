/**
 * @file        gpu/xd3d/command_list.cpp
 * @brief       A command list with its render pass and barrier tracking
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/command_list.h"

#include <algorithm>
#include <cstring>

#include "gpu/xd3d/host_device.h"
#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

bool CommandList::Init(HostDevice& device, nri::Buffer& zero_buffer) {
  const NRIFunctions& nri = GetNRI();
  zero_buffer_ = &zero_buffer;
  vulkan_ = device.IsVulkan();

  nri::CommandAllocator* allocator = nullptr;
  if (nri.CreateCommandAllocator(device.GetQueue(), allocator) != nri::Result::SUCCESS) {
    return false;
  }
  allocator_.reset(allocator);

  nri::CommandBuffer* buffer = nullptr;
  if (nri.CreateCommandBuffer(*allocator, buffer) != nri::Result::SUCCESS) {
    return false;
  }
  buffer_.reset(buffer);
  return true;
}

bool CommandList::Begin(const nri::DescriptorPool& pool) {
  const NRIFunctions& nri = GetNRI();
  colors_ = {};
  color_count_ = 0;
  depth_ = {};
  pass_open_ = false;
  clear_colors_ = {};
  clear_depth_.reset();
  clear_stencil_.reset();
  viewport_.reset();
  scissor_.reset();
  pipeline_ = nullptr;
  stencil_reference_.reset();
  blend_constants_.reset();
  vertex_buffers_ = {};
  index_buffer_ = {};
  root_descriptors_ = {};
  root_addresses_ = {};
  texture_barriers_.clear();
  buffer_barriers_.clear();
  nri.ResetCommandAllocator(*allocator_);
  return nri.BeginCommandBuffer(*buffer_, &pool) == nri::Result::SUCCESS;
}

bool CommandList::End() {
  UnbindTargets();
  FlushBarriers();
  return GetNRI().EndCommandBuffer(*buffer_) == nri::Result::SUCCESS;
}

void CommandList::SetTargets(const Attachment& color, const Attachment& depth) {
  SetTargets(std::span<const Attachment>(&color, color ? 1u : 0u), depth);
}

void CommandList::SetTargets(std::span<const Attachment> colors, const Attachment& depth) {
  std::array<Attachment, kMaxColorTargets> bound{};
  u32 count = 0;
  while (count < colors.size() && count < kMaxColorTargets && colors[count]) {
    bound[count] = colors[count];
    ++count;
  }
  if (bound == colors_ && depth == depth_) {
    return;
  }
  FlushClears();
  ClosePass();
  colors_ = bound;
  color_count_ = count;
  depth_ = depth;
  ++bind_count_;
}

void CommandList::UnbindTarget(const nri::Texture* texture) {
  const auto uses = [texture](const Attachment& target) { return target.texture == texture; };
  if (texture != nullptr && (std::ranges::any_of(colors_, uses) || depth_.texture == texture)) {
    UnbindTargets();
  }
}

void CommandList::ClearColor(u32 target, const nri::Color32f& color) {
  if (target >= color_count_) {
    return;
  }
  if (!pass_open_) {
    clear_colors_[target] = color;
    return;
  }
  nri::ClearAttachmentDesc clear{};
  clear.value.color.f = color;
  clear.planes = nri::PlaneBits::COLOR;
  clear.colorAttachmentIndex = static_cast<u8>(target);
  GetNRI().CmdClearAttachments(*buffer_, &clear, 1, nullptr, 0);
}

void CommandList::ClearDepthStencil(std::optional<f32> depth, std::optional<u8> stencil) {
  if (!depth_) {
    return;
  }
  if (!depth_.has_stencil) {
    stencil.reset();
  }
  if (!depth && !stencil) {
    return;
  }
  if (!pass_open_) {
    if (depth) {
      clear_depth_ = depth;
    }
    if (stencil) {
      clear_stencil_ = stencil;
    }
    return;
  }
  nri::ClearAttachmentDesc clear{};
  clear.value.depthStencil = {depth.value_or(0.0f), stencil.value_or(u8{0})};
  clear.planes = depth && stencil ? nri::PlaneBits::DEPTH | nri::PlaneBits::STENCIL
                 : depth          ? nri::PlaneBits::DEPTH
                                  : nri::PlaneBits::STENCIL;
  GetNRI().CmdClearAttachments(*buffer_, &clear, 1, nullptr, 0);
}

void CommandList::ClearRects(std::span<const nri::ClearAttachmentDesc> clears,
                             std::span<const nri::Rect> rects) {
  if (clears.empty() || rects.empty()) {
    return;
  }
  OpenPass();
  if (pass_open_) {
    GetNRI().CmdClearAttachments(*buffer_, clears.data(), static_cast<u32>(clears.size()),
                                 rects.data(), static_cast<u32>(rects.size()));
  }
}

void CommandList::Transition(nri::Texture* texture, nri::AccessLayoutStage& state,
                             const nri::AccessLayoutStage& after) {
  if (texture == nullptr) {
    return;
  }
  const auto uses = [texture](const Attachment& target) { return target.texture == texture; };
  if (std::ranges::any_of(colors_, uses) || depth_.texture == texture) {
    FlushClears();
  }
  if (state.layout == after.layout) {
    return;
  }
  ClosePass();
  QueueBarrier(texture, state, after);
}

void CommandList::Transition(HostTextureBase& texture, const nri::AccessLayoutStage& after) {
  texture.content_undefined = false;
  Transition(texture.texture.get(), texture.state, after);
}

void CommandList::Transition(nri::Buffer* buffer, const nri::AccessStage& before,
                             const nri::AccessStage& after) {
  ClosePass();
  buffer_barriers_.push_back(
      {.buffer = buffer, .before = before, .after = after, .srcQueue = {}, .dstQueue = {}});
}

void CommandList::QueueBarrier(nri::Texture* texture, nri::AccessLayoutStage& state,
                               const nri::AccessLayoutStage& after) {
  const auto pending =
      std::ranges::find(texture_barriers_, texture, &nri::TextureBarrierDesc::texture);
  // Vulkan orders two passes on one target only through a barrier.
  const bool orders_passes = vulkan_ && (after.layout == kStateColorWrite.layout ||
                                         after.layout == kStateDepthWrite.layout);
  if (state.layout == after.layout) {
    if (orders_passes && pending == texture_barriers_.end()) {
      texture_barriers_.push_back(MakeTextureBarrier(texture, state, after));
    }
    return;
  }
  if (pending == texture_barriers_.end()) {
    texture_barriers_.push_back(MakeTextureBarrier(texture, state, after));
  } else if (pending->before.layout == after.layout && !orders_passes) {
    texture_barriers_.erase(pending);
  } else {
    pending->after = after;
  }
  state = after;
  ++transition_count_;
}

void CommandList::CopyTexture(nri::Texture* destination, nri::Texture* source,
                              const nri::TextureRegionDesc* destination_region,
                              const nri::TextureRegionDesc* source_region) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdCopyTexture(*buffer_, *destination, destination_region, *source, source_region);
}

void CommandList::CopyBuffer(const BufferRef& destination, const BufferRef& source, u64 size) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdCopyBuffer(*buffer_, *destination.buffer, destination.offset, *source.buffer,
                         source.offset, size);
}

void CommandList::ZeroBuffer(const BufferRef& destination, u64 size) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdZeroBuffer(*buffer_, *destination.buffer, destination.offset, size);
}

void CommandList::UploadTexture(nri::Texture* destination, const nri::TextureRegionDesc& region,
                                nri::Buffer* source, const nri::TextureDataLayoutDesc& data) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdUploadBufferToTexture(*buffer_, *destination, region, *source, data);
}

void CommandList::SetPipelineLayout(const nri::PipelineLayout& layout) {
  root_descriptors_ = {};
  root_addresses_ = {};
  GetNRI().CmdSetPipelineLayout(*buffer_, nri::BindPoint::GRAPHICS, layout);
}

void CommandList::SetDescriptorSet(u32 index, const nri::DescriptorSet* set) {
  GetNRI().CmdSetDescriptorSet(*buffer_,
                               {.setIndex = index, .descriptorSet = set, .bindPoint = {}});
}

void CommandList::SetRootDescriptor(u32 index, nri::Descriptor* view, u32 offset) {
  if (index < kMaxRootDescriptors) {
    const RootDescriptor root{.view = view, .offset = offset};
    if (view != nullptr && root_descriptors_[index] == root) {
      return;
    }
    root_descriptors_[index] = root;
  }
  GetNRI().CmdSetRootDescriptor(
      *buffer_,
      {.rootDescriptorIndex = index, .descriptor = view, .offset = offset, .bindPoint = {}});
}

void CommandList::SetRootConstants(u32 index, const void* data, u32 size, u32 offset) {
  if (vulkan_ && offset < sizeof(root_addresses_)) {
    u64& bound = root_addresses_[offset / sizeof(u64)];
    if (size != sizeof(u64) || offset % sizeof(u64) != 0) {
      root_addresses_ = {};
    } else if (bound != 0 && std::memcmp(&bound, data, sizeof(u64)) == 0) {
      return;
    } else {
      std::memcpy(&bound, data, sizeof(u64));
    }
  }
  GetNRI().CmdSetRootConstants(
      *buffer_,
      {.rootConstantIndex = index, .data = data, .size = size, .offset = offset, .bindPoint = {}});
}

void CommandList::SetPipeline(const nri::Pipeline& pipeline) {
  if (pipeline_ == &pipeline) {
    return;
  }
  pipeline_ = &pipeline;
  ++bind_count_;
  if (vulkan_) {
    stencil_reference_.reset();
    blend_constants_.reset();
    vertex_buffers_ = {};
  }
  GetNRI().CmdSetPipeline(*buffer_, pipeline);
}

void CommandList::SetViewport(const nri::Viewport& viewport) {
  if (viewport_ && viewport_->x == viewport.x && viewport_->y == viewport.y &&
      viewport_->width == viewport.width && viewport_->height == viewport.height &&
      viewport_->depthMin == viewport.depthMin && viewport_->depthMax == viewport.depthMax) {
    return;
  }
  viewport_ = viewport;
  ++bind_count_;
  nri::Viewport adjusted = viewport;
  adjusted.originBottomLeft = vulkan_;
  GetNRI().CmdSetViewports(*buffer_, &adjusted, 1);
}

void CommandList::SetScissor(const nri::Rect& rect) {
  if (scissor_ && scissor_->x == rect.x && scissor_->y == rect.y && scissor_->width == rect.width &&
      scissor_->height == rect.height) {
    return;
  }
  scissor_ = rect;
  ++bind_count_;
  GetNRI().CmdSetScissors(*buffer_, &rect, 1);
}

void CommandList::SetFullViewport(u32 width, u32 height) {
  SetViewport({.x = {},
               .y = {},
               .width = static_cast<f32>(width),
               .height = static_cast<f32>(height),
               .depthMin = {},
               .depthMax = 1.0f,
               .originBottomLeft = {}});
  SetScissor({.x = {},
              .y = {},
              .width = static_cast<nri::Dim_t>(width),
              .height = static_cast<nri::Dim_t>(height)});
}

void CommandList::SetStencilReference(u8 reference) {
  if (stencil_reference_ == reference) {
    return;
  }
  stencil_reference_ = reference;
  ++bind_count_;
  GetNRI().CmdSetStencilReference(*buffer_, reference, reference);
}

void CommandList::SetBlendConstants(const nri::Color32f& color) {
  if (blend_constants_ && blend_constants_->x == color.x && blend_constants_->y == color.y &&
      blend_constants_->z == color.z && blend_constants_->w == color.w) {
    return;
  }
  blend_constants_ = color;
  ++bind_count_;
  GetNRI().CmdSetBlendConstants(*buffer_, color);
}

void CommandList::SetVertexBuffers(u32 first, std::span<const nri::VertexBufferDesc> views) {
  const u32 count = std::min(static_cast<u32>(views.size()), kMaxVertexStreams - first);
  bool changed = false;
  for (u32 i = 0; i < count; ++i) {
    std::optional<nri::VertexBufferDesc>& bound = vertex_buffers_[first + i];
    if (!bound || bound->buffer != views[i].buffer || bound->offset != views[i].offset ||
        bound->stride != views[i].stride) {
      bound = views[i];
      changed = true;
    }
  }
  if (!changed) {
    return;
  }
  if (!vulkan_) {
    GetNRI().CmdSetVertexBuffers(*buffer_, first, views.data(), count);
    return;
  }
  std::array<nri::VertexBufferDesc, kMaxVertexStreams> bound{};
  for (u32 i = 0; i < count; ++i) {
    bound[i] = views[i];
    if (bound[i].buffer == nullptr) {
      bound[i] = {.buffer = zero_buffer_, .offset = {}, .stride = {}};
    }
  }
  GetNRI().CmdSetVertexBuffers(*buffer_, first, bound.data(), count);
}

void CommandList::SetIndexBuffer(const BufferRef& indices, nri::IndexType type) {
  if (index_buffer_ == indices && index_type_ == type) {
    return;
  }
  index_buffer_ = indices;
  index_type_ = type;
  GetNRI().CmdSetIndexBuffer(*buffer_, *indices.buffer, indices.offset, type);
}

void CommandList::Draw(const nri::DrawDesc& draw) {
  OpenPass();
  if (pass_open_) {
    GetNRI().CmdDraw(*buffer_, draw);
  }
}

void CommandList::DrawIndexed(const nri::DrawIndexedDesc& draw) {
  OpenPass();
  if (pass_open_) {
    GetNRI().CmdDrawIndexed(*buffer_, draw);
  }
}

bool CommandList::BeginPass() {
  OpenPass();
  return pass_open_;
}

void CommandList::BeginEvent(const char* name) {
  GetNRI().CmdBeginAnnotation(*buffer_, name, nri::BGRA_UNUSED);
}

void CommandList::EndEvent() {
  GetNRI().CmdEndAnnotation(*buffer_);
}

void CommandList::ResetQueries(nri::QueryPool& pool, u32 first, u32 count) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdResetQueries(*buffer_, pool, first, count);
}

void CommandList::EndQuery(nri::QueryPool& pool, u32 index) {
  GetNRI().CmdEndQuery(*buffer_, pool, index);
}

void CommandList::CopyQueries(const nri::QueryPool& pool, u32 first, u32 count,
                              const BufferRef& destination) {
  ClosePassAndFlushBarriers();
  GetNRI().CmdCopyQueries(*buffer_, pool, first, count, *destination.buffer, destination.offset);
}

bool CommandList::IsContentUndefined(const Attachment& target) const {
  if (target.state->layout == nri::Layout::UNDEFINED) {
    return true;
  }
  const auto pending =
      std::ranges::find(texture_barriers_, target.texture, &nri::TextureBarrierDesc::texture);
  return pending != texture_barriers_.end() && pending->before.layout == nri::Layout::UNDEFINED;
}

bool CommandList::HasTarget() const {
  return color_count_ != 0 || depth_;
}

void CommandList::OpenPass() {
  if (pass_open_ || !HasTarget()) {
    return;
  }

  std::array<nri::AttachmentDesc, kMaxColorTargets> colors{};
  nri::RenderingDesc pass{};
  for (u32 i = 0; i < color_count_; ++i) {
    if (IsContentUndefined(colors_[i]) && !clear_colors_[i]) {
      clear_colors_[i] = nri::Color32f{};
    }
    QueueBarrier(colors_[i].texture, *colors_[i].state, kStateColorWrite);
    colors[i].descriptor = colors_[i].view;
    if (const std::optional<nri::Color32f> clear = clear_colors_[i]) {
      colors[i].loadOp = nri::LoadOp::CLEAR;
      colors[i].clearValue.color.f = *clear;
    }
  }
  if (color_count_ != 0) {
    pass.colors = colors.data();
    pass.colorNum = color_count_;
  }
  if (depth_) {
    if (IsContentUndefined(depth_)) {
      if (!clear_depth_) {
        clear_depth_ = 1.0f;
      }
      if (!clear_stencil_) {
        clear_stencil_ = u8{0};
      }
    }
    QueueBarrier(depth_.texture, *depth_.state, kStateDepthWrite);
    pass.depth.descriptor = depth_.view;
    if (clear_depth_) {
      pass.depth.loadOp = nri::LoadOp::CLEAR;
      pass.depth.clearValue.depthStencil.depth = *clear_depth_;
    }
    if (depth_.has_stencil) {
      pass.stencil.descriptor = depth_.view;
      if (clear_stencil_) {
        pass.stencil.loadOp = nri::LoadOp::CLEAR;
        pass.stencil.clearValue.depthStencil.stencil = *clear_stencil_;
      }
    }
  }
  clear_colors_ = {};
  clear_depth_.reset();
  clear_stencil_.reset();
  FlushBarriers();
  GetNRI().CmdBeginRendering(*buffer_, pass);
  pass_open_ = true;
}

void CommandList::ClosePass() {
  if (!pass_open_) {
    return;
  }
  GetNRI().CmdEndRendering(*buffer_);
  pass_open_ = false;
  ++bind_count_;
}

void CommandList::FlushClears() {
  const bool colors =
      std::ranges::any_of(clear_colors_, [](const auto& clear) { return clear.has_value(); });
  if (colors || clear_depth_ || clear_stencil_) {
    OpenPass();
    ClosePass();
  }
}

void CommandList::FlushBarriers() {
  if (texture_barriers_.empty() && buffer_barriers_.empty()) {
    return;
  }
  nri::BarrierDesc barriers{};
  barriers.buffers = buffer_barriers_.data();
  barriers.bufferNum = static_cast<u32>(buffer_barriers_.size());
  barriers.textures = texture_barriers_.data();
  barriers.textureNum = static_cast<u32>(texture_barriers_.size());
  GetNRI().CmdBarrier(*buffer_, barriers);
  texture_barriers_.clear();
  buffer_barriers_.clear();
}

void CommandList::ClosePassAndFlushBarriers() {
  ClosePass();
  FlushBarriers();
}

}  // namespace rex::gpu::xd3d
