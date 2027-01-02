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
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/chrono.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/platform/perf.h>
#include <rex/ppc/call.h>
#include <rex/utility.h>

#include "gpu/vblank_pacing.h"
#include "gpu/xd3d/device_state.h"
#include "gpu/xenos/host/present_policy.h"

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
constexpr u32 kMaxWaitingPresents = 4;
constexpr u32 kRampEntries = 256;
constexpr u32 kPWLSegments = 128;
constexpr u32 kRampBytes = sizeof(u16) * kRampEntries * 4;
constexpr u32 kUploadPlacementAlignment = 512;
constexpr u32 kAcquireAttempts = 2;
constexpr std::chrono::milliseconds kWindowSizeSettleTime{250};
constexpr std::chrono::milliseconds kImageTakeTimeout{250};
constexpr std::chrono::milliseconds kStopCheckInterval{10};
constexpr u32 kMaxRenderSize = 16384;

// Reduces one side of an area to the largest size with the ratio inside it. 0 keeps the area.
void FitAspect(u32& width, u32& height, f32 aspect) {
  if (aspect <= 0.0f) {
    return;
  }
  if (static_cast<f32>(width) > static_cast<f32>(height) * aspect) {
    width = std::max(static_cast<u32>(std::lround(static_cast<f32>(height) * aspect)), 1u);
  } else {
    height = std::max(static_cast<u32>(std::lround(static_cast<f32>(width) / aspect)), 1u);
  }
}

bool ParseRenderSize(std::string_view text, u32& width_out, u32& height_out) {
  const char* begin = text.data();
  const char* end = begin + text.size();
  u32 width = 0;
  u32 height = 0;
  const auto first = std::from_chars(begin, end, width);
  if (first.ec != std::errc() || first.ptr == end || *first.ptr != 'x') {
    return false;
  }
  const auto second = std::from_chars(first.ptr + 1, end, height);
  if (second.ec != std::errc() || second.ptr != end || width == 0 || height == 0 ||
      width > kMaxRenderSize || height > kMaxRenderSize) {
    return false;
  }
  width_out = width;
  height_out = height;
  return true;
}

// reported holds the last invalid value, which is logged once.
f32 ParsePresentAspectRatio(const std::string& setting, const VideoMode& video_mode,
                            PixelSize window, std::string& reported) {
  const f32 video = video_mode.height != 0
                        ? static_cast<f32>(video_mode.width) / static_cast<f32>(video_mode.height)
                        : 0.0f;
  if (setting.empty()) {
    reported.clear();
    return video;
  }
  if (setting == "stretch") {
    reported.clear();
    return 0.0f;
  }
  if (setting == "auto") {
    reported.clear();
    return window.width != 0 && window.height != 0
               ? static_cast<f32>(window.width) / static_cast<f32>(window.height)
               : video;
  }
  u32 width = 0;
  u32 height = 0;
  if (TryParsePresentAspect(setting, width, height)) {
    reported.clear();
    return static_cast<f32>(width) / static_cast<f32>(height);
  }
  if (std::exchange(reported, setting) != setting) {
    REXGPU_WARN(
        "gpu.xd3d.present_aspect_ratio must be empty, auto, stretch or a ratio such as 16:9, and "
        "{} is "
        "none of them. The ratio of the video mode is used",
        setting);
  }
  return video;
}

using GammaRamp = std::array<u16, size_t{kRampEntries} * 4>;

// The ramp of linear segments applies to front buffers with 10 bit components.
bool UsesPWLRamp(const HostTexture& front_buffer) {
  const xenos::TextureFormat format = GetTitleFormat(front_buffer.title_format);
  return format == xenos::TextureFormat::k_2_10_10_10 ||
         format == xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16;
}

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

const be_u16* FindGammaRamp(const kernel::GuestMemory& memory, u32 address) {
  const be_u16* values = memory.GetView().TryTranslateVirtual<const be_u16*>(address);
  if (values == nullptr) {
    REXGPU_ERROR(
        "The gamma ramp address {:08X} is not title memory, the gamma ramp does not change",
        address);
  }
  return values;
}

enum class PresentImageState : u8 { kFree, kFilling, kReady, kPresenting };

struct PresentImage {
  std::unique_ptr<HostTexture> texture;
  PresentImageState use = PresentImageState::kFree;
  f32 aspect = 0.0f;
  u64 frame_number = 0;
  bool frame_limit_applied = false;
  GammaRamp ramp = IdentityRamp();
  u64 ramp_version = 0;
  // The submit of the title ring that filled the image.
  u64 submit_value = 0;
};

