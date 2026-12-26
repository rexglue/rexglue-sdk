/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <format>
#include <rex/settings_registry.h>

#include "gpu/xenos/vulkan/command_processor.h"
#include "gpu/xenos/vulkan/vulkan_xenos_graphics_driver.h"
#include "gpu/xenos/host/vulkan/vulkan_provider.h"

namespace rex::gpu::vulkan {

VulkanXenosGraphicsDriver::VulkanXenosGraphicsDriver() {}

VulkanXenosGraphicsDriver::~VulkanXenosGraphicsDriver() {
  Shutdown();
  VulkanXenosGraphicsDriver::Disconnect();
}

Result<void> VulkanXenosGraphicsDriver::Connect(ISettingsRegistry& registry,
                                                GraphicsSettings* graphics) {
  REX_TRY_VOID(XenosGraphicsDriverBase::Connect(registry, graphics));
  if (auto registered = registry.Register(vulkan_settings_); !registered) {
    XenosGraphicsDriverBase::Disconnect();
    return Err(ErrorCategory::kConfig,
               std::format("gpu.vulkan settings: {}", registered.error().message));
  }
  vulkan_registry_ = &registry;
  return Ok();
}

void VulkanXenosGraphicsDriver::Disconnect() {
  if (vulkan_registry_ != nullptr) {
    vulkan_registry_->Unregister(vulkan_settings_);
    vulkan_registry_ = nullptr;
  }
  XenosGraphicsDriverBase::Disconnect();
}

Result<void> VulkanXenosGraphicsDriver::CreateProvider(bool with_presentation) {
  auto provider = rex::gpu::vulkan::VulkanProvider::Create(
      true, with_presentation, vulkan_settings_.device.Get(), vulkan_settings_);
  if (!provider) {
    return std::unexpected(std::move(provider.error()));
  }
  provider_ = std::move(*provider);
  return Ok();
}

std::unique_ptr<CommandProcessor> VulkanXenosGraphicsDriver::CreateCommandProcessor() {
  return std::make_unique<VulkanCommandProcessor>(this, title_info_, *physical_memory_,
                                                  *write_watch_, *guest_interrupts_);
}

}  // namespace rex::gpu::vulkan
