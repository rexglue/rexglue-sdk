/**
 * @file        gpu/xd3d/module.cpp
 * @brief       The module of the XD3D renderer and its driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <string>
#include <thread>

#include <rex/chrono.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/logging/log_category.h>
#include <rex/memory/host.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#if REX_PLATFORM_WIN32
#include "gpu/xd3d/d3d12_depth_bias.h"
#endif
#include "gpu/xd3d/device_state.h"
#include "gpu/xenos/host/d3d12/d3d12_settings.h"
#include "gpu/xenos/host/vulkan/vulkan_settings.h"

namespace rex::gpu::xd3d {

namespace {

// A thread that ended while it held the renderer mutex never releases it.
constexpr std::chrono::milliseconds kDetachLockTimeout{250};

std::atomic<XD3DSettings*> loaded_settings{nullptr};

}  // namespace

XD3DSettings* GetSettings() {
  return loaded_settings.load(std::memory_order_acquire);
}

class XD3DGraphicsDriver final : public IGraphicsDriver {
 public:
  [[nodiscard]] Result<void> Connect(ISettingsRegistry& registry, const GraphicsSettings* graphics);
  void Disconnect();
  [[nodiscard]] Result<void> Init(IInterfaceFactory& factory);
  void Shutdown();

  bool RequiresVulkanSurface() const override { return SelectAPI() == HostAPI::kVulkan; }
  kernel::xd3d::DeviceBase* GetXD3DDevice() override { return device_; }
  bool IsDeviceLost() const override {
    return device_ != nullptr && device_->GetImpl().host.IsLost();
  }
  Result<void> SetSurface(const NativeWindow& window) override;
  Result<void> AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                           IPhysicalWriteWatch& watch, IGuestInterrupts& interrupts) override;
  void DetachTitle() override;
  void OnVBlank(IGuestInterrupts& interrupts) override;
  FrameStatus WaitForFrame(u32 timeout_ms) override;
  void ResizeSurface(u32 width, u32 height) override;
  bool BeginPresent() override;
  void EndPresent() override;
  void RenderOverlays(ImDrawData& data) override;

 private:
  HostAPI SelectAPI() const;

  XD3DSettings settings_;
  d3d12::D3D12Settings d3d12_settings_;
  vulkan::VulkanSettings vulkan_settings_;
  ISettingsRegistry* registry_ = nullptr;
  const GraphicsSettings* graphics_ = nullptr;
  RenderDevice* device_ = nullptr;
  std::unique_ptr<RenderDevice> own_device_;
};

Result<void> XD3DGraphicsDriver::Connect(ISettingsRegistry& registry,
                                         const GraphicsSettings* graphics) {
  registry_ = &registry;
  graphics_ = graphics;
  for (SettingOwner* owner :
       {static_cast<SettingOwner*>(&settings_), static_cast<SettingOwner*>(&d3d12_settings_),
        static_cast<SettingOwner*>(&vulkan_settings_)}) {
    if (auto registered = registry.Register(*owner); !registered) {
      Disconnect();
      return Err(ErrorCategory::kConfig,
                 std::format("gpu.xd3d settings: {}", registered.error().message));
    }
  }
  loaded_settings.store(&settings_, std::memory_order_release);
  return Ok();
}

void XD3DGraphicsDriver::Disconnect() {
  if (registry_ == nullptr) {
    return;
  }
  loaded_settings.store(nullptr, std::memory_order_release);
  registry_->Unregister(vulkan_settings_);
  registry_->Unregister(d3d12_settings_);
  registry_->Unregister(settings_);
  registry_ = nullptr;
  graphics_ = nullptr;
}

HostAPI XD3DGraphicsDriver::SelectAPI() const {
  const std::string api = settings_.host_api.Get();
  if (api == "d3d12") {
    return HostAPI::kD3D12;
  }
  if (api == "vulkan") {
    return HostAPI::kVulkan;
  }
  return REX_PLATFORM_WIN32 ? HostAPI::kD3D12 : HostAPI::kVulkan;
}

Result<void> XD3DGraphicsDriver::Init(IInterfaceFactory& factory) {
  const HostAPI api = SelectAPI();
  if (api == HostAPI::kD3D12 && !REX_PLATFORM_WIN32) {
    return Err(ErrorCategory::kConfig, "gpu.xd3d.host_api d3d12 requires Windows");
  }
  const std::vector<RenderDevice*> served = factory.FindAll<RenderDevice>();
  if (served.size() > 1) {
    return Err(ErrorCategory::kConfig,
               "more than one module provides an XD3D renderer, list only one");
  }
  if (served.empty()) {
    own_device_ = std::make_unique<RenderDevice>();
    device_ = own_device_.get();
  } else {
    device_ = served.front();
  }
  const bool d3d12 = api == HostAPI::kD3D12;
  RenderDevice::Impl& impl = device_->GetImpl();
  if (impl.host.IsCreated()) {
    device_ = nullptr;
    return Err(ErrorCategory::kRuntime,
               "the XD3D renderer did not shut down the last time it ran. Restart the program");
  }
  impl.graphics = graphics_;
  impl.settings = &settings_;
  REX_TRY_VOID(impl.host.Create(
      api, d3d12 ? d3d12_settings_.adapter.Get() : vulkan_settings_.device.Get(),
      d3d12 ? d3d12_settings_.debug.Get() : vulkan_settings_.validation.Get(), nullptr));
  Result<void> frames = impl.frames.Create(impl.host, settings_.command_thread.Get());
  if (!frames) {
    impl.frames.Destroy();
    impl.host.Destroy();
  }
  return frames;
}

void XD3DGraphicsDriver::Shutdown() {
  if (device_ == nullptr) {
    return;
  }
  RenderDevice::Impl& impl = device_->GetImpl();
  if (!impl.abandoned) {
    // A command thread that hangs in the driver makes the device lost here.
    impl.frames.WaitIdle();
  }
  if (impl.host.IsLost() || impl.abandoned) {
    // No wait ends on a lost device, and a stopped thread can hold the objects.
    if (!impl.abandoned) {
      device_->GetShaderManager().GetImpl().StopPipelineThreads();
      impl.frames.StopThread();
    } else {
      impl.frames.AbandonThread();
    }
#if REX_PLATFORM_WIN32
    // The Direct3D device stays in the process, and this module can be unloaded.
    RemoveDepthBiasFilter();
#endif
    Abandon(own_device_);
    device_ = nullptr;
    return;
  }
  if (impl.host.IsCreated()) {
    impl.frames.StopThread();
    device_->GetShaderManager().GetImpl().SavePipelines();
    device_->GetShaderManager().GetImpl().StopPipelineThreads();
    device_->GetPresentManager().GetImpl().Shutdown();

    // The managers hold host objects and outlive the device.
    device_->GetPresentManager().GetImpl().overlay.reset();
    device_->GetPresentManager().GetImpl().present.reset();
    device_->GetQueryManager().GetImpl().queries.reset();
    device_->GetDrawManager().GetImpl().fullscreen.reset();
    device_->GetDrawManager().GetImpl().constants.reset();
    device_->GetDrawManager().GetImpl().draws.reset();
    device_->GetShaderManager().GetImpl().pipelines.reset();
    device_->GetShaderManager().GetImpl().shaders.reset();
    device_->GetBufferManager().GetImpl().buffers = CreateBufferManagerData();
    device_->GetTextureManager().GetImpl().textures = CreateTextureManagerData();
    impl.frames.Destroy();
    impl.host.Destroy();
  }
  device_ = nullptr;
  own_device_.reset();
}

Result<void> XD3DGraphicsDriver::SetSurface(const NativeWindow& window) {
  if (device_ == nullptr) {
    return Ok();
  }
  return device_->GetPresentManager().GetImpl().SetSurface(window);
}

Result<void> XD3DGraphicsDriver::AttachTitle([[maybe_unused]] const TitleInfo& info,
                                             [[maybe_unused]] IPhysicalMemory& memory,
                                             [[maybe_unused]] IPhysicalWriteWatch& watch,
                                             [[maybe_unused]] IGuestInterrupts& interrupts) {
  if (device_ == nullptr || device_->GetImpl().stopped.load(std::memory_order_acquire)) {
    return Err(ErrorCategory::kRuntime,
               "the XD3D renderer cannot start, RenderDevice::OnAttachTitle did not complete. An "
               "override must call the base function");
  }
  return Ok();
}

void XD3DGraphicsDriver::DetachTitle() {
  if (device_ == nullptr) {
    return;
  }
  RenderDevice::Impl& impl = device_->GetImpl();
  if (impl.stopped.load(std::memory_order_acquire)) {
    return;
  }
  const TextureManager::Impl& textures = device_->GetTextureManager().GetImpl();
  impl.frames.DisableLists();
  // Without a time limit, the memory of the title ends after this function.
  textures.WaitForLoadReads();
  std::unique_lock lock(impl.mutex, std::defer_lock);
  const auto try_lock = [&lock, &textures] {
    if (lock.try_lock() && textures.HasLoadingThreads()) {
      lock.unlock();
    }
    return lock.owns_lock();
  };
  const auto deadline = std::chrono::steady_clock::now() + kDetachLockTimeout;
  while (!try_lock()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      REXGPU_ERROR(
          "The XD3D renderer did not stop, a thread of the title still uses it. Restart the "
          "program before you load another title");
      impl.abandoned = true;
      impl.stopped.store(true, std::memory_order_release);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  impl.SubmitList();
  impl.frames.WaitIdle();
  device_->GetShaderManager().GetImpl().SavePipelines();
  device_->GetShaderManager().GetImpl().StopPipelineThreads();
  impl.stopped.store(true, std::memory_order_release);
}

void XD3DGraphicsDriver::OnVBlank(IGuestInterrupts& interrupts) {
  if (device_ != nullptr) {
    PresentManager& present = device_->GetPresentManager();
    present.GetImpl().vblank_ticks.store(Clock::GetGuestTickCount(), std::memory_order_relaxed);
    present.RaiseVBlank(interrupts);
  }
}

FrameStatus XD3DGraphicsDriver::WaitForFrame(u32 timeout_ms) {
  return device_ != nullptr ? device_->GetPresentManager().GetImpl().WaitForFrame(timeout_ms)
                            : FrameStatus{};
}

void XD3DGraphicsDriver::ResizeSurface(u32 width, u32 height) {
  if (device_ != nullptr) {
    device_->GetPresentManager().GetImpl().ResizeSurface(width, height);
  }
}

bool XD3DGraphicsDriver::BeginPresent() {
  return device_ != nullptr && device_->GetPresentManager().GetImpl().BeginPresent();
}

void XD3DGraphicsDriver::EndPresent() {
  if (device_ != nullptr) {
    device_->GetPresentManager().GetImpl().EndPresent();
  }
}

void XD3DGraphicsDriver::RenderOverlays(ImDrawData& data) {
  if (device_ != nullptr) {
    device_->GetPresentManager().GetImpl().RenderOverlays(data);
  }
}

class XD3DProvider final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kGraphicsXD3D)
  REX_SERVES_FROM(*driver_, ::rex::gpu::IGraphicsDriver)
  REX_REQUIRES(IGraphicsSystem, ISettingsRegistry)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    rex::memory::SetTagName(rex::gpu::kGPUMemoryTag, "GPU");
    factory_ = &factory;
    auto driver = std::make_unique<XD3DGraphicsDriver>();
    REX_TRY_VOID(driver->Connect(*factory.Get<ISettingsRegistry>(),
                                 &factory.Get<IGraphicsSystem>()->GetSettings()));
    driver_ = std::move(driver);
    return Ok();
  }

  void Disconnect() override {
    if (driver_) {
      driver_->Disconnect();
      driver_.reset();
    }
    factory_ = nullptr;
  }

  [[nodiscard]] Result<void> Init() override { return driver_->Init(*factory_); }

  void Shutdown() override { driver_->Shutdown(); }

 private:
  IInterfaceFactory* factory_ = nullptr;
  std::unique_ptr<XD3DGraphicsDriver> driver_;
};

}  // namespace rex::gpu::xd3d

REX_DECLARE_MODULE(rex::gpu::xd3d::XD3DProvider)
