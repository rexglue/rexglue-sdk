/**
 * @file        gpu/xd3d/present.cpp
 * @brief       Swap, the present images, the swap chain, gamma and pacing
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/platform/perf.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace shaders {

#if REX_PLATFORM_WIN32
namespace dxbc {
using BYTE = unsigned char;
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/fullscreen_vs.h"
#include "gpu/xd3d/shaders/bytecode/d3d12_5_1/present_ps.h"
}  // namespace dxbc
#endif

namespace spirv {
#include "gpu/xd3d/shaders/vulkan_spirv/fullscreen_vs.h"
#include "gpu/xd3d/shaders/vulkan_spirv/present_ps.h"
}  // namespace spirv

}  // namespace shaders

namespace {

constexpr u32 kPresentImageCount = 3;
constexpr u32 kRampEntries = 256;
constexpr u32 kRampBytes = sizeof(u16) * kRampEntries * 4;
constexpr u32 kUploadPlacementAlignment = 512;
constexpr u32 kAcquireAttempts = 2;

using GammaRamp = std::array<u16, size_t{kRampEntries} * 4>;

GammaRamp IdentityRamp() {
  GammaRamp ramp{};
  for (u32 i = 0; i < kRampEntries; ++i) {
    const u16 value = static_cast<u16>(i * 0x101);
    ramp[i * 4 + 0] = value;
    ramp[i * 4 + 1] = value;
    ramp[i * 4 + 2] = value;
    ramp[i * 4 + 3] = 0xFFFF;
  }
  return ramp;
}

enum class PresentImageState : u8 { kFree, kFilling, kReady, kPresenting };

struct PresentImage {
  std::unique_ptr<HostTexture> texture;
  PresentImageState use = PresentImageState::kFree;
  f32 aspect = 0.0f;
  f32 gamma = 1.0f;
};

struct SwapChainImage {
  nri::Texture* texture = nullptr;
  NRIPtr<nri::Descriptor> view;
  NRIPtr<nri::Fence> release_fence;
  nri::AccessLayoutStage state = kStateUndefined;
};

struct PresentConstants {
  std::array<u32, 4> textures{};
  f32 gamma = 1.0f;
  std::array<std::byte, kHostConstantBytes - 5 * sizeof(u32)> unused{};
};
static_assert(sizeof(PresentConstants) == kHostConstantBytes);

bool PrepareImage(HostDevice& host, FrameRing& frames, PresentImage& image, u32 width, u32 height,
                  const HostTexture& source) {
  HostTexture* texture = image.texture.get();
  if (texture != nullptr && texture->info.width == width && texture->info.height == height) {
    texture->scale_x = source.scale_x;
    texture->scale_y = source.scale_y;
    return true;
  }
  if (texture != nullptr) {
    frames.DestroyDeferred(std::move(texture->view));
    frames.DestroyDeferred(std::move(texture->attachment));
    frames.DestroyDeferred(std::move(texture->texture));
    frames.FreeTextureSlotDeferred(texture->slot);
    image.texture.reset();
  }

  auto created = std::make_unique<HostTexture>();
  created->format = nri::Format::R10_G10_B10_A2_UNORM;
  nri::TextureDesc desc{};
  desc.type = nri::TextureType::TEXTURE_2D;
  desc.usage = nri::TextureUsageBits::SHADER_RESOURCE | nri::TextureUsageBits::COLOR_ATTACHMENT;
  desc.format = created->format;
  desc.width = static_cast<nri::Dim_t>(width);
  desc.height = static_cast<nri::Dim_t>(height);
  desc.depth = 1;
  desc.mipNum = 1;
  desc.layerNum = 1;
  desc.sampleNum = 1;
  created->texture = host.CreateTexture(desc, "present image");
  if (created->texture == nullptr) {
    return false;
  }
  nri::TextureViewDesc view{};
  view.texture = created->texture.get();
  view.type = nri::TextureView::TEXTURE;
  view.format = created->format;
  view.mipNum = 1;
  view.layerNum = 1;
  view.sliceNum = 1;
  created->view = host.CreateTextureView(view, "present image");
  view.type = nri::TextureView::COLOR_ATTACHMENT;
  created->attachment = host.CreateTextureView(view, "present image");
  if (created->view == nullptr || created->attachment == nullptr) {
    return false;
  }
  created->slot = host.AllocateTextureSlot(*created->view, false);
  if (created->slot == 0) {
    return false;
  }
  created->info = {
      .width = width, .height = height, .format = HostFormat::kRGB10A2, .render_target = true};
  created->scale_x = source.scale_x;
  created->scale_y = source.scale_y;
  image.texture = std::move(created);
  return true;
}

std::optional<nri::Window> ToNRIWindow(const NativeWindow& window) {
  nri::Window converted{};
  switch (window.type) {
    case NativeWindow::Type::kWin32:
      converted.windows.hwnd = window.window;
      break;
    case NativeWindow::Type::kX11:
      converted.x11.dpy = window.display;
      converted.x11.window = reinterpret_cast<uintptr_t>(window.window);
      break;
    case NativeWindow::Type::kWayland:
      converted.wayland.display = window.display;
      converted.wayland.surface = window.window;
      break;
    case NativeWindow::Type::kCocoa:
      converted.metal.caMetalLayer = window.layer;
      break;
    case NativeWindow::Type::kAndroid:
      converted.android.nativeWindow = window.window;
      break;
    case NativeWindow::Type::kNone:
      return std::nullopt;
  }
  return converted;
}

nri::Format WithoutSRGB(nri::Format format) {
  if (format == nri::Format::RGBA8_SRGB) {
    return nri::Format::RGBA8_UNORM;
  }
  if (format == nri::Format::BGRA8_SRGB) {
    return nri::Format::BGRA8_UNORM;
  }
  return format;
}

}  // namespace

struct PresentManagerData {
  // A leaf lock.
  std::mutex image_mutex;
  std::condition_variable image_ready;
  std::array<PresentImage, kPresentImageCount> images;
  u64 publish_count = 0;
  u64 last_publish_count = 0;
  GammaRamp ramp = IdentityRamp();
  u64 ramp_version = 1;
  bool release_shown_image = false;

  // Under the renderer mutex.
  GammaRamp next_ramp = IdentityRamp();
  bool ramp_changed = false;
  u32 next_swap_vblank = 0;
  bool command_callback_reported = false;

  std::atomic<u32> output_width{0};
  std::atomic<u32> output_height{0};

  std::mutex present_mutex;
  HostDevice* host = nullptr;
  FrameRing ring;
  bool ring_created = false;
  std::optional<nri::Window> window;
  u32 width = 0;
  u32 height = 0;

  NRIPtr<nri::SwapChain> swap_chain;
  std::vector<SwapChainImage> targets;
  std::array<NRIPtr<nri::Fence>, kFrameCount> acquire_fences;
  u32 chain_width = 0;
  u32 chain_height = 0;
  u32 requested_width = 0;
  u32 requested_height = 0;
  bool chain_vsync = false;
  bool swap_chain_outdated = false;
  bool chain_failed = false;
  nri::Format chain_format = nri::Format::UNKNOWN;
  NRIPtr<nri::Pipeline> pipeline;
  nri::Format pipeline_format = nri::Format::UNKNOWN;

  NRIPtr<nri::Texture> ramp_texture;
  NRIPtr<nri::Descriptor> ramp_view;
  nri::AccessLayoutStage ramp_state = kStateUndefined;
  u32 ramp_slot = 0;
  u64 ramp_uploaded = 0;

  u32 frame_index = 0;
  u32 target_index = 0;
  bool frame_open = false;

  void SetOutputSize(u32 new_width, u32 new_height);
  void DestroySwapChain();
  bool CreateSwapChain(bool vsync);
  bool UploadRamp(CommandList& list);
  const nri::Pipeline* GetPipeline();
};

void PresentManagerData::SetOutputSize(u32 new_width, u32 new_height) {
  output_width.store(new_width, std::memory_order_relaxed);
  output_height.store(new_height, std::memory_order_relaxed);
}

void PresentManagerData::DestroySwapChain() {
  chain_width = 0;
  chain_height = 0;
  frame_open = false;
  if (swap_chain == nullptr) {
    return;
  }
  if (host->IsLost()) {
    for (SwapChainImage& image : targets) {
      Abandon(image.view);
      Abandon(image.release_fence);
    }
    for (auto& fence : acquire_fences) {
      Abandon(fence);
    }
    Abandon(swap_chain);
    targets.clear();
    return;
  }
  ring.WaitIdle();
  host->CheckDeviceLost(GetNRI().QueueWaitIdle(&host->GetQueue()), "swap chain idle");
  // The views are destroyed before the chain that holds their images.
  targets.clear();
  swap_chain.reset();
  for (auto& fence : acquire_fences) {
    fence.reset();
  }
}

bool PresentManagerData::CreateSwapChain(bool vsync) {
  DestroySwapChain();
  if (!window) {
    return false;
  }
  swap_chain_outdated = false;
  for (auto& fence : acquire_fences) {
    fence = host->CreateFence(nri::SWAPCHAIN_SEMAPHORE, "acquire");
    if (fence == nullptr) {
      return false;
    }
  }
  nri::SwapChainDesc desc{};
  desc.window = *window;
  desc.queue = &host->GetQueue();
  desc.width = static_cast<nri::Dim_t>(width);
  desc.height = static_cast<nri::Dim_t>(height);
  desc.textureNum = static_cast<u8>(kFrameCount + 1);
  desc.format = nri::SwapChainFormat::BT709_G22_8BIT;
  desc.flags = vsync ? nri::SwapChainBits::VSYNC : nri::SwapChainBits::ALLOW_TEARING;
  const NRIFunctions& nri = GetNRI();
  nri::SwapChain* created = nullptr;
  const nri::Result result = nri.CreateSwapChain(host->Get(), desc, created);
  if (result == nri::Result::NOT_READY) {
    return false;
  }
  if (result != nri::Result::SUCCESS) {
    if (!host->CheckDeviceLost(result, "swap chain") && !chain_failed) {
      chain_failed = true;
      REXGPU_ERROR("Creating a swap chain of {}x{} failed with result {}", width, height,
                   static_cast<i32>(result));
    }
    return false;
  }
  swap_chain.reset(created);

  u32 count = 0;
  nri::Texture* const* textures = nri.GetSwapChainTextures(*created, count);
  if (count == 0) {
    DestroySwapChain();
    return false;
  }
  const nri::TextureDesc& image_desc = nri.GetTextureDesc(*textures[0]);
  chain_format = WithoutSRGB(image_desc.format);
  for (u32 i = 0; i < count; ++i) {
    SwapChainImage& image = targets.emplace_back();
    image.texture = textures[i];
    nri::TextureViewDesc view{};
    view.texture = textures[i];
    view.type = nri::TextureView::COLOR_ATTACHMENT;
    view.format = chain_format;
    view.mipNum = 1;
    view.layerNum = 1;
    view.sliceNum = 1;
    image.view = host->CreateTextureView(view, "swap chain image");
    image.release_fence = host->CreateFence(nri::SWAPCHAIN_SEMAPHORE, "release");
    if (image.view == nullptr || image.release_fence == nullptr) {
      DestroySwapChain();
      return false;
    }
  }
  chain_failed = false;
  chain_width = image_desc.width;
  chain_height = image_desc.height;
  requested_width = width;
  requested_height = height;
  chain_vsync = vsync;
  SetOutputSize(chain_width, chain_height);
  return true;
}

bool PresentManagerData::UploadRamp(CommandList& list) {
  if (ramp_texture == nullptr) {
    nri::TextureDesc desc{};
    desc.type = nri::TextureType::TEXTURE_2D;
    desc.usage = nri::TextureUsageBits::SHADER_RESOURCE;
    desc.format = nri::Format::RGBA16_UNORM;
    desc.width = static_cast<nri::Dim_t>(kRampEntries);
    desc.height = 1;
    desc.depth = 1;
    desc.mipNum = 1;
    desc.layerNum = 1;
    desc.sampleNum = 1;
    NRIPtr<nri::Texture> texture = host->CreateTexture(desc, "gamma ramp");
    if (texture == nullptr) {
      return false;
    }
    nri::TextureViewDesc view{};
    view.texture = texture.get();
    view.type = nri::TextureView::TEXTURE;
    view.format = desc.format;
    view.mipNum = 1;
    view.layerNum = 1;
    view.sliceNum = 1;
    ramp_view = host->CreateTextureView(view, "gamma ramp");
    if (ramp_view == nullptr) {
      return false;
    }
    ramp_slot = host->AllocateTextureSlot(*ramp_view, false);
    if (ramp_slot == 0) {
      return false;
    }
    ramp_texture = std::move(texture);
    ramp_state = kStateUndefined;
    ramp_uploaded = 0;
  }

  GammaRamp values;
  u64 version = 0;
  {
    std::lock_guard lock(image_mutex);
    if (ramp_version == ramp_uploaded) {
      return true;
    }
    values = ramp;
    version = ramp_version;
  }
  const UploadAllocation upload = ring.Allocate(kRampBytes, kUploadPlacementAlignment);
  if (upload.memory == nullptr) {
    return false;
  }
  std::memcpy(upload.memory, values.data(), kRampBytes);
  list.Transition(ramp_texture.get(), ramp_state, kStateCopyDestination);
  list.UploadTexture(
      ramp_texture.get(), {}, upload.buffer.buffer,
      {.offset = upload.buffer.offset, .rowPitch = kRampBytes, .slicePitch = kRampBytes});
  list.Transition(ramp_texture.get(), ramp_state, kStateShaderRead);
  ramp_uploaded = version;
  return true;
}

const nri::Pipeline* PresentManagerData::GetPipeline() {
  if (pipeline != nullptr && pipeline_format == chain_format) {
    return pipeline.get();
  }
  std::span<const u8> vertex = AsBytes(shaders::spirv::kFullscreenVS);
  std::span<const u8> pixel = AsBytes(shaders::spirv::kPresentPS);
#if REX_PLATFORM_WIN32
  if (!host->IsVulkan()) {
    vertex = shaders::dxbc::kFullscreenVS;
    pixel = shaders::dxbc::kPresentPS;
  }
#endif
  const std::array<nri::ShaderDesc, 2> stages{
      MakeShaderDesc(nri::StageBits::VERTEX_SHADER, vertex),
      MakeShaderDesc(nri::StageBits::FRAGMENT_SHADER, pixel)};
  nri::ColorAttachmentDesc color{};
  color.format = chain_format;
  color.colorWriteMask = nri::ColorWriteBits::RGBA;
  const nri::MultisampleDesc multisample{
      .sampleMask = nri::ALL, .sampleNum = 1, .alphaToCoverage = {}, .sampleLocations = {}};
  nri::GraphicsPipelineDesc desc{};
  desc.pipelineLayout = &host->GetPipelineLayout();
  desc.inputAssembly.topology = nri::Topology::TRIANGLE_LIST;
  desc.rasterization.fillMode = nri::FillMode::SOLID;
  desc.rasterization.cullMode = nri::CullMode::NONE;
  desc.multisample = &multisample;
  desc.outputMerger.colors = &color;
  desc.outputMerger.colorNum = 1;
  desc.shaders = stages.data();
  desc.shaderNum = static_cast<u32>(stages.size());
  pipeline = host->CreatePipeline(desc, "present");
  pipeline_format = chain_format;
  return pipeline.get();
}

void DataDeleter::operator()(PresentManagerData* manager_data) const {
  delete manager_data;
}

DataPtr<PresentManagerData> CreatePresentManagerData() {
  return DataPtr<PresentManagerData>(new PresentManagerData());
}

PresentManager::PresentManager(RenderDevice& device)
    : kernel::xd3d::PresentManager(device), impl_(std::make_unique<Impl>(*this)) {}

PresentManager::~PresentManager() = default;

PresentManager::Impl::Impl(PresentManager& owner)
    : owner(owner), present(CreatePresentManagerData()), overlay(CreateOverlayData()) {}

u32 PresentManager::GetOutputWidth() const {
  const auto& present = GetImpl().present;
  return present != nullptr ? present->output_width.load(std::memory_order_relaxed) : 0;
}

u32 PresentManager::GetOutputHeight() const {
  const auto& present = GetImpl().present;
  return present != nullptr ? present->output_height.load(std::memory_order_relaxed) : 0;
}

i32 PresentManager::Swap(u32 texture, [[maybe_unused]] u32 scaler) {
  REX_PROFILE_SCOPE("PresentManager::Swap");
  RenderDevice& device = GetRenderDevice();
  RenderDevice::Impl& impl = device.GetImpl();
  PresentManagerData& manager_data = *GetImpl().present;
  bool published = false;
  bool paced = false;
  u32 target_blank = 0;
  {
    std::lock_guard lock(impl.mutex);
    if (impl.IsRunning()) {
      auto& textures = device.GetTextureManager().GetImpl();
      auto& draws = device.GetDrawManager().GetImpl();
      CommandList* list = impl.GetCommandList();
      PresentImage* filled = nullptr;
      PresentState present{.source = nullptr,
                           .left = 0.0f,
                           .top = 0.0f,
                           .right = 1.0f,
                           .bottom = 1.0f,
                           .aspect = 0.0f,
                           .gamma = 1.0f};
      if (list != nullptr) {
        list->UnbindTargets();
        HostTexture* source =
            texture != 0 ? device.GetTextureManager().GetHostTexture(texture) : nullptr;
        if (source == nullptr) {
          source = draws.last_resolved != nullptr ? draws.last_resolved : draws.last_target;
        }
        if (source != nullptr) {
          textures.PrepareForSampling(*source);
          HostTexture* content = textures.GetSampleSource(*source);
          if (content != nullptr && !IsDepth(content->info.format)) {
            present.source = content;
            const u32 title_width =
                source->title_width != 0 ? source->title_width : source->info.width;
            const u32 title_height =
                source->title_height != 0 ? source->title_height : source->info.height;
            present.aspect = title_height != 0
                                 ? static_cast<f32>(title_width) / static_cast<f32>(title_height)
                                 : 0.0f;
          }
        }
        OverridePresentState(present);

        if (present.source != nullptr && draws.drew_since_swap) {
          textures.PrepareForSampling(*present.source);
          HostTexture& from = *present.source;
          const auto pixels = [](f32 fraction, u32 size) {
            return static_cast<u32>(
                std::lround(std::clamp(fraction, 0.0f, 1.0f) * static_cast<f32>(size)));
          };
          const u32 x = std::min(pixels(present.left, from.info.width), from.info.width - 1);
          const u32 y = std::min(pixels(present.top, from.info.height), from.info.height - 1);
          const u32 right = std::max(pixels(present.right, from.info.width), x + 1);
          const u32 bottom = std::max(pixels(present.bottom, from.info.height), y + 1);
          {
            std::lock_guard images(manager_data.image_mutex);
            for (const PresentImageState wanted :
                 {PresentImageState::kFree, PresentImageState::kReady}) {
              const auto found = std::ranges::find(manager_data.images, wanted, &PresentImage::use);
              if (found != manager_data.images.end()) {
                found->use = PresentImageState::kFilling;
                filled = &*found;
                break;
              }
            }
          }
          if (filled != nullptr &&
              PrepareImage(impl.host, impl.frames, *filled, right - x, bottom - y, from)) {
            const ResolveCopy copy{.destination = filled->texture.get(),
                                   .level = 0,
                                   .layer = 0,
                                   .destination_x = 0,
                                   .destination_y = 0,
                                   .source = &from,
                                   .source_x = x,
                                   .source_y = y,
                                   .source_width = right - x,
                                   .source_height = bottom - y,
                                   .color_scale = 1.0f,
                                   .clamp_color = false};
            published = draws.RunCopyPass(*list, copy);
          }
        }
      }
      published = impl.SubmitList() != 0 && published;
      {
        std::lock_guard images(manager_data.image_mutex);
        if (manager_data.ramp_changed) {
          manager_data.ramp = manager_data.next_ramp;
          ++manager_data.ramp_version;
          manager_data.ramp_changed = false;
        }
        if (filled != nullptr) {
          if (published) {
            for (PresentImage& image : manager_data.images) {
              if (image.use == PresentImageState::kReady) {
                image.use = PresentImageState::kFree;
              }
            }
            filled->use = PresentImageState::kReady;
            filled->aspect = present.aspect;
            filled->gamma = present.gamma;
            ++manager_data.publish_count;
          } else {
            filled->use = PresentImageState::kFree;
          }
        }
      }
      if (published) {
        manager_data.image_ready.notify_all();
      }

      textures.DestroyIdleSurfaces();
      impl.AdvanceFrame();
      impl.DrainDestroyQueue();
      GetRenderDevice().GetShaderManager().GetImpl().SavePipelines();
      draws.drew_since_swap = false;
      draws.MarkAllDirty();

      const u32 interval = GetVBlanksPerSwap();
      if (published && interval != 0) {
        const u32 now = GetVBlankCount();
        u32 next_swap_vblank = manager_data.next_swap_vblank + interval;
        if (static_cast<i32>(next_swap_vblank - now) < 0) {
          next_swap_vblank = now;
        }
        manager_data.next_swap_vblank = next_swap_vblank;
        target_blank = next_swap_vblank - 1;
        paced = true;
      }
    } else if (impl.host.IsLost() && GetVBlanksPerSwap() != 0) {
      target_blank = GetVBlankCount() + GetVBlanksPerSwap();
      paced = true;
    }
  }

  CountSwap();
  if (IGraphicsSystem* graphics = REX_GRAPHICS()) {
    graphics->EndTitleFrame();
  }
  rex::log::AdvanceFrameNumber();
  if (paced) {
    WaitForVBlank(target_blank);
  }
  return 0;
}

void PresentManager::Present() {}

void PresentManager::SynchronizeToPresentationInterval() {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  u32 next_swap_vblank = 0;
  {
    std::lock_guard lock(impl.mutex);
    if (!impl.IsRunning()) {
      return;
    }
    next_swap_vblank = GetImpl().present->next_swap_vblank;
  }
  if (GetVBlanksPerSwap() != 0) {
    WaitForVBlank(next_swap_vblank);
  }
}

void PresentManager::InsertCallback([[maybe_unused]] u32 type, [[maybe_unused]] u32 callback,
                                    [[maybe_unused]] u32 context) {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!std::exchange(GetImpl().present->command_callback_reported, true)) {
    REXGPU_ERROR("Direct3D command callbacks are not supported");
  }
}

void PresentManager::SetGammaRamp([[maybe_unused]] u32 flags, u32 ramp) {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!impl.IsRunning()) {
    return;
  }
  const be_u16* values = GetDevice().GetMemory().GetView().TryTranslateVirtual<const be_u16*>(ramp);
  if (values == nullptr) {
    REXGPU_ERROR(
        "The gamma ramp address {:08X} is not title memory, the gamma ramp does not change", ramp);
    return;
  }
  PresentManagerData& manager_data = *GetImpl().present;
  for (u32 i = 0; i < kRampEntries; ++i) {
    for (u32 channel = 0; channel < 3; ++channel) {
      manager_data.next_ramp[i * 4 + channel] = values[channel * kRampEntries + i];
    }
  }
  manager_data.ramp_changed = true;
}

void PresentManager::OverridePresentState([[maybe_unused]] PresentState& present) {}

Result<void> PresentManager::OnAttachTitle() {
  REX_TRY_VOID(kernel::xd3d::PresentManager::OnAttachTitle());
  if (GetImpl().present == nullptr) {
    GetImpl().present = CreatePresentManagerData();
  }
  if (GetImpl().overlay == nullptr) {
    GetImpl().overlay = CreateOverlayData();
  }
  GetImpl().present->next_swap_vblank = GetVBlankCount();
  return Ok();
}

void PresentManager::OnDetachTitle() {
  if (GetImpl().present == nullptr) {
    kernel::xd3d::PresentManager::OnDetachTitle();
    return;
  }
  PresentManagerData& manager_data = *GetImpl().present;
  {
    std::lock_guard images(manager_data.image_mutex);
    for (PresentImage& image : manager_data.images) {
      if (image.use == PresentImageState::kReady) {
        image.use = PresentImageState::kFree;
      }
    }
    manager_data.release_shown_image = true;
    manager_data.ramp = IdentityRamp();
    ++manager_data.ramp_version;
  }
  manager_data.next_ramp = IdentityRamp();
  manager_data.ramp_changed = false;
  manager_data.next_swap_vblank = 0;
  kernel::xd3d::PresentManager::OnDetachTitle();
}

Result<void> PresentManager::Impl::SetSurface(const NativeWindow& window) {
  if (present == nullptr) {
    present = CreatePresentManagerData();
  }
  PresentManagerData& manager_data = *present;
  RenderDevice::Impl& impl = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(manager_data.present_mutex);
  manager_data.host = &impl.host;
  manager_data.DestroySwapChain();
  manager_data.chain_failed = false;
  manager_data.window = ToNRIWindow(window);
  if (!manager_data.window) {
    manager_data.SetOutputSize(0, 0);
  }
  if (manager_data.window && !impl.host.IsVulkan() && window.type != NativeWindow::Type::kWin32) {
    manager_data.window.reset();
    return Err(ErrorCategory::kRuntime, "Direct3D 12 presents to a Win32 window only");
  }
  if (manager_data.window && impl.host.IsCreated() && GetNRI().CreateSwapChain == nullptr) {
    manager_data.window.reset();
    return Err(ErrorCategory::kRuntime,
               "the graphics adapter cannot present to a window. Connect a display and restart the "
               "program");
  }
  return Ok();
}

void PresentManager::Impl::ResizeSurface(u32 width, u32 height) const {
  if (present == nullptr) {
    return;
  }
  PresentManagerData& manager_data = *present;
  std::lock_guard lock(manager_data.present_mutex);
  manager_data.width = width;
  manager_data.height = height;
  manager_data.swap_chain_outdated = true;
  if (manager_data.window && width != 0 && height != 0) {
    manager_data.SetOutputSize(width, height);
  }
}

FrameStatus PresentManager::Impl::WaitForFrame(u32 timeout_ms) const {
  if (present == nullptr) {
    return {};
  }
  PresentManagerData& manager_data = *present;
  std::unique_lock lock(manager_data.image_mutex);
  const bool new_frame = manager_data.image_ready.wait_for(
      lock, std::chrono::milliseconds(timeout_ms),
      [&manager_data] { return manager_data.publish_count != manager_data.last_publish_count; });
  manager_data.last_publish_count = manager_data.publish_count;
  return {.new_frame = new_frame};
}

bool PresentManager::Impl::BeginPresent() const {
  if (present == nullptr) {
    return false;
  }
  PresentManagerData& manager_data = *present;
  RenderDevice::Impl& impl = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(manager_data.present_mutex);
  if (!impl.host.IsCreated() || impl.host.IsLost() || !manager_data.window ||
      manager_data.width == 0 || manager_data.height == 0) {
    return false;
  }
  manager_data.host = &impl.host;
  if (!manager_data.ring_created) {
    if (const Result<void> created = manager_data.ring.Create(impl.host); !created) {
      REXGPU_ERROR("{}", created.error().message);
      return false;
    }
    manager_data.ring_created = true;
  }
  const bool vsync = impl.graphics == nullptr || impl.graphics->vsync.Get();
  if (manager_data.swap_chain == nullptr || manager_data.swap_chain_outdated ||
      manager_data.chain_vsync != vsync || manager_data.requested_width != manager_data.width ||
      manager_data.requested_height != manager_data.height) {
    if (!manager_data.CreateSwapChain(vsync)) {
      return false;
    }
  }

  // The command list opens before the acquire. A submit then follows every acquired image.
  CommandList* list = manager_data.ring.GetList();
  if (list == nullptr) {
    return false;
  }
  const NRIFunctions& nri = GetNRI();
  bool acquired = false;
  for (u32 attempt = 0; attempt < kAcquireAttempts && !acquired; ++attempt) {
    if (attempt != 0 && !manager_data.CreateSwapChain(vsync)) {
      return false;
    }
    const nri::Result result =
        nri.AcquireNextTexture(*manager_data.swap_chain,
                               *manager_data.acquire_fences[manager_data.frame_index % kFrameCount],
                               manager_data.target_index);
    acquired = result == nri::Result::SUCCESS;
    if (!acquired && impl.host.CheckDeviceLost(result, "swap chain acquire")) {
      return false;
    }
  }
  if (!acquired) {
    manager_data.swap_chain_outdated = true;
    return false;
  }

  const PresentImage* image = nullptr;
  u32 slot = 0;
  f32 aspect = 0.0f;
  f32 gamma = 1.0f;
  {
    std::lock_guard images(manager_data.image_mutex);
    const auto newest =
        std::ranges::find(manager_data.images, PresentImageState::kReady, &PresentImage::use);
    const bool replaced = newest != manager_data.images.end();
    if (replaced || manager_data.release_shown_image) {
      for (PresentImage& old : manager_data.images) {
        if (old.use == PresentImageState::kPresenting) {
          old.use = PresentImageState::kFree;
        }
      }
      manager_data.release_shown_image = false;
    }
    if (replaced) {
      newest->use = PresentImageState::kPresenting;
    }
    const auto shown =
        std::ranges::find(manager_data.images, PresentImageState::kPresenting, &PresentImage::use);
    if (shown != manager_data.images.end()) {
      image = &*shown;
      slot = shown->texture->slot;
      aspect = shown->aspect;
      gamma = shown->gamma;
    }
  }

  const bool ramp_ready = image != nullptr && manager_data.UploadRamp(*list);
  const nri::Pipeline* pipeline = ramp_ready ? manager_data.GetPipeline() : nullptr;

  SwapChainImage& target = manager_data.targets[manager_data.target_index];
  if (impl.host.IsVulkan()) {
    target.state.stages = nri::StageBits::COLOR_ATTACHMENT;
  }
  list->SetTargets(
      Attachment{.texture = target.texture, .view = target.view.get(), .state = &target.state},
      Attachment{});
  list->ClearColor(0, {0.0f, 0.0f, 0.0f, 1.0f});
  if (list->BeginPass() && pipeline != nullptr) {
    u32 width = manager_data.chain_width;
    u32 height = manager_data.chain_height;
    if (aspect > 0.0f) {
      if (static_cast<f32>(width) > static_cast<f32>(height) * aspect) {
        width = std::max(static_cast<u32>(std::lround(static_cast<f32>(height) * aspect)), 1u);
      } else {
        height = std::max(static_cast<u32>(std::lround(static_cast<f32>(width) / aspect)), 1u);
      }
    }
    const u32 x = (manager_data.chain_width - width) / 2;
    const u32 y = (manager_data.chain_height - height) / 2;
    PresentConstants block;
    block.textures = {slot, manager_data.ramp_slot, 0, 0};
    block.gamma = gamma;
    list->SetPipeline(*pipeline);
    list->SetRootConstants(0, &block, sizeof(block),
                           impl.host.IsVulkan() ? kHostConstantsOffsetVulkan : 0);
    list->SetViewport({.x = static_cast<f32>(x),
                       .y = static_cast<f32>(y),
                       .width = static_cast<f32>(width),
                       .height = static_cast<f32>(height),
                       .depthMin = {},
                       .depthMax = 1.0f,
                       .originBottomLeft = {}});
    list->SetScissor({.x = static_cast<i16>(x),
                      .y = static_cast<i16>(y),
                      .width = static_cast<nri::Dim_t>(width),
                      .height = static_cast<nri::Dim_t>(height)});
    list->Draw({.vertexNum = 3, .instanceNum = 1, .baseVertex = {}, .baseInstance = {}});
  }
  manager_data.frame_open = true;
  return true;
}

void PresentManager::Impl::RenderOverlays(ImDrawData& data) {
  if (present == nullptr) {
    return;
  }
  PresentManagerData& manager_data = *present;
  std::lock_guard lock(manager_data.present_mutex);
  if (!manager_data.frame_open) {
    return;
  }
  CommandList* list = manager_data.ring.GetList();
  if (list == nullptr) {
    return;
  }
  RecordOverlay({.list = list,
                 .frames = &manager_data.ring,
                 .format = manager_data.chain_format,
                 .width = manager_data.chain_width,
                 .height = manager_data.chain_height},
                data);
}

void PresentManager::Impl::EndPresent() const {
  if (present == nullptr) {
    return;
  }
  PresentManagerData& manager_data = *present;
  std::lock_guard lock(manager_data.present_mutex);
  if (!std::exchange(manager_data.frame_open, false)) {
    return;
  }
  CommandList* list = manager_data.ring.GetList();
  if (list == nullptr) {
    manager_data.swap_chain_outdated = true;
    return;
  }
  SwapChainImage& target = manager_data.targets[manager_data.target_index];
  list->UnbindTargets();
  list->Transition(target.texture, target.state, kStatePresent);
  const nri::FenceSubmitDesc wait{
      .fence = manager_data.acquire_fences[manager_data.frame_index % kFrameCount].get(),
      .value = {},
      .stages = nri::StageBits::COLOR_ATTACHMENT};
  const nri::FenceSubmitDesc signal{
      .fence = target.release_fence.get(), .value = {}, .stages = nri::StageBits::ALL};
  if (manager_data.ring.Submit(&wait, &signal) != 0) {
    const nri::Result result =
        GetNRI().QueuePresent(*manager_data.swap_chain, *target.release_fence, 0);
    if (result != nri::Result::SUCCESS &&
        !manager_data.host->CheckDeviceLost(result, "swap chain present")) {
      manager_data.swap_chain_outdated = true;
    }
  } else {
    manager_data.swap_chain_outdated = true;
  }
  manager_data.ring.AdvanceFrame();
  ++manager_data.frame_index;
}

void PresentManager::Impl::Shutdown() const {
  if (present == nullptr) {
    return;
  }
  PresentManagerData& manager_data = *present;
  std::lock_guard lock(manager_data.present_mutex);
  if (manager_data.host != nullptr) {
    manager_data.DestroySwapChain();
    if (manager_data.ring_created) {
      manager_data.ring.WaitIdle();
      manager_data.ring.Destroy();
      manager_data.ring_created = false;
    }
  }
  manager_data.window.reset();
  manager_data.SetOutputSize(0, 0);
}

}  // namespace rex::gpu::xd3d
