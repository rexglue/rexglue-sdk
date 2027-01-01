/**
 * @file        gpu/xd3d/fullscreen.cpp
 * @brief       Full screen passes and the copies of resolves
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>

#include <xxhash.h>

#include <rex/logging/log_category.h>
#include <rex/platform.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace shaders {

#if REX_PLATFORM_WIN32
namespace dxbc {
using BYTE = unsigned char;
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/copy_color_ps.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/copy_depth_ps.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/fullscreen_vs.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/resolve_color_ps.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/resolve_depth_ps.h"
}  // namespace dxbc
#endif

namespace spirv {
#include "gpu/xd3d/shaders/vulkan_spirv/copy_color_ps.h"
#include "gpu/xd3d/shaders/vulkan_spirv/copy_depth_ps.h"
#include "gpu/xd3d/shaders/vulkan_spirv/fullscreen_vs.h"
#include "gpu/xd3d/shaders/vulkan_spirv/resolve_color_ps.h"
#include "gpu/xd3d/shaders/vulkan_spirv/resolve_depth_ps.h"
}  // namespace spirv

}  // namespace shaders

namespace {

constexpr u32 kMaxPassTextures = 4;
constexpr u32 kMaxPassConstantBytes = kHostConstantBytes - kMaxPassTextures * sizeof(u32);
constexpr u32 kMaxBoxRatio = 4;
constexpr u32 kBuiltInShaderCount = 5;

struct PassConstants {
  std::array<u32, kMaxPassTextures> textures{};
  std::array<std::byte, kMaxPassConstantBytes> constants{};
};
static_assert(sizeof(PassConstants) == kHostConstantBytes);

struct CopyConstants {
  i32 origin_x;
  i32 origin_y;
  f32 step_x;
  f32 step_y;
  i32 dest_x;
  i32 dest_y;
  f32 scale;
  f32 source_width;
  f32 source_height;
  u32 count;
  u32 clamp;
  u32 sample_mask;
  u32 float_depth;
  u32 pack_depth;
  u32 swap_red_blue;
  u32 stencil_sample;
};
static_assert(sizeof(CopyConstants) <= kMaxPassConstantBytes);

#if REX_PLATFORM_WIN32
#define REX_XD3D_SHADER(name)                                                          \
  ShaderBytecode {                                                                     \
    shaders::dxbc::name, AsBytes(shaders::spirv::name), GetMetalShaderLibrary(), #name \
  }
#else
#define REX_XD3D_SHADER(name)                                         \
  ShaderBytecode {                                                    \
    {}, AsBytes(shaders::spirv::name), GetMetalShaderLibrary(), #name \
  }
#endif

}  // namespace

PassTarget GetPassTarget(HostDevice& host, HostTexture& texture, u32 level, u32 layer) {
  PassTarget target;
  if (texture.texture == nullptr || level >= texture.info.levels ||
      layer >= GetSliceCount(texture.info, level)) {
    return target;
  }
  target.depth = IsDepth(texture.info.format);
  const nri::TextureUsageBits wanted = target.depth
                                           ? nri::TextureUsageBits::DEPTH_STENCIL_ATTACHMENT
                                           : nri::TextureUsageBits::COLOR_ATTACHMENT;
  if ((GetNRI().GetTextureDesc(*texture.texture).usage & wanted) == 0) {
    return target;
  }
  nri::Descriptor* view = level == 0 && layer == 0 ? texture.attachment.get() : nullptr;
  if (view == nullptr) {
    nri::TextureViewDesc desc{};
    desc.texture = texture.texture.get();
    desc.type = target.depth ? nri::TextureView::DEPTH_STENCIL_ATTACHMENT
                             : nri::TextureView::COLOR_ATTACHMENT;
    desc.format = texture.format;
    desc.mipOffset = static_cast<nri::Dim_t>(level);
    desc.mipNum = 1;
    desc.layerOffset = static_cast<nri::Dim_t>(texture.volume ? 0 : layer);
    desc.layerNum = 1;
    desc.sliceOffset = static_cast<nri::Dim_t>(texture.volume ? layer : 0);
    desc.sliceNum = 1;
    target.view = host.CreateTextureView(desc, "pass target");
    view = target.view.get();
  }
  if (view == nullptr) {
    return target;
  }
  target.width = std::max(texture.info.width >> level, 1u);
  target.height = std::max(texture.info.height >> level, 1u);
  target.attachment = {.texture = texture.texture.get(),
                       .view = view,
                       .state = &texture.state,
                       .has_stencil = HasStencil(texture.info.format)};
  return target;
}

struct FullscreenData {
  std::map<std::array<u64, 4>, NRIPtr<nri::Pipeline>> pipelines;
  std::array<u64, kBuiltInShaderCount> built_in_hashes{};  // 0 for not computed

  u64 GetShaderHash(std::span<const u8> code);
  const nri::Pipeline* GetPipeline(HostDevice& host, const ShaderBytecode& vertex,
                                   const ShaderBytecode& pixel, nri::Format format, bool depth,
                                   u32 sample_count, const std::optional<BlendState>& blend);
};

u64 FullscreenData::GetShaderHash(std::span<const u8> code) {
  static const std::array<ShaderBytecode, kBuiltInShaderCount> kShaders{
      REX_XD3D_SHADER(kFullscreenVS), REX_XD3D_SHADER(kCopyColorPS), REX_XD3D_SHADER(kCopyDepthPS),
      REX_XD3D_SHADER(kResolveColorPS), REX_XD3D_SHADER(kResolveDepthPS)};
  for (u32 i = 0; i < kBuiltInShaderCount; ++i) {
    for (const std::span<const u8> shader : {kShaders[i].d3d12, kShaders[i].vulkan}) {
      if (shader.data() == code.data() && shader.size() == code.size()) {
        if (built_in_hashes[i] == 0) {
          built_in_hashes[i] = XXH3_64bits(code.data(), code.size());
        }
        return built_in_hashes[i];
      }
    }
  }
  return XXH3_64bits(code.data(), code.size());
}

const nri::Pipeline* FullscreenData::GetPipeline(HostDevice& host, const ShaderBytecode& vertex,
                                                 const ShaderBytecode& pixel, nri::Format format,
                                                 bool depth, u32 sample_count,
                                                 const std::optional<BlendState>& blend) {
  const std::span<const u8> vertex_code = SelectBytecode(vertex, host.GetAPI());
  const std::span<const u8> pixel_code = SelectBytecode(pixel, host.GetAPI());
  if (vertex_code.empty() || pixel_code.empty()) {
    return nullptr;
  }
  u64 blend_bits = 0;
  if (blend) {
    const std::array<u8, 8> bytes{blend->enable,
                                  static_cast<u8>(blend->source),
                                  static_cast<u8>(blend->destination),
                                  static_cast<u8>(blend->op),
                                  static_cast<u8>(blend->source_alpha),
                                  static_cast<u8>(blend->destination_alpha),
                                  static_cast<u8>(blend->op_alpha),
                                  static_cast<u8>(0x80 | blend->write_mask)};
    std::memcpy(&blend_bits, bytes.data(), sizeof(blend_bits));
  }
  const std::array<u64, 4> key{
      GetShaderHash(vertex_code), GetShaderHash(pixel_code),
      static_cast<u64>(format) | (u64{sample_count} << 32) | (u64{depth} << 48), blend_bits};
  if (const auto found = pipelines.find(key); found != pipelines.end()) {
    return found->second.get();
  }

  const std::array<nri::ShaderDesc, 2> stages{
      MakeShaderDesc(nri::StageBits::VERTEX_SHADER, vertex_code,
                     SelectEntry(vertex, host.GetAPI())),
      MakeShaderDesc(nri::StageBits::FRAGMENT_SHADER, pixel_code,
                     SelectEntry(pixel, host.GetAPI()))};
  nri::ColorAttachmentDesc color{};
  color.format = format;
  color.colorWriteMask = nri::ColorWriteBits::RGBA;
  if (blend) {
    color.blendEnabled = blend->enable;
    color.colorBlend = {GetNRIBlendFactor(blend->source), GetNRIBlendFactor(blend->destination),
                        GetNRIBlendOp(blend->op)};
    color.alphaBlend = {GetNRIBlendFactor(blend->source_alpha),
                        GetNRIBlendFactor(blend->destination_alpha),
                        GetNRIBlendOp(blend->op_alpha)};
    color.colorWriteMask = static_cast<nri::ColorWriteBits>(blend->write_mask & 0xF);
  }
  const nri::MultisampleDesc multisample{.sampleMask = nri::ALL,
                                         .sampleNum = static_cast<nri::Sample_t>(sample_count),
                                         .alphaToCoverage = {},
                                         .sampleLocations = {}};
  nri::GraphicsPipelineDesc desc{};
  desc.pipelineLayout = &host.GetPipelineLayout();
  desc.inputAssembly.topology = nri::Topology::TRIANGLE_LIST;
  desc.rasterization.fillMode = nri::FillMode::SOLID;
  desc.rasterization.cullMode = nri::CullMode::NONE;
  desc.multisample = &multisample;
  if (depth) {
    desc.outputMerger.depthStencilFormat = format;
    desc.outputMerger.depth.compareOp = nri::CompareOp::ALWAYS;
    desc.outputMerger.depth.write = true;
  } else {
    desc.outputMerger.colors = &color;
    desc.outputMerger.colorNum = 1;
  }
  desc.shaders = stages.data();
  desc.shaderNum = static_cast<u32>(stages.size());
  NRIPtr<nri::Pipeline> pipeline = host.CreatePipeline(desc, "full screen pass");
  return pipelines.emplace(key, std::move(pipeline)).first->second.get();
}

namespace {

bool DrawPass(CommandList& list, const HostDevice& host, const PassTarget& target,
              const nri::Pipeline& pipeline, const PassConstants& block, const nri::Rect& scissor) {
  if (target.depth) {
    list.SetTargets(Attachment{}, target.attachment);
  } else {
    list.SetTargets(target.attachment, Attachment{});
  }
  if (!list.BeginPass()) {
    list.UnbindTargets();
    return false;
  }
  list.SetPipeline(pipeline);
  list.SetRootConstants(0, &block, sizeof(block),
                        host.PassesAddresses() ? kHostConstantsOffsetVulkan : 0);
  list.SetFullViewport(target.width, target.height);
  list.SetScissor(scissor);
  list.Draw({.vertexNum = 3, .instanceNum = 1, .baseVertex = {}, .baseInstance = {}});
  list.UnbindTargets();
  return true;
}

// The sample whose stencil a resolve of the samples in the mask stores.
u32 GetStencilSample(const HostTexture& source, u32 sample_mask) {
  const u32 title_count = source.title_sample_count;
  const u32 host_count = source.info.sample_count;
  if (title_count <= 1) {
    return 0;
  }
  u32 selected = 0;
  for (u32 sample = 0; sample < title_count; ++sample) {
    if ((sample_mask & GetHostSamples(title_count, sample, host_count)) != 0) {
      selected |= 1u << sample;
    }
  }
  const u32 title_sample = selected == 0xF ? 1u : static_cast<u32>(std::countr_zero(selected));
  return static_cast<u32>(std::countr_zero(GetHostSamples(title_count, title_sample, host_count)));
}

bool RecordCopy(CommandList& list, HostDevice& host, FrameRing& frames, FullscreenData& passes,
                const ResolveCopy& copy, bool clamp, bool pixels_are_samples, u32 source_slot,
                u32 stencil_slot) {
  HostTexture& source = *copy.source;
  HostTexture& destination = *copy.destination;
  const bool depth = IsDepth(destination.info.format);
  const bool pack_depth = !depth && IsDepth(source.info.format);
  const bool resolve = source.info.sample_count > 1;
  if (copy.source_width == 0 || copy.source_height == 0 || source_slot == 0) {
    return false;
  }
  PassTarget target = GetPassTarget(host, destination, copy.level, copy.layer);
  if (!target.attachment || target.depth != depth || copy.destination_x >= target.width ||
      copy.destination_y >= target.height) {
    return false;
  }

  const u32 columns = pixels_are_samples && destination.title_sample_count >= 4 ? 2 : 1;
  const u32 rows = pixels_are_samples && destination.title_sample_count >= 2 ? 2 : 1;
  const f32 ratio_x = destination.scale_x / (source.scale_x * static_cast<f32>(columns));
  const f32 ratio_y = destination.scale_y / (source.scale_y * static_cast<f32>(rows));
  const u32 width =
      std::max(static_cast<u32>(std::lround(static_cast<f32>(copy.source_width) * ratio_x)), 1u);
  const u32 height =
      std::max(static_cast<u32>(std::lround(static_cast<f32>(copy.source_height) * ratio_y)), 1u);

  CopyConstants constants{};
  constants.origin_x = static_cast<i32>(copy.source_x);
  constants.origin_y = static_cast<i32>(copy.source_y);
  constants.step_x = static_cast<f32>(copy.source_width) / static_cast<f32>(width);
  constants.step_y = static_cast<f32>(copy.source_height) / static_cast<f32>(height);
  constants.dest_x = static_cast<i32>(copy.destination_x);
  constants.dest_y = static_cast<i32>(copy.destination_y);
  constants.scale = copy.color_scale;
  constants.source_width = static_cast<f32>(source.info.width);
  constants.source_height = static_cast<f32>(source.info.height);
  constants.clamp = clamp ? 1 : 0;
  constants.count = 1;
  constants.float_depth =
      GetTitleFormat(source.title_format) == xenos::TextureFormat::k_24_8_FLOAT ? 1 : 0;
  constants.pack_depth = pack_depth ? 1 : 0;
  constants.swap_red_blue = destination.bgra ? 1 : 0;
  if (resolve) {
    const u32 all_samples = (1u << source.info.sample_count) - 1;
    constants.sample_mask = copy.sample_mask != 0 ? copy.sample_mask & all_samples : all_samples;
    constants.stencil_sample = GetStencilSample(source, constants.sample_mask);
  } else if (const u32 ratio = copy.source_width / width; ratio >= 2 && ratio <= kMaxBoxRatio &&
                                                          ratio * width == copy.source_width &&
                                                          ratio * height == copy.source_height) {
    constants.count = ratio;
  }

  const ShaderBytecode pixel =
      resolve ? (depth ? REX_XD3D_SHADER(kResolveDepthPS) : REX_XD3D_SHADER(kResolveColorPS))
              : (depth ? REX_XD3D_SHADER(kCopyDepthPS) : REX_XD3D_SHADER(kCopyColorPS));
  const nri::Pipeline* pipeline =
      passes.GetPipeline(host, REX_XD3D_SHADER(kFullscreenVS), pixel, destination.format, depth,
                         destination.info.sample_count, std::nullopt);
  if (pipeline == nullptr) {
    return false;
  }

  PassConstants block;
  block.textures[0] = source_slot;
  block.textures[1] = stencil_slot;
  std::memcpy(block.constants.data(), &constants, sizeof(constants));
  const nri::Rect scissor{
      .x = static_cast<i16>(copy.destination_x),
      .y = static_cast<i16>(copy.destination_y),
      .width = static_cast<nri::Dim_t>(std::min(width, target.width - copy.destination_x)),
      .height = static_cast<nri::Dim_t>(std::min(height, target.height - copy.destination_y))};
  const bool drawn = DrawPass(list, host, target, *pipeline, block, scissor);
  frames.DestroyDeferred(std::move(target.view));
  if (drawn) {
    list.Transition(destination, kStateShaderRead);
  }
  return drawn;
}

}  // namespace

void DataDeleter::operator()(FullscreenData* data) const {
  delete data;
}

DataPtr<FullscreenData> CreateFullscreenData() {
  return DataPtr<FullscreenData>(new FullscreenData());
}

bool DrawManager::DrawFullscreenPass(const FullscreenPass& pass) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return false;
  }
  CommandList* list = device.GetCommandList();
  return list != nullptr && GetImpl().RunFullscreenPass(*list, pass);
}

bool DrawManager::Impl::RunFullscreenPass(CommandList& list, const FullscreenPass& pass) const {
  RenderDevice::Impl& device = owner.GetRenderDevice().GetImpl();
  auto& textures = owner.GetRenderDevice().GetTextureManager().GetImpl();
  if (pass.target == nullptr || pass.textures.size() > kMaxPassTextures ||
      pass.constants.size() > kMaxPassConstantBytes ||
      std::ranges::find(pass.textures, pass.target) != pass.textures.end()) {
    REXGPU_ERROR(
        "A full screen pass requires a target, at most {} textures that are not the "
        "target and at most {} bytes of constants",
        kMaxPassTextures, kMaxPassConstantBytes);
    return false;
  }

  list.UnbindTargets();
  textures.PrepareForRendering(*pass.target);
  for (HostTexture* texture : pass.textures) {
    if (texture != nullptr) {
      textures.PrepareForSampling(*textures.GetSampleSource(*texture));
    }
  }

  PassConstants block;
  for (size_t i = 0; i < pass.textures.size(); ++i) {
    if (HostTexture* texture = pass.textures[i]) {
      block.textures[i] = textures.GetPassTextureSlot(*texture, texture->info.dimension);
    }
  }
  if (!pass.constants.empty()) {
    std::memcpy(block.constants.data(), pass.constants.data(), pass.constants.size());
  }

  PassTarget target =
      GetPassTarget(device.host, *pass.target, pass.target_level, pass.target_layer);
  if (!target.attachment) {
    REXGPU_ERROR("The target of a full screen pass is not a render target");
    return false;
  }
  ShaderBytecode vertex = pass.vertex;
  if (SelectBytecode(vertex, device.host.GetAPI()).empty()) {
    vertex = REX_XD3D_SHADER(kFullscreenVS);
  }
  const nri::Pipeline* pipeline =
      fullscreen->GetPipeline(device.host, vertex, pass.pixel, pass.target->format, target.depth,
                              pass.target->info.sample_count, pass.blend);
  bool drawn = false;
  if (pipeline != nullptr) {
    const nri::Rect scissor{.x = {},
                            .y = {},
                            .width = static_cast<nri::Dim_t>(target.width),
                            .height = static_cast<nri::Dim_t>(target.height)};
    auto& queries = owner.GetRenderDevice().GetQueryManager().GetImpl();
    queries.SuspendQueries(list);
    REX_PROFILE_GPU_SCOPE(device.profile_zones, "Full screen pass");
    drawn = DrawPass(list, device.host, target, *pipeline, block, scissor);
    queries.ResumeQueries(list);
  }
  device.frames.DestroyDeferred(std::move(target.view));
  if (drawn) {
    list.Transition(*pass.target, kStateShaderRead);
    textures.SetLastWritten(*pass.target);
    constexpr u8 kColorMask = 0x7;
    const bool replaces_color =
        !pass.blend || (!pass.blend->enable && (pass.blend->write_mask & kColorMask) == kColorMask);
    if (replaces_color && !pass.target->surface) {
      const bool linear_content =
          std::ranges::any_of(pass.textures, [](const HostTexture* texture) {
            return texture != nullptr && HasLinearValues(*texture);
          });
      SetLinearContent(*pass.target, linear_content, device.texture_generation);
    }
  }
  ResetPreparedTextures();
  return drawn;
}

bool DrawManager::Impl::RunCopyPass(CommandList& list, const ResolveCopy& copy,
                                    const ColorConversion& conversion,
                                    bool pixels_are_samples) const {
  RenderDevice::Impl& device = owner.GetRenderDevice().GetImpl();
  auto& textures = owner.GetRenderDevice().GetTextureManager().GetImpl();
  textures.CopyPendingResolve(*copy.source);
  list.UnbindTargets();
  REX_PROFILE_GPU_SCOPE(device.profile_zones, "Copy pass");
  HostTexture& source =
      copy.source->first_slice != nullptr ? *copy.source->first_slice : *copy.source;
  list.Transition(source, kStateShaderRead);
  auto& queries = owner.GetRenderDevice().GetQueryManager().GetImpl();
  queries.SuspendQueries(list);
  NRIPtr<nri::Descriptor> stencil_view;
  u32 stencil_slot = 0;
  if (HasStencil(source.info.format) && !IsDepth(copy.destination->info.format)) {
    nri::TextureViewDesc view{};
    view.texture = source.texture.get();
    view.type = nri::TextureView::TEXTURE;
    view.format = source.format;
    view.mipNum = nri::REMAINING;
    view.layerNum = 1;
    view.sliceNum = nri::REMAINING;
    view.planes = nri::PlaneBits::STENCIL;
    stencil_view = device.host.CreateTextureView(view, "resolved stencil");
    if (stencil_view != nullptr) {
      stencil_slot = device.host.AllocateTextureSlot(*stencil_view, false);
    }
  }
  u32 source_slot = textures.GetTextureSlot(source, TextureDimension::k2D);
  // A surface stores its components without the swizzle of its format. Two texture headers of the
  // title can read the same texels with different swizzles and signs.
  const bool is_2d = source.info.dimension == TextureDimension::k2D;
  const bool copies_stored =
      source.surface || !is_2d || HasExchangedColors(source) ||
      (copy.source->from_title_header && copy.destination->from_title_header &&
       source.bgra == copy.destination->bgra);
  // A texture of the project takes the values that the shaders of the title read.
  const bool copies_values = is_2d && !source.surface && copy.destination->title_format == 0;
  const bool color = !IsDepth(source.info.format) && !copies_values;
  NRIPtr<nri::Descriptor> stored_view;
  u32 stored_slot = 0;
  if (color && copies_stored && !conversion.swap_red_blue && is_2d) {
    source_slot = textures.GetStoredSlot(source);
  } else if (color && (copies_stored || conversion.swap_red_blue)) {
    nri::TextureViewDesc view{};
    view.texture = source.texture.get();
    view.type = nri::TextureView::TEXTURE;
    view.format = source.format;
    view.mipNum = nri::REMAINING;
    view.layerNum = 1;
    view.sliceNum = nri::REMAINING;
    if (conversion.swap_red_blue) {
      using Swizzle = nri::ComponentSwizzle;
      view.components = {Swizzle::B, Swizzle::G, Swizzle::R, Swizzle::A};
    }
    stored_view = device.host.CreateTextureView(view, "resolved color");
    if (stored_view != nullptr) {
      stored_slot = device.host.AllocateTextureSlot(*stored_view, false);
      source_slot = stored_slot != 0 ? stored_slot : source_slot;
    }
  }
  const bool drawn = RecordCopy(list, device.host, device.frames, *fullscreen, copy,
                                conversion.clamp, pixels_are_samples, source_slot, stencil_slot);
  if (stored_slot != 0) {
    device.frames.FreeTextureSlotDeferred(stored_slot);
  }
  device.frames.DestroyDeferred(std::move(stored_view));
  if (stencil_slot != 0) {
    device.frames.FreeTextureSlotDeferred(stencil_slot);
  }
  device.frames.DestroyDeferred(std::move(stencil_view));
  queries.ResumeQueries(list);
  ResetPreparedTextures();
  return drawn;
}

}  // namespace rex::gpu::xd3d
