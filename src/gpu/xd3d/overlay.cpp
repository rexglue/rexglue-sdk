/**
 * @file        gpu/xd3d/overlay.cpp
 * @brief       Draws the overlays over the present image
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <imgui.h>

#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace shaders {

#if REX_PLATFORM_WIN32
namespace dxbc {
using BYTE = unsigned char;
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/overlay_ps.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/overlay_vs.h"
}  // namespace dxbc
#endif

namespace spirv {
#include "gpu/xd3d/shaders/vulkan_spirv/overlay_ps.h"
#include "gpu/xd3d/shaders/vulkan_spirv/overlay_vs.h"
}  // namespace spirv

}  // namespace shaders

namespace {

constexpr u32 kUploadRowAlignment = 256;
constexpr u32 kUploadPlacementAlignment = 512;

struct OverlayConstants {
  std::array<u32, 4> textures{};
  f32 scale[2] = {};
  f32 translate[2] = {};
  std::array<std::byte, kHostConstantBytes - 8 * sizeof(u32)> unused{};
};
static_assert(sizeof(OverlayConstants) == kHostConstantBytes);

struct OverlayTexture {
  NRIPtr<nri::Texture> texture;
  NRIPtr<nri::Descriptor> view;  // destroyed before the texture
  u32 slot = 0;
};

OverlayTexture CreateOverlayTexture(HostDevice& host, const OverlayTarget& target, u32 width,
                                    u32 height, const u8* pixels) {
  OverlayTexture created;
  nri::TextureDesc desc{};
  desc.type = nri::TextureType::TEXTURE_2D;
  desc.usage = nri::TextureUsageBits::SHADER_RESOURCE;
  desc.format = nri::Format::RGBA8_UNORM;
  desc.width = static_cast<nri::Dim_t>(width);
  desc.height = static_cast<nri::Dim_t>(height);
  desc.depth = 1;
  desc.mipNum = 1;
  desc.layerNum = 1;
  desc.sampleNum = 1;
  created.texture = host.CreateTexture(desc, "overlay texture");
  if (created.texture == nullptr) {
    return {};
  }
  nri::TextureViewDesc view{};
  view.texture = created.texture.get();
  view.type = nri::TextureView::TEXTURE;
  view.format = desc.format;
  view.mipNum = 1;
  view.layerNum = 1;
  view.sliceNum = 1;
  created.view = host.CreateTextureView(view, "overlay texture");
  if (created.view == nullptr) {
    return {};
  }

  const u32 row = width * 4;
  const u32 pitch = rex::AlignUp(row, kUploadRowAlignment);
  const UploadAllocation upload =
      target.frames->Allocate(pitch * height, kUploadPlacementAlignment);
  if (upload.memory == nullptr) {
    return {};
  }
  for (u32 y = 0; y < height; ++y) {
    std::memcpy(upload.memory + size_t{y} * pitch, pixels + size_t{y} * row, row);
  }
  created.slot = host.AllocateTextureSlot(*created.view, false);
  if (created.slot == 0) {
    return {};
  }
  nri::AccessLayoutStage state = kStateUndefined;
  target.list->Transition(created.texture.get(), state, kStateCopyDestination);
  target.list->UploadTexture(
      created.texture.get(), {}, upload.buffer.buffer,
      {.offset = upload.buffer.offset, .rowPitch = pitch, .slicePitch = pitch * height});
  target.list->Transition(created.texture.get(), state, kStateShaderRead);
  return created;
}

void RetireOverlayTexture(FrameRing& frames, OverlayTexture& texture) {
  if (texture.slot == 0) {
    return;
  }
  frames.DestroyDeferred(std::move(texture.view));
  frames.DestroyDeferred(std::move(texture.texture));
  frames.FreeTextureSlotDeferred(texture.slot);
  texture.slot = 0;
}

}  // namespace

struct OverlayData {
  std::unordered_map<const ImTextureData*, OverlayTexture> textures;
  OverlayTexture white_texture;
  NRIPtr<nri::Pipeline> pipeline;
  nri::Format pipeline_format = nri::Format::UNKNOWN;

  void UpdateTexture(HostDevice& host, const OverlayTarget& target, ImTextureData& texture);
  const nri::Pipeline* GetPipeline(HostDevice& host, nri::Format format);
};

void OverlayData::UpdateTexture(HostDevice& host, const OverlayTarget& target,
                                ImTextureData& texture) {
  if (texture.Status == ImTextureStatus_WantDestroy) {
    if (const auto found = textures.find(&texture); found != textures.end()) {
      RetireOverlayTexture(*target.frames, found->second);
      textures.erase(found);
    }
    texture.SetTexID(ImTextureID_Invalid);
    texture.SetStatus(ImTextureStatus_Destroyed);
    return;
  }
  if (texture.Status != ImTextureStatus_WantCreate &&
      texture.Status != ImTextureStatus_WantUpdates) {
    return;
  }
  const u32 width = static_cast<u32>(texture.Width);
  const u32 height = static_cast<u32>(texture.Height);
  if (texture.Pixels == nullptr || width == 0 || height == 0) {
    return;
  }
  const u8* pixels = static_cast<const u8*>(texture.GetPixels());
  std::vector<u8> expanded;
  if (texture.Format == ImTextureFormat_Alpha8) {
    expanded.resize(size_t{width} * height * 4, 0xFF);
    for (size_t i = 0; i < size_t{width} * height; ++i) {
      expanded[i * 4 + 3] = pixels[i];
    }
    pixels = expanded.data();
  }
  OverlayTexture created = CreateOverlayTexture(host, target, width, height, pixels);
  if (created.slot == 0) {
    return;
  }
  OverlayTexture& entry = textures[&texture];
  RetireOverlayTexture(*target.frames, entry);
  entry = std::move(created);
  texture.SetTexID(static_cast<ImTextureID>(entry.slot));
  texture.SetStatus(ImTextureStatus_OK);
}

const nri::Pipeline* OverlayData::GetPipeline(HostDevice& host, nri::Format format) {
  if (pipeline != nullptr && pipeline_format == format) {
    return pipeline.get();
  }
  std::span<const u8> vertex = AsBytes(shaders::spirv::kOverlayVS);
  std::span<const u8> pixel = AsBytes(shaders::spirv::kOverlayPS);
#if REX_PLATFORM_WIN32
  if (!host.IsVulkan()) {
    vertex = shaders::dxbc::kOverlayVS;
    pixel = shaders::dxbc::kOverlayPS;
  }
#endif
  const bool metal = host.IsMetal();
  if (metal) {
    vertex = pixel = GetMetalShaderLibrary();
  }
  const std::array<nri::ShaderDesc, 2> stages{
      MakeShaderDesc(nri::StageBits::VERTEX_SHADER, vertex, metal ? "kOverlayVS" : "main"),
      MakeShaderDesc(nri::StageBits::FRAGMENT_SHADER, pixel, metal ? "kOverlayPS" : "main")};
  const std::array<nri::VertexAttributeDesc, 3> attributes{
      nri::VertexAttributeDesc{.d3d = {"POSITION", 0},
                               .vk = {0},
                               .offset = offsetof(ImDrawVert, pos),
                               .format = nri::Format::RG32_SFLOAT,
                               .streamIndex = {}},
      nri::VertexAttributeDesc{.d3d = {"TEXCOORD", 0},
                               .vk = {1},
                               .offset = offsetof(ImDrawVert, uv),
                               .format = nri::Format::RG32_SFLOAT,
                               .streamIndex = {}},
      nri::VertexAttributeDesc{.d3d = {"COLOR", 0},
                               .vk = {2},
                               .offset = offsetof(ImDrawVert, col),
                               .format = nri::Format::RGBA8_UNORM,
                               .streamIndex = {}}};
  const nri::VertexStreamDesc stream{.bindingSlot = 0,
                                     .stepRate = nri::VertexStreamStepRate::PER_VERTEX,
                                     .stride = sizeof(ImDrawVert)};
  const nri::VertexInputDesc input{.attributes = attributes.data(),
                                   .attributeNum = static_cast<u8>(attributes.size()),
                                   .streams = &stream,
                                   .streamNum = 1};
  nri::ColorAttachmentDesc color{};
  color.format = format;
  color.colorBlend = {nri::BlendFactor::SRC_ALPHA, nri::BlendFactor::ONE_MINUS_SRC_ALPHA,
                      nri::BlendOp::ADD};
  color.alphaBlend = {nri::BlendFactor::ONE, nri::BlendFactor::ONE_MINUS_SRC_ALPHA,
                      nri::BlendOp::ADD};
  color.colorWriteMask = nri::ColorWriteBits::RGBA;
  color.blendEnabled = true;
  const nri::MultisampleDesc multisample{
      .sampleMask = nri::ALL, .sampleNum = 1, .alphaToCoverage = {}, .sampleLocations = {}};
  nri::GraphicsPipelineDesc desc{};
  desc.pipelineLayout = &host.GetPipelineLayout();
  desc.vertexInput = &input;
  desc.inputAssembly.topology = nri::Topology::TRIANGLE_LIST;
  desc.rasterization.fillMode = nri::FillMode::SOLID;
  desc.rasterization.cullMode = nri::CullMode::NONE;
  desc.multisample = &multisample;
  desc.outputMerger.colors = &color;
  desc.outputMerger.colorNum = 1;
  desc.shaders = stages.data();
  desc.shaderNum = static_cast<u32>(stages.size());
  pipeline = host.CreatePipeline(desc, "overlay");
  pipeline_format = format;
  return pipeline.get();
}

void DataDeleter::operator()(OverlayData* manager_data) const {
  delete manager_data;
}

DataPtr<OverlayData> CreateOverlayData() {
  return DataPtr<OverlayData>(new OverlayData());
}

void PresentManager::Impl::RecordOverlay(const OverlayTarget& target, ImDrawData& data) {
  if (overlay == nullptr) {
    overlay = CreateOverlayData();
  }
  HostDevice& host = owner.GetRenderDevice().GetImpl().host;
  OverlayData& manager_data = *overlay;
  if (data.Textures != nullptr) {
    for (ImTextureData* texture : *data.Textures) {
      manager_data.UpdateTexture(host, target, *texture);
    }
  }
  const f32 display_width = data.DisplaySize.x;
  const f32 display_height = data.DisplaySize.y;
  if (!(display_width > 0.0f) || !(display_height > 0.0f) || target.width == 0 ||
      target.height == 0) {
    return;
  }
  if (manager_data.white_texture.slot == 0) {
    constexpr std::array<u8, 4> kWhite{0xFF, 0xFF, 0xFF, 0xFF};
    manager_data.white_texture = CreateOverlayTexture(host, target, 1, 1, kWhite.data());
  }
  const nri::Pipeline* pipeline = manager_data.GetPipeline(host, target.format);
  CommandList& list = *target.list;
  if (manager_data.white_texture.slot == 0 || pipeline == nullptr || !list.BeginPass()) {
    return;
  }
  list.SetPipeline(*pipeline);
  list.SetFullViewport(target.width, target.height);

  OverlayConstants block;
  block.scale[0] = 2.0f / display_width;
  block.scale[1] = -2.0f / display_height;
  block.translate[0] = -1.0f - data.DisplayPos.x * block.scale[0];
  block.translate[1] = 1.0f - data.DisplayPos.y * block.scale[1];

  const f32 scale_x = static_cast<f32>(target.width) / display_width;
  const f32 scale_y = static_cast<f32>(target.height) / display_height;
  const f32 right_edge = static_cast<f32>(target.width);
  const f32 bottom_edge = static_cast<f32>(target.height);
  for (const ImDrawList* draw_list : data.CmdLists) {
    const u32 vertex_bytes =
        static_cast<u32>(sizeof(ImDrawVert)) * static_cast<u32>(draw_list->VtxBuffer.Size);
    const u32 index_bytes =
        static_cast<u32>(sizeof(ImDrawIdx)) * static_cast<u32>(draw_list->IdxBuffer.Size);
    if (vertex_bytes == 0 || index_bytes == 0) {
      continue;
    }
    const UploadAllocation vertices = target.frames->Allocate(vertex_bytes, 16);
    const UploadAllocation indices = target.frames->Allocate(index_bytes, 4);
    if (vertices.memory == nullptr || indices.memory == nullptr) {
      continue;
    }
    std::memcpy(vertices.memory, draw_list->VtxBuffer.Data, vertex_bytes);
    std::memcpy(indices.memory, draw_list->IdxBuffer.Data, index_bytes);
    const nri::VertexBufferDesc stream{.buffer = vertices.buffer.buffer,
                                       .offset = vertices.buffer.offset,
                                       .stride = sizeof(ImDrawVert)};
    list.SetVertexBuffers(0, {&stream, 1});
    list.SetIndexBuffer(indices.buffer, sizeof(ImDrawIdx) == sizeof(u16) ? nri::IndexType::UINT16
                                                                         : nri::IndexType::UINT32);

    for (const ImDrawCmd& command : draw_list->CmdBuffer) {
      if (command.UserCallback != nullptr || command.ElemCount == 0) {
        continue;
      }
      const f32 left =
          std::clamp((command.ClipRect.x - data.DisplayPos.x) * scale_x, 0.0f, right_edge);
      const f32 top =
          std::clamp((command.ClipRect.y - data.DisplayPos.y) * scale_y, 0.0f, bottom_edge);
      const f32 right =
          std::clamp((command.ClipRect.z - data.DisplayPos.x) * scale_x, left, right_edge);
      const f32 bottom =
          std::clamp((command.ClipRect.w - data.DisplayPos.y) * scale_y, top, bottom_edge);
      if (right <= left || bottom <= top) {
        continue;
      }
      const i32 x = static_cast<i32>(left);
      const i32 y = static_cast<i32>(top);
      list.SetScissor({.x = static_cast<i16>(x),
                       .y = static_cast<i16>(y),
                       .width = static_cast<nri::Dim_t>(static_cast<i32>(std::ceil(right)) - x),
                       .height = static_cast<nri::Dim_t>(static_cast<i32>(std::ceil(bottom)) - y)});
      const ImTextureID id = command.GetTexID();
      block.textures[0] =
          id != ImTextureID_Invalid ? static_cast<u32>(id) : manager_data.white_texture.slot;
      list.SetRootConstants(0, &block, sizeof(block),
                            host.PassesAddresses() ? kHostConstantsOffsetVulkan : 0);
      list.DrawIndexed({.indexNum = command.ElemCount,
                        .instanceNum = 1,
                        .baseIndex = command.IdxOffset,
                        .baseVertex = static_cast<i32>(command.VtxOffset),
                        .baseInstance = {}});
    }
  }
}

}  // namespace rex::gpu::xd3d
