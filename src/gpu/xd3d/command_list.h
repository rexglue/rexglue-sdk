/**
 * @file        gpu/xd3d/command_list.h
 * @brief       A command list with its render pass and barrier tracking
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <rex/types.h>
#include <rex/utility.h>

#include "gpu/xd3d/nri.h"

namespace rex::gpu::xd3d {

class HostDevice;
struct HostTextureBase;

inline constexpr nri::AccessLayoutStage kStateUndefined{
    nri::AccessBits::NONE, nri::Layout::UNDEFINED, nri::StageBits::NONE};
inline constexpr nri::AccessLayoutStage kStateShaderRead{
    nri::AccessBits::SHADER_RESOURCE, nri::Layout::SHADER_RESOURCE,
    nri::StageBits::VERTEX_SHADER | nri::StageBits::FRAGMENT_SHADER};
inline constexpr nri::AccessLayoutStage kStateColorWrite{nri::AccessBits::COLOR_ATTACHMENT,
                                                         nri::Layout::COLOR_ATTACHMENT,
                                                         nri::StageBits::COLOR_ATTACHMENT};
inline constexpr nri::AccessLayoutStage kStateDepthWrite{nri::AccessBits::DEPTH_STENCIL_ATTACHMENT,
                                                         nri::Layout::DEPTH_STENCIL_ATTACHMENT,
                                                         nri::StageBits::DEPTH_STENCIL_ATTACHMENT};
inline constexpr nri::AccessLayoutStage kStateCopySource{
    nri::AccessBits::COPY_SOURCE, nri::Layout::COPY_SOURCE, nri::StageBits::COPY};
inline constexpr nri::AccessLayoutStage kStateCopyDestination{
    nri::AccessBits::COPY_DESTINATION, nri::Layout::COPY_DESTINATION, nri::StageBits::COPY};
inline constexpr nri::AccessLayoutStage kStatePresent{nri::AccessBits::NONE, nri::Layout::PRESENT,
                                                      nri::StageBits::NONE};

struct BufferRef {
  nri::Buffer* buffer = nullptr;
  u64 offset = 0;

  bool operator==(const BufferRef&) const = default;
};

// The state must stay valid while the attachment is bound.
struct Attachment {
  nri::Texture* texture = nullptr;
  nri::Descriptor* view = nullptr;
  nri::AccessLayoutStage* state = nullptr;
  bool has_stencil = false;

  explicit operator bool() const { return texture != nullptr; }
  bool operator==(const Attachment&) const = default;
};

enum class CommandType : u16 {
  kEndList,
  kPipelineLayout,
  kDescriptorSet,
  kRootDescriptor,
  kRootConstants,
  kPipeline,
  kViewport,
  kScissor,
  kStencilReference,
  kBlendConstants,
  kVertexBuffers,
  kIndexBuffer,
  kDraw,
  kDrawIndexed,
  kClear,
  kBeginRendering,
  kEndRendering,
  kBarrier,
  kCopyTexture,
  kCopyBuffer,
  kZeroBuffer,
  kUploadTexture,
  kBeginAnnotation,
  kEndAnnotation,
  kResetQueries,
  kBeginQuery,
  kBeginNativeQuery,
  kEndQuery,
  kCopyQueries,
};

struct alignas(8) CommandHeader {
  CommandType type;
  u16 count;
  // Bytes of the record with this header, a multiple of 8.
  u32 size;
};
static_assert(sizeof(CommandHeader) == 8);

// Runs on the thread that calls NRI.
using NativeQueryBegin = void (*)(const void* context, nri::CommandBuffer& buffer, u32 index);

// Not thread safe. Each command is a record that is turned into its NRI call.
class CommandList : public NonCopyable {
 public:
  [[nodiscard]] bool Init(HostDevice& device, nri::Buffer& zero_buffer);

  [[nodiscard]] bool Begin(const nri::DescriptorPool& pool);
  [[nodiscard]] bool End();

  nri::CommandBuffer* Buffer() const { return buffer_.get(); }

  u64 GetTransitionCount() const { return transition_count_; }
  // Raised when a target, the pipeline, the viewport, the scissor rectangle, the stencil reference
  // or the blend constants change, and when a pass ends.
  u64 GetBindCount() const { return bind_count_; }

  void SetTargets(const Attachment& color, const Attachment& depth);
  void SetTargets(std::span<const Attachment> colors, const Attachment& depth);
  void UnbindTargets() { SetTargets(std::span<const Attachment>{}, {}); }
  void UnbindTarget(const nri::Texture* texture);

  void ClearColor(u32 target, const nri::Color32f& color);
  void ClearDepthStencil(std::optional<f32> depth, std::optional<u8> stencil);
  void ClearRects(std::span<const nri::ClearAttachmentDesc> clears,
                  std::span<const nri::Rect> rects);

  void Transition(nri::Texture* texture, nri::AccessLayoutStage& state,
                  const nri::AccessLayoutStage& after);
  void Transition(HostTextureBase& texture, const nri::AccessLayoutStage& after);
  void Transition(nri::Buffer* buffer, const nri::AccessStage& before,
                  const nri::AccessStage& after);

  void CopyTexture(nri::Texture* destination, nri::Texture* source,
                   const nri::TextureRegionDesc* destination_region = nullptr,
                   const nri::TextureRegionDesc* source_region = nullptr);
  void CopyBuffer(const BufferRef& destination, const BufferRef& source, u64 size);
  void ZeroBuffer(const BufferRef& destination, u64 size);
  void UploadTexture(nri::Texture* destination, const nri::TextureRegionDesc& region,
                     nri::Buffer* source, const nri::TextureDataLayoutDesc& data);

  void SetPipelineLayout(const nri::PipelineLayout& layout);
  void SetDescriptorSet(u32 index, const nri::DescriptorSet* set);
  void SetRootDescriptor(u32 index, nri::Descriptor* view, u32 offset) {
    if (index < kMaxRootDescriptors) {
      const RootDescriptor root{.view = view, .offset = offset};
      if (view != nullptr && root_descriptors_[index] == root) {
        return;
      }
      root_descriptors_[index] = root;
    }
    BindRootDescriptor(index, view, offset);
  }
  void SetRootConstants(u32 index, const void* data, u32 size, u32 offset);
  void SetPipeline(const nri::Pipeline& pipeline);
  void SetViewport(const nri::Viewport& viewport);
  void SetScissor(const nri::Rect& rect);
  void SetFullViewport(u32 width, u32 height);
  void SetStencilReference(u8 reference);
  void SetBlendConstants(const nri::Color32f& color);
  void SetVertexBuffers(u32 first, std::span<const nri::VertexBufferDesc> views);
  void SetIndexBuffer(const BufferRef& indices, nri::IndexType type);
  void Draw(const nri::DrawDesc& draw);
  void DrawIndexed(const nri::DrawIndexedDesc& draw);
  bool BeginPass();
  void ClosePassAndFlushBarriers();

  void BeginEvent(const char* name);
  void EndEvent();

  void ResetQueries(nri::QueryPool& pool, u32 first, u32 count);
  void BeginQuery(nri::QueryPool& pool, u32 index);
  // The context must stay valid until the list is submitted.
  void BeginNativeQuery(NativeQueryBegin begin, const void* context, u32 index);
  void EndQuery(nri::QueryPool& pool, u32 index);
  void CopyQueries(const nri::QueryPool& pool, u32 first, u32 count, const BufferRef& destination);

 private:
  static constexpr u32 kMaxColorTargets = 4;
  static constexpr u32 kMaxVertexStreams = 16;
  static constexpr u32 kMaxRootDescriptors = 3;

  struct RootDescriptor {
    const nri::Descriptor* view = nullptr;
    u32 offset = 0;

    bool operator==(const RootDescriptor&) const = default;
  };

  // A record with extra bytes after it. Finish follows when its fields are set.
  template <typename T>
  T* Add(size_t extra = 0);
  // False when a command buffer did not end.
  bool Finish(const CommandHeader& header);
  void AddClear(std::span<const nri::ClearAttachmentDesc> clears, std::span<const nri::Rect> rects);
  void BindRootDescriptor(u32 index, nri::Descriptor* view, u32 offset);
  void QueueBarrier(nri::Texture* texture, nri::AccessLayoutStage& state,
                    const nri::AccessLayoutStage& after);
  bool IsContentUndefined(const Attachment& target) const;
  bool HasTarget() const;
  void OpenPass();
  void ClosePass();
  void FlushClears();
  void FlushBarriers();
  NRIPtr<nri::CommandAllocator> allocator_;
  NRIPtr<nri::CommandBuffer> buffer_;
  nri::Buffer* zero_buffer_ = nullptr;
  std::vector<u64> record_;
  bool vulkan_ = false;
  u64 transition_count_ = 0;
  u64 bind_count_ = 0;

  std::array<Attachment, kMaxColorTargets> colors_{};
  u32 color_count_ = 0;
  Attachment depth_;
  bool pass_open_ = false;
  std::array<std::optional<nri::Color32f>, kMaxColorTargets> clear_colors_{};
  std::optional<f32> clear_depth_;
  std::optional<u8> clear_stencil_;
  // As the command buffer holds them.
  std::optional<nri::Viewport> viewport_;
  std::optional<nri::Rect> scissor_;
  const nri::Pipeline* pipeline_ = nullptr;
  std::optional<u8> stencil_reference_;
  std::optional<nri::Color32f> blend_constants_;
  std::array<std::optional<nri::VertexBufferDesc>, kMaxVertexStreams> vertex_buffers_{};
  BufferRef index_buffer_;
  nri::IndexType index_type_ = nri::IndexType::UINT16;
  std::array<RootDescriptor, kMaxRootDescriptors> root_descriptors_{};
  std::array<u64, kMaxRootDescriptors> root_addresses_{};  // Vulkan only

  std::vector<nri::TextureBarrierDesc> texture_barriers_;
  std::vector<nri::BufferBarrierDesc> buffer_barriers_;
};

}  // namespace rex::gpu::xd3d
