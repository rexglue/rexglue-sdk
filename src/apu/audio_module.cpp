#include "apu/audio_module.h"

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

namespace rex::apu {

AudioSystem& AudioModule::GetOrCreateSystem() {
  if (!system_ || retired_) {
    system_ = std::make_unique<AudioSystem>();
    retired_ = false;
  }
  return *system_;
}

Result<void> AudioModule::Connect(IInterfaceFactory& factory) {
  GetOrCreateSystem();
  needs_ = &factory.Get<IAppInfo>()->GetRequirements();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  REX_TRY_VOID(logger_->AddCategories(log::kAudioLog));
  if (auto registered = settings_->Register(system_->GetSettings()); !registered) {
    logger_->RemoveCategories(log::kAudioLog);
    return registered;
  }
  return Ok();
}

void AudioModule::Disconnect() {
  settings_->Unregister(system_->GetSettings());
  logger_->RemoveCategories(log::kAudioLog);
  retired_ = true;
  ::rex::detail::ForgetAppInterfaces();
  settings_ = nullptr;
  logger_ = nullptr;
  needs_ = nullptr;
  driver_ = nullptr;
}

Result<void> AudioModule::PreInit(IModuleManager& modules) {
  if (!needs_->audio) {
    return Ok();
  }
  auto loaded = LoadFirst<IAudioDriver>(modules, system_->GetSettings().driver.Get());
  if (!loaded) {
    return std::unexpected(std::move(loaded.error()));
  }
  driver_ = *loaded;
  return Ok();
}

Result<void> AudioModule::Init() {
  if (auto started = system_->Start(driver_); !started) {
    system_->Stop();
    return started;
  }
  return Ok();
}

void AudioModule::Shutdown() {
  if (system_) {
    system_->Stop();
  }
  driver_ = nullptr;
}

}  // namespace rex::apu
