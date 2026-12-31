/**
 * @file        tests/modules/graphics_module.cpp
 * @brief       Module that replaces rexgpu with a graphics system that links only rexbase
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <string>

#include <rex/gpu/graphics_system.h>
#include <rex/gpu/graphics_system_impl.h>
#include <rex/module.h>
#include <rex/settings_registry.h>

namespace {

constexpr rex::ModuleName kGraphicsTestModule{"rexmod-test-graphics"};

class GraphicsModule final : public rex::Module,
                             public rex::gpu::IGraphicsSystem,
                             public rex::gpu::IGraphicsSystemImpl {
 public:
  REX_MODULE_NAME(kGraphicsTestModule)
  REX_SERVES(rex::gpu::IGraphicsSystem, rex::gpu::IGraphicsSystemImpl)
  REX_REQUIRES(rex::ISettingsRegistry)

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    registry_ = factory.Get<rex::ISettingsRegistry>();
    return registry_->Register(settings_);
  }
  void Disconnect() override {
    registry_->Unregister(settings_);
    registry_ = nullptr;
  }

  rex::gpu::GraphicsSettings& GetSettings() override { return settings_; }
  bool HasDriver() const override { return true; }
  std::string GetDriverName() const override { return "test"; }
  bool IsDeviceLost() const override { return false; }
  void CountTitleFrame() override {}
  void EndTitleFrame() override {}
  rex::gpu::FrameStats GetFrameStats() const override { return {}; }
  bool RequiresVulkanSurface() const override { return false; }

  rex::Result<void> AttachTitle(const rex::TitleInfo&, rex::IPhysicalMemory&,
                                rex::IPhysicalWriteWatch&, rex::IGuestInterrupts&) override {
    return rex::Ok();
  }
  void DetachTitle() override {}
  void InitializeRingBuffer(rex::u32, rex::u32) override {}
  void EnableReadPointerWriteBack(rex::u32, rex::u32) override {}
  rex::u32 ReadRegister(rex::u32) override { return 0; }
  void WriteRegister(rex::u32, rex::u32) override {}
  void OnSurfaceResized(rex::u32, rex::u32) override {}
  void OnNativeWindowChanged(const rex::NativeWindow&) override {}
  void SetTaskRunner(rex::MoveOnlyFunction<bool(std::chrono::milliseconds)>) override {}
  rex::kernel::xd3d::DeviceBase* GetXD3DDevice() override { return nullptr; }
  void SetRefreshRate(rex::u32) override {}

 private:
  rex::gpu::GraphicsSettings settings_;
  rex::ISettingsRegistry* registry_ = nullptr;
};

}  // namespace

REX_DECLARE_MODULE(GraphicsModule)
