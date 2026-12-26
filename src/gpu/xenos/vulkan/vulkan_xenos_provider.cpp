/**
 * @file        gpu/xenos/vulkan/vulkan_xenos_provider.cpp
 * @brief       Module providing the Vulkan Xenos driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <memory>

#include <rex/driver.h>
#include <rex/driver_registration.h>
#include <rex/driver_module.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>

#include "gpu/xenos/xenos_counters.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"
#include "gpu/xenos/vulkan/vulkan_xenos_graphics_driver.h"

namespace rex::gpu::vulkan {

namespace {

std::unique_ptr<IDriver> CreateDriver() {
  return std::make_unique<VulkanXenosGraphicsDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kGraphics, "xenos-vulkan", &CreateDriver, true}};

}  // namespace

class VulkanXenosProvider final : public Module, public IDriverModule {
 public:
  REX_MODULE_NAME(rex::modules::kGraphicsXenosVulkan)
  REX_SERVES(::rex::IDriverModule)
  REX_NEEDS(IGraphicsSystem)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    rex::memory::SetTagName(rex::gpu::kGPU, "GPU");
    rex::gpu::RegisterXenosCounters();
    if (auto* graphics = factory.Get<IGraphicsSystem>()) {
      XenosGraphicsDriverBase::SetGraphicsSettings(&graphics->GetSettings());
    }
    return {};
  }
  void Disconnect() override { XenosGraphicsDriverBase::SetGraphicsSettings(nullptr); }
  std::span<const DriverRegistration> GetDrivers() const override { return kDrivers; }
};

}  // namespace rex::gpu::vulkan

REX_DECLARE_MODULE(rex::gpu::vulkan::VulkanXenosProvider)