struct SwapChainImage {
  nri::Texture* texture = nullptr;
  NRIPtr<nri::Descriptor> view;
  NRIPtr<nri::Fence> release_fence;
  nri::AccessLayoutStage state = kStateUndefined;
};

struct PresentConstants {
  std::array<u32, 2> textures{};
  std::array<f32, 2> source_size{};
  std::array<f32, 2> texels_per_pixel{};
  std::array<std::byte, kHostConstantBytes - 6 * sizeof(u32)> unused{};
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

bool HasHandle(const NativeWindow& window) {
  switch (window.type) {
    case NativeWindow::Type::kX11:
    case NativeWindow::Type::kWayland:
      return window.window != nullptr && window.display != nullptr;
    case NativeWindow::Type::kCocoa:
      return window.layer != nullptr;
    default:
      return window.window != nullptr;
  }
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
  std::condition_variable image_taken;
  std::array<PresentImage, kPresentImageCount> images;
  u64 publish_count = 0;
  u64 last_publish_count = 0;
  u64 replaced_count = 0;
  bool queue_full = false;
  u32 waiting_presents = 0;  // the presents in a row that left a frame waiting
  GammaRamp ramp = IdentityRamp();
  u64 ramp_version = 1;
  bool release_shown_image = false;
  bool has_window = false;
  bool takes_images = false;  // false after a failed present and after a wait that ran out of time

  // Under the renderer mutex.
  GammaRamp next_ramp = IdentityRamp();
  GammaRamp next_pwl_ramp = IdentityRamp();
  bool ramp_changed = false;
  bool uses_pwl_ramp = false;
  u32 next_swap_vblank = 0;
  // At which the last swap is shown, when that does not follow from next_swap_vblank.
  std::optional<u32> moved_swap_vblank;
  bool synchronized = false;  // the title waited for next_swap_vblank before its next swap
  std::chrono::steady_clock::time_point next_frame_time;
  bool limit_applied = false;

  // Under the renderer mutex, for the ShowFrame call of a swap.
  bool takes_frame = false;
  bool frame_copied = false;
  PresentImage* filled = nullptr;

  std::atomic<u64> window_size{0};  // the width in the low half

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

  PresentImage* FindOldestReadyImage();
  void KeepNewestReadyImage();
  void ApplyRampToImages();
  void SetWindow(const std::optional<nri::Window>& new_window);
  void StopTakingImages();
  // Holds no lock of the renderer while it waits.
  void WaitForImageTaken();
  void SetWindowSize(u32 new_width, u32 new_height);
  void DestroySwapChain();
  bool CreateSwapChain(bool vsync);
  bool UploadRamp(CommandList& list, const GammaRamp& values, u64 version);
  const nri::Pipeline* GetPipeline();
};

PresentImage* PresentManagerData::FindOldestReadyImage() {
  PresentImage* oldest = nullptr;
  for (PresentImage& image : images) {
    if (image.use == PresentImageState::kReady &&
        (oldest == nullptr || image.frame_number < oldest->frame_number)) {
      oldest = &image;
    }
  }
  return oldest;
}

void PresentManagerData::KeepNewestReadyImage() {
  for (PresentImage& image : images) {
    if (image.use == PresentImageState::kReady && image.frame_number != publish_count) {
      image.use = PresentImageState::kFree;
      ++replaced_count;
    }
  }
}

void PresentManagerData::ApplyRampToImages() {
  for (PresentImage& image : images) {
    image.ramp = ramp;
    image.ramp_version = ramp_version;
  }
}

void PresentManagerData::SetWindow(const std::optional<nri::Window>& new_window) {
  window = new_window;
  {
    std::lock_guard images_lock(image_mutex);
    has_window = window.has_value();
    takes_images = false;
  }
  image_taken.notify_all();
}

void PresentManagerData::StopTakingImages() {
  {
    std::lock_guard images_lock(image_mutex);
    takes_images = false;
  }
  image_taken.notify_all();
}

void PresentManagerData::WaitForImageTaken() {
  const auto deadline = std::chrono::steady_clock::now() + kImageTakeTimeout;
  std::unique_lock lock(image_mutex);
  while (!image_taken.wait_for(lock, kStopCheckInterval, [this] {
    return !takes_images ||
           std::ranges::find(images, PresentImageState::kReady, &PresentImage::use) == images.end();
  })) {
    if (std::chrono::steady_clock::now() >= deadline) {
      takes_images = false;
      return;
    }
    lock.unlock();
    kernel::KernelThread::ThrowIfStopRequested();
    lock.lock();
  }
}

void PresentManagerData::SetWindowSize(u32 new_width, u32 new_height) {
  window_size.store(u64{new_width} | u64{new_height} << 32, std::memory_order_relaxed);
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
  SetWindowSize(chain_width, chain_height);
  return true;
}

bool PresentManagerData::UploadRamp(CommandList& list, const GammaRamp& values, u64 version) {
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

  if (version == ramp_uploaded) {
    return true;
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
    : kernel::xd3d::PresentManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

PresentManager::~PresentManager() = default;

PresentManager::Impl::Impl(PresentManager& owner)
    : owner(owner), present(CreatePresentManagerData()), overlay(CreateOverlayData()) {}

PixelSize PresentManager::GetWindowSize() const {
  const auto& present = GetImpl().present;
  const u64 size = present != nullptr ? present->window_size.load(std::memory_order_relaxed) : 0;
  return {static_cast<u32>(size), static_cast<u32>(size >> 32)};
}

std::optional<f32> PresentManager::GetPresentAspectRatio() const {
  const Impl& impl = GetImpl();
  std::lock_guard lock(impl.frame_size_mutex);
  return impl.aspect_ratio;
}

PixelSize TextureManager::GetRenderSize() const {
  PresentManager::Impl& frame = GetRenderDevice().GetPresentManager().GetImpl();
  std::lock_guard lock(frame.frame_size_mutex);
  return frame.render_size;
}

PixelSize TextureManager::ComputeRenderSize(PixelSize title, PixelSize window) {
  RenderDevice& device = GetRenderDevice();
  RenderDevice::Impl& render = device.GetImpl();
  std::lock_guard lock(render.mutex);
  const std::string setting =
      render.settings != nullptr ? render.settings->render_size.Get() : std::string();
  std::string& reported = device.GetPresentManager().GetImpl().reported_render_size;
  PixelSize size = title;
  if (setting == "auto") {
    reported.clear();
    if (window.width != 0 && window.height != 0) {
      size = window;
      if (const std::optional<f32> aspect =
              device.GetPresentManager().ComputePresentAspectRatio(window)) {
        FitAspect(size.width, size.height, *aspect);
      }
    }
  } else if (setting.empty() || setting == "title" ||
             ParseRenderSize(setting, size.width, size.height)) {
    reported.clear();
  } else if (std::exchange(reported, setting) != setting) {
    REXGPU_WARN(
        "gpu.xd3d.render_size must be title, auto or a size such as 1920x1080, and {} is none of "
        "them. The title size is used",
        setting);
  }
  if (render.graphics != nullptr) {
    size.width *= static_cast<u32>(render.graphics->resolution_scale_x.Get());
    size.height *= static_cast<u32>(render.graphics->resolution_scale_y.Get());
  }
  return size;
}

std::optional<f32> PresentManager::ComputePresentAspectRatio(PixelSize window) {
  RenderDevice& device = GetRenderDevice();
  RenderDevice::Impl& render = device.GetImpl();
  std::lock_guard lock(render.mutex);
  const std::string setting =
      render.settings != nullptr ? render.settings->present_aspect_ratio.Get() : std::string();
  const f32 aspect = ParsePresentAspectRatio(setting, device.GetVideoMode(), window,
                                             GetImpl().reported_present_aspect_ratio);
  if (aspect <= 0.0f) {
    return std::nullopt;
  }
  return aspect;
}

void PresentManager::ShowFrame(HostTexture& frame) {
  RenderDevice& device = GetRenderDevice();
  RenderDevice::Impl& impl = device.GetImpl();
  std::lock_guard lock(impl.mutex);
  PresentManagerData& manager_data = *GetImpl().present;
  if (!std::exchange(manager_data.takes_frame, false)) {
    REXGPU_WARN_FIRST(1,
                      "PresentManager::ShowFrame shows one frame in each swap, and another call "
                      "does nothing");
    return;
  }
  auto& textures = device.GetTextureManager().GetImpl();
  HostTexture& from = *textures.GetSampleSource(frame);
  if (from.texture == nullptr || IsDepth(from.info.format)) {
    return;
  }
  textures.PrepareForSampling(from);
  CommandList* list = impl.GetCommandList();
  if (list == nullptr) {
    return;
  }
  list->UnbindTargets();
  {
    std::lock_guard images(manager_data.image_mutex);
    const auto unused =
        std::ranges::find(manager_data.images, PresentImageState::kFree, &PresentImage::use);
    PresentImage* next =
        unused != manager_data.images.end() ? &*unused : manager_data.FindOldestReadyImage();
    if (next != nullptr) {
      if (next->use == PresentImageState::kReady) {
        manager_data.queue_full = true;
        ++manager_data.replaced_count;
      }
      next->use = PresentImageState::kFilling;
      manager_data.filled = next;
    }
  }
  PresentImage* filled = manager_data.filled;
  if (filled == nullptr ||
      !PrepareImage(impl.host, impl.frames, *filled, from.info.width, from.info.height, from)) {
    return;
  }
  const ResolveCopy copy{.destination = filled->texture.get(),
                         .level = 0,
                         .layer = 0,
                         .destination_x = 0,
                         .destination_y = 0,
                         .source = &from,
                         .source_x = 0,
                         .source_y = 0,
                         .source_width = from.info.width,
                         .source_height = from.info.height,
                         .color_scale = 1.0f};
  manager_data.frame_copied = device.GetDrawManager().GetImpl().RunCopyPass(*list, copy);
}

void PresentManager::Impl::EnsureFrameSize() {
  if (!frame_size_computed) {
    UpdateFrameSize(false);
  }
}

void PresentManager::Impl::ResetFrameSize() {
  frame_size_computed = false;
  swapped = {};
  pending_window = {};
  surfaces_requested.store(false, std::memory_order_relaxed);
  std::lock_guard lock(frame_size_mutex);
  title_size = {};
  render_size = {};
  aspect_ratio.reset();
}

void PresentManager::Impl::UpdateFrameSize(bool at_swap, std::optional<f32> aspect) {
  RenderDevice& device = owner.GetRenderDevice();
  const VideoMode& video_mode = device.GetVideoMode();

  PixelSize title{owner.GetBackBufferWidth(), owner.GetBackBufferHeight()};
  if (title.width == 0 || title.height == 0) {
    title = swapped.width != 0 ? swapped : PixelSize{video_mode.width, video_mode.height};
  }
  title.width = std::max(title.width, 1u);
  title.height = std::max(title.height, 1u);

  const bool first = !frame_size_computed;
  PixelSize window = owner.GetWindowSize();
  if (at_swap && !first) {
    bool settled = true;
    if (window == used_window) {
      pending_window = used_window;
    } else if (window != pending_window) {
      pending_window = window;
      pending_since = std::chrono::steady_clock::now();
      settled = false;
    } else {
      settled = std::chrono::steady_clock::now() - pending_since >= kWindowSizeSettleTime;
    }
    if (!settled) {
      window = used_window;
    }
  }
  used_window = window;

  const PixelSize previous_title = title_size;
  const PixelSize previous_render = render_size;
  // An override that creates a surface reads the title size.
  if (first) {
    frame_size_computed = true;
    std::lock_guard lock(frame_size_mutex);
    title_size = title;
    render_size = title;
  }
  PixelSize size = device.GetTextureManager().ComputeRenderSize(title, used_window);
  size.width = std::max(size.width, 1u);
  size.height = std::max(size.height, 1u);
  {
    std::lock_guard lock(frame_size_mutex);
    title_size = title;
    render_size = size;
    if (at_swap) {
      aspect_ratio = aspect && *aspect > 0.0f ? aspect : std::nullopt;
    }
  }

  const bool changed = !first && (title != previous_title || size != previous_render);
  const bool requested = at_swap && surfaces_requested.exchange(false, std::memory_order_acq_rel);
  if (changed || requested) {
    device.GetTextureManager().GetImpl().RecreateSurfaces();
  }
}

i32 PresentManager::Swap(u32 texture, [[maybe_unused]] u32 scaler) {
  REX_PROFILE_SCOPE("PresentManager::Swap");
  RenderDevice& device = GetRenderDevice();
  RenderDevice::Impl& impl = device.GetImpl();
  PresentManagerData& manager_data = *GetImpl().present;
  bool waits = false;
  {
    std::unique_lock lock(impl.mutex);
    waits = impl.IsRunning();
    if (waits) {
      auto& textures = device.GetTextureManager().GetImpl();
      device.GetQueryManager().GetImpl().CloseSlot();
      CommandList* list = impl.GetCommandList();
      GetImpl().EnsureFrameSize();
      const std::optional<f32> aspect = ComputePresentAspectRatio(GetImpl().used_window);
      manager_data.filled = nullptr;
      manager_data.frame_copied = false;
      bool uses_pwl_ramp = manager_data.uses_pwl_ramp;
      if (list != nullptr) {
        list->UnbindTargets();
        HostTexture* source =
            texture != 0 ? device.GetTextureManager().GetHostTexture(texture) : nullptr;
        if (source != nullptr && source->title_width != 0 && GetImpl().swapped.width == 0) {
          GetImpl().swapped = {source->title_width, source->title_height};
        }
        if (source == nullptr) {
          REXGPU_WARN_FIRST(
              4, "A swap of the unknown front texture 0x{:08X} keeps the last picture", texture);
        } else {
          uses_pwl_ramp = UsesPWLRamp(*source);
          textures.PrepareForSampling(*textures.GetSampleSource(*source));
          if (!IsDepth(source->info.format)) {
            manager_data.takes_frame = true;
            ShowFrame(*source);
            manager_data.takes_frame = false;
          }
        }
      }
      PresentImage* filled = std::exchange(manager_data.filled, nullptr);
      const u64 submit_value = impl.SubmitList();
      const bool published = submit_value != 0 && manager_data.frame_copied;
      {
        std::lock_guard images(manager_data.image_mutex);
        if (manager_data.ramp_changed || uses_pwl_ramp != manager_data.uses_pwl_ramp) {
          manager_data.ramp = uses_pwl_ramp ? manager_data.next_pwl_ramp : manager_data.next_ramp;
          manager_data.uses_pwl_ramp = uses_pwl_ramp;
          ++manager_data.ramp_version;
          manager_data.ramp_changed = false;
          if (filled == nullptr || !published) {
            manager_data.ApplyRampToImages();
          }
        }
        if (filled != nullptr) {
          if (published) {
            filled->use = PresentImageState::kReady;
            filled->aspect = aspect.value_or(0.0f);
            filled->frame_limit_applied = std::exchange(manager_data.limit_applied, false);
            filled->frame_number = ++manager_data.publish_count;
            filled->ramp = manager_data.ramp;
            filled->ramp_version = manager_data.ramp_version;
            filled->submit_value = submit_value;
            if (std::exchange(manager_data.queue_full, false)) {
              manager_data.KeepNewestReadyImage();
            }
            if (manager_data.publish_count == 1) {
              REXGPU_INFO("The first frame of the title is {} by {} pixels",
                          filled->texture->info.width, filled->texture->info.height);
            }
          } else {
            filled->use = PresentImageState::kFree;
          }
        }
        REX_PROFILE_PLOT("gpu/xd3d/replaced_frames", manager_data.replaced_count);
      }
      if (published) {
        manager_data.image_ready.notify_all();
      }

      impl.WaitForNextFrame(lock);
      // The title can be gone after the wait.
      if (impl.IsAttached()) {
        impl.AdvanceFrame();
        impl.DrainDestroyQueue();
        textures.DestroyIdleSurfaces();
        textures.DestroyIdleTextures();
        device.GetBufferManager().GetImpl().DestroyIdleBuffers();
        GetRenderDevice().GetShaderManager().GetImpl().SavePipelines();
        GetImpl().UpdateFrameSize(true, aspect);
        device.GetDrawManager().GetImpl().MarkAllDirty();
      }
    }
    waits = waits || impl.host.IsLost();
  }

  u32 vblank = 0;
  u32 percent_scanned = 0;
  {
    std::lock_guard lock(impl.mutex);
    const bool running = impl.IsRunning();
    const bool immediate = GetVBlanksPerSwap() == 0;
    const u32 interval = GetImpl().GetSwapInterval();
    percent_scanned = GetImpl().GetScannedPercent();
    vblank = GetVBlankCount();
    if (running && interval != 0) {
      vblank = GetImpl().ComputeSwapVBlank(manager_data.next_swap_vblank + interval, immediate);
    } else if (!running && impl.host.IsLost()) {
      vblank += interval;
    }
  }
  const u32 swap_vblank = QueueSwap(vblank, percent_scanned);
  {
    std::lock_guard lock(impl.mutex);
    manager_data.moved_swap_vblank.reset();
    if (HasAsynchronousSwaps()) {
      manager_data.next_swap_vblank = swap_vblank;
      manager_data.moved_swap_vblank = swap_vblank;
    } else if (swap_vblank != vblank) {
      manager_data.moved_swap_vblank = swap_vblank;
    }
  }
  if (IGraphicsSystem* graphics = REX_GRAPHICS()) {
    graphics->EndTitleFrame();
  }
  rex::log::AdvanceFrameNumber();
  if (waits) {
    WaitAfterSwap();
  }
  return 0;
}

u32 PresentManager::Impl::GetScannedPercent() const {
  const RenderDevice& device = owner.GetRenderDevice();
  const GraphicsSettings* graphics = device.GetImpl().graphics;
  const u32 title_rate = owner.GetRefreshRate();
  const u64 period = GetVblankIntervalTicks(
      graphics != nullptr ? graphics->vblank_rate.Get() : 0.0,
      title_rate != 0 ? static_cast<f64>(title_rate) : device.GetVideoMode().refresh_rate,
      Clock::GetGuestTickFrequency());
  const u64 last_vblank = vblank_ticks.load(std::memory_order_relaxed);
  const u64 elapsed = Clock::GetGuestTickCount() - last_vblank;
  return static_cast<u32>(std::min<u64>(elapsed * 100 / period + 1, 100));
}

u32 PresentManager::Impl::GetSwapInterval() const {
  const u32 interval = owner.GetVBlanksPerSwap();
  if (interval != 0) {
    return interval;
  }
  std::lock_guard images(present->image_mutex);
  return present->has_window && !present->takes_images ? 1 : 0;
}

u32 PresentManager::Impl::ComputeSwapVBlank(u32 target, bool immediate) const {
  const u32 now = owner.GetVBlankCount();
  if (static_cast<i32>(target - now) > 0) {
    return target;
  }
  const auto& render_states = owner.GetRenderDevice().GetStateManager().GetImpl().render_states;
  const u32 threshold =
      render_states[static_cast<size_t>(kernel::xd3d::RenderStateType::kPresentImmediateThreshold)]
          .value_or(0);
  return !immediate && GetScannedPercent() > threshold ? now + 1 : now;
}

void PresentManager::WaitAfterSwap() {
  using Clock = std::chrono::steady_clock;
  const bool immediate = GetVBlanksPerSwap() == 0;
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  std::optional<u32> target_blank;
  Clock::time_point frame_time;
  {
    std::lock_guard lock(impl.mutex);
    const bool running = impl.IsRunning();
    if (!running && !impl.host.IsLost()) {
      return;
    }
    PresentManagerData& manager_data = *GetImpl().present;
    const bool synchronized = std::exchange(manager_data.synchronized, false);
    const u32 interval = GetImpl().GetSwapInterval();
    const std::optional<u32> moved = std::exchange(manager_data.moved_swap_vblank, std::nullopt);
    if (interval != 0 && running) {
      const u32 next_swap_vblank =
          moved ? *moved
                : GetImpl().ComputeSwapVBlank(manager_data.next_swap_vblank + interval, immediate);
      manager_data.next_swap_vblank = next_swap_vblank;
      if (!synchronized) {
        target_blank = next_swap_vblank - 1;
      }
    } else if (interval != 0) {
      target_blank = GetVBlankCount() + interval;
    }
    const f64 limit = impl.graphics != nullptr ? impl.graphics->frame_limit.Get() : 0.0;
    if (limit > 0.0) {
      const auto period = std::chrono::duration_cast<Clock::duration>(
          std::chrono::duration<f64>(1.0 / std::max(limit, 1.0)));
      frame_time = std::max(manager_data.next_frame_time + period, Clock::now());
      manager_data.next_frame_time = frame_time;
      manager_data.limit_applied = true;
    }
  }
  if (target_blank) {
    WaitForVBlank(*target_blank);
  }
  if (immediate) {
    GetImpl().present->WaitForImageTaken();
  }
  const auto remaining = std::chrono::ceil<std::chrono::microseconds>(frame_time - Clock::now());
  if (remaining.count() > 0) {
    kernel::KernelThread::SleepFor(remaining);
  }
}

void PresentManager::Present() {
  RenderDevice& device = GetRenderDevice();
  u32 back_buffer = 0;
  {
    std::lock_guard lock(device.GetImpl().mutex);
    if (device.GetImpl().IsRunning()) {
      back_buffer = device.GetStateManager().GetImpl().auto_back_buffer;
    }
  }
  Swap(back_buffer, 0);
  std::lock_guard lock(device.GetImpl().mutex);
  if (back_buffer == 0 || !device.GetImpl().IsRunning()) {
    return;
  }
  StateManager& states = device.GetStateManager();
  const kernel::xd3d::Viewport viewport = states.GetImpl().viewport;
  const kernel::xd3d::Rect scissor = states.GetImpl().scissor;
  states.SetRenderTarget(0, back_buffer);
  states.SetViewport(MappedPtr<const kernel::xd3d::Viewport>::FromHost(&viewport));
  states.SetScissorRect(MappedPtr<const kernel::xd3d::Rect>::FromHost(&scissor));
}

void PresentManager::SynchronizeToPresentationInterval() {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  u32 next_swap_vblank = 0;
  {
    std::lock_guard lock(impl.mutex);
    if (!impl.IsRunning() || GetVBlanksPerSwap() == 0) {
      return;
    }
    PresentManagerData& manager_data = *GetImpl().present;
    next_swap_vblank = manager_data.next_swap_vblank;
    manager_data.synchronized = true;
  }
  WaitForVBlank(next_swap_vblank);
}

void PresentManager::SetSwapMode(u32 asynchronous) {
  SetAsynchronousSwaps(asynchronous != 0);
}

void PresentManager::QuerySwapStatus(MappedPtr<kernel::xd3d::SwapStatus> status) {
  if (!status) {
    return;
  }
  u32 submitted = 0;
  u32 shown = 0;
  do {
    submitted = GetSwapCount();
    shown = GetShownSwapCount();
  } while (submitted != GetSwapCount());
  status->flags = 0;
  status->swap = submitted;
  status->enqueued_count = submitted - shown;
}

void PresentManager::InsertCallback([[maybe_unused]] u32 type, u32 callback, u32 context) {
  if (callback == 0) {
    return;
  }
  const Result<::PPCFunc*> function = kernel::GetCurrentRuntime().FindFunction(callback);
  if (!function) {
    REXGPU_WARN_FIRST(4, "A Direct3D command callback did not run, {}", function.error().message);
    return;
  }
  ppc::HostToGuestCall<void>(*function, context);
}

void PresentManager::SetGammaRamp([[maybe_unused]] u32 flags, u32 ramp) {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!impl.IsRunning()) {
    return;
  }
  const be_u16* values = FindGammaRamp(GetDevice().GetMemory(), ramp);
  if (values == nullptr) {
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

void PresentManager::SetPWLGamma([[maybe_unused]] u32 flags, u32 ramp) {
  RenderDevice::Impl& impl = GetRenderDevice().GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!impl.IsRunning()) {
    return;
  }
  const be_u16* values = FindGammaRamp(GetDevice().GetMemory(), ramp);
  if (values == nullptr) {
    return;
  }
  PresentManagerData& manager_data = *GetImpl().present;
  for (u32 i = 0; i < kRampEntries; ++i) {
    // The segments cover the 10 bit inputs in steps of 8, and the low 6 bits of a value are unused.
    const u32 input = (i * 1023 + 127) / 255;
    for (u32 channel = 0; channel < 3; ++channel) {
      const be_u16* segment = values + size_t{2} * (channel * kPWLSegments + input / 8);
      const u32 base = u16{segment[0]} & ~0x3Fu;
      const u32 delta = u16{segment[1]} & ~0x3Fu;
      const f32 level = (static_cast<f32>(base) + static_cast<f32>((input % 8) * delta) / 8.0f) /
                        (64.0f * 1023.0f);
      manager_data.next_pwl_ramp[i * 4 + channel] =
          static_cast<u16>(std::lround(std::min(level, 1.0f) * 65535.0f));
    }
  }
  manager_data.ramp_changed = true;
}

Result<void> PresentManager::OnAttachTitle() {
  REX_TRY_VOID(kernel::xd3d::PresentManagerBase::OnAttachTitle());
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
  GetImpl().ResetFrameSize();
  if (GetImpl().present == nullptr) {
    kernel::xd3d::PresentManagerBase::OnDetachTitle();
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
    manager_data.ApplyRampToImages();
    manager_data.queue_full = false;
  }
  manager_data.image_taken.notify_all();
  manager_data.next_ramp = IdentityRamp();
  manager_data.next_pwl_ramp = IdentityRamp();
  manager_data.ramp_changed = false;
  manager_data.uses_pwl_ramp = false;
  manager_data.next_swap_vblank = 0;
  manager_data.moved_swap_vblank.reset();
  manager_data.synchronized = false;
  manager_data.next_frame_time = {};
  manager_data.limit_applied = false;
  kernel::xd3d::PresentManagerBase::OnDetachTitle();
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
  manager_data.SetWindow(ToNRIWindow(window));
  if (!manager_data.window) {
    manager_data.SetWindowSize(0, 0);
  }
  if (manager_data.window && !HasHandle(window)) {
    manager_data.SetWindow(std::nullopt);
    manager_data.SetWindowSize(0, 0);
    return Err(ErrorCategory::kRuntime, "the window has no handle to present to");
  }
  if (manager_data.window && !impl.host.IsVulkan() && window.type != NativeWindow::Type::kWin32) {
    manager_data.SetWindow(std::nullopt);
    return Err(ErrorCategory::kRuntime, "Direct3D 12 presents to a Win32 window only");
  }
  if (manager_data.window && impl.host.IsCreated() && GetNRI().CreateSwapChain == nullptr) {
    manager_data.SetWindow(std::nullopt);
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
    manager_data.SetWindowSize(width, height);
  }
}

FrameStatus PresentManager::Impl::WaitForFrame(u32 timeout_ms) const {
  if (present == nullptr) {
    return {};
  }
  PresentManagerData& manager_data = *present;
  std::unique_lock lock(manager_data.image_mutex);
  const bool new_frame = manager_data.image_ready.wait_for(
      lock, std::chrono::milliseconds(timeout_ms), [&manager_data] {
        return manager_data.takes_images
                   ? manager_data.FindOldestReadyImage() != nullptr
                   : manager_data.publish_count != manager_data.last_publish_count;
      });
  manager_data.last_publish_count = manager_data.publish_count;
  const PresentImage* next = manager_data.FindOldestReadyImage();
  return {.new_frame = new_frame,
          .frame_limit_applied = new_frame && next != nullptr && next->frame_limit_applied};
}

bool PresentManager::Impl::BeginPresent() const {
  if (present == nullptr) {
    return false;
  }
  PresentManagerData& manager_data = *present;
  RenderDevice::Impl& impl = owner.GetRenderDevice().GetImpl();
  std::lock_guard lock(manager_data.present_mutex);
  bool began = false;
  const ScopeGuard stop_taking([&manager_data, &began] {
    if (!began) {
      manager_data.StopTakingImages();
    }
  });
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
  bool new_chain = false;
  if (manager_data.swap_chain == nullptr || manager_data.swap_chain_outdated ||
      manager_data.chain_vsync != vsync || manager_data.requested_width != manager_data.width ||
      manager_data.requested_height != manager_data.height) {
    new_chain = true;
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
    if (attempt != 0) {
      new_chain = true;
      if (!manager_data.CreateSwapChain(vsync)) {
        return false;
      }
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
  std::array<f32, 2> source_size{};
  f32 aspect = 0.0f;
  GammaRamp ramp;
  u64 ramp_version = 0;
  u64 submit_value = 0;
  {
    std::lock_guard images(manager_data.image_mutex);
    if (new_chain || !manager_data.takes_images ||
        manager_data.waiting_presents >= kMaxWaitingPresents) {
      manager_data.KeepNewestReadyImage();
    }
    PresentImage* next = manager_data.FindOldestReadyImage();
    if (next != nullptr || manager_data.release_shown_image) {
      for (PresentImage& old : manager_data.images) {
        if (old.use == PresentImageState::kPresenting) {
          old.use = PresentImageState::kFree;
        }
      }
      manager_data.release_shown_image = false;
    }
    if (next != nullptr) {
      next->use = PresentImageState::kPresenting;
    }
    manager_data.waiting_presents =
        manager_data.FindOldestReadyImage() != nullptr ? manager_data.waiting_presents + 1 : 0;
    manager_data.takes_images = true;
    const auto shown =
        std::ranges::find(manager_data.images, PresentImageState::kPresenting, &PresentImage::use);
    if (shown != manager_data.images.end()) {
      image = &*shown;
      slot = shown->texture->slot;
      source_size = {static_cast<f32>(shown->texture->info.width),
                     static_cast<f32>(shown->texture->info.height)};
      aspect = shown->aspect;
      ramp = shown->ramp;
      ramp_version = shown->ramp_version;
      submit_value = shown->submit_value;
    }
  }
  manager_data.image_taken.notify_all();
  // After the notify, for which the render thread can wait.
  if (!impl.frames.WaitForSubmit(submit_value)) {
    // The list that filled the image never ran. The device is lost.
    std::lock_guard images(manager_data.image_mutex);
    for (PresentImage& taken : manager_data.images) {
      if (taken.use == PresentImageState::kPresenting) {
        taken.use = PresentImageState::kFree;
      }
    }
    return false;
  }
  began = true;

  const bool ramp_ready = image != nullptr && manager_data.UploadRamp(*list, ramp, ramp_version);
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
    FitAspect(width, height, aspect);
    const u32 x = (manager_data.chain_width - width) / 2;
    const u32 y = (manager_data.chain_height - height) / 2;
    PresentConstants block;
    block.textures = {slot, manager_data.ramp_slot};
    block.source_size = source_size;
    block.texels_per_pixel = {source_size[0] / static_cast<f32>(width),
                              source_size[1] / static_cast<f32>(height)};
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
  manager_data.ring.DestroyUnused();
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
  manager_data.SetWindow(std::nullopt);
  manager_data.SetWindowSize(0, 0);
}

}  // namespace rex::gpu::xd3d
