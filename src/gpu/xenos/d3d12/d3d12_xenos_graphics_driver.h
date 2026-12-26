/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <memory>
#include <rex/settings_registry.h>

#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/d3d12/deferred_command_list.h"
#include "gpu/xenos/host/d3d12/d3d12_settings.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"

namespace rex::gpu::d3d12 {

class D3D12XenosGraphicsDriver : public XenosGraphicsDriverBase {
 public:
  D3D12XenosGraphicsDriver();
  ~D3D12XenosGraphicsDriver() override;

  [[nodiscard]] Result<void> Connect(ISettingsRegistry& registry,
                                     GraphicsSettings* graphics) override;
  void Disconnect() override;

  const D3D12Settings& GetD3D12Settings() const { return d3d12_settings_; }

 protected:
  [[nodiscard]] Result<void> CreateProvider(bool with_presentation) override;
  std::unique_ptr<CommandProcessor> CreateCommandProcessor() override;

  D3D12Settings d3d12_settings_;
  ISettingsRegistry* d3d12_registry_ = nullptr;
};

}  // namespace rex::gpu::d3d12
