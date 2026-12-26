/**
 * @file        apu/audio_module.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>

#include <rex/app_info.h>
#include <rex/apu/audio_driver.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/settings_registry.h>

#include "apu/audio_system.h"

namespace rex::apu {

/** Serves the audio system and loads the driver module that apu.driver selects. */
class AudioModule final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kAudio)
  REX_SERVES_FROM(GetOrCreateSystem(), ::rex::apu::IAudioSystem)
  REX_NEEDS(IAppInfo, ISettingsRegistry, ILogger)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> PreInit(IModuleManager& modules) override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;

 private:
  AudioSystem& GetOrCreateSystem();

  const rex::AppSysRequirements* needs_ = nullptr;
  std::unique_ptr<AudioSystem> system_;
  bool retired_ = false;
  ISettingsRegistry* settings_ = nullptr;
  ILogger* logger_ = nullptr;
  IAudioDriver* driver_ = nullptr;
};

}  // namespace rex::apu
