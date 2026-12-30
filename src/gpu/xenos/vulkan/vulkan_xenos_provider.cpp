/**
 * @file        gpu/xenos/vulkan/vulkan_xenos_provider.cpp
 * @brief       The module of the Vulkan Xenos driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <memory>

#include <rex/app_info.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include "gpu/xenos/xenos_counters.h"
#include "gpu/xenos/vulkan/vulkan_xenos_graphics_driver.h"

namespace rex::gpu::vulkan {

class VulkanXenosProvider final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kGraphicsXenosVulkan)
  REX_SERVES_FROM(*driver_, ::rex::gpu::IGraphicsDriver)
  REX_REQUIRES(IGraphicsSystem, ISettingsRegistry)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    rex::memory::SetTagName(rex::gpu::kGPUMemoryTag, "GPU");
    rex::gpu::RegisterXenosCounters();
    factory_ = &factory;
    auto driver = std::make_unique<VulkanXenosGraphicsDriver>();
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

  [[nodiscard]] Result<void> Init() override {
    const rex::ui::IUISystem* ui = factory_->Get<rex::ui::IUISystem>();
    return driver_->Init(ui != nullptr && !ui->IsHeadless());
  }

  void Shutdown() override { driver_->Shutdown(); }

 private:
  IInterfaceFactory* factory_ = nullptr;
  std::unique_ptr<VulkanXenosGraphicsDriver> driver_;
};

}  // namespace rex::gpu::vulkan

REX_DECLARE_MODULE(rex::gpu::vulkan::VulkanXenosProvider)
