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
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  modules_ = factory.Get<IModuleManager>();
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
  modules_ = nullptr;
  driver_ = nullptr;
}

Result<void> AudioModule::PreInit(IModuleManager& modules) {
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

std::span<const InterfaceType> AudioModule::GetServedInterfaces() const {
  return ::rex::detail::kInterfaceTypes<IAudioSystem, IModuleEvents>;
}

IInterface* AudioModule::QueryInterface(std::string_view name, u32 version) {
  if (IInterface* found = FindModuleInterface<IModuleEvents>(*this, name, version)) {
    return found;
  }
  return FindModuleInterface<IAudioSystem>(GetOrCreateSystem(), name, version);
}

Result<void> AudioModule::OnModuleLoad(const ModuleName& name) {
  IAudioDriver* arrived = modules_->GetInterface<IAudioDriver>(name);
  if (!arrived || driver_) {
    return Ok();
  }
  return ChangeDriver(arrived);
}

void AudioModule::OnModuleUnload(const ModuleName& name) {
  if (driver_ && modules_->GetInterface<IAudioDriver>(name) == driver_) {
    if (auto changed = ChangeDriver(nullptr); !changed) {
      REXAPU_WARN("the audio mix did not restart, {}", changed.error().message);
    }
  }
}

Result<void> AudioModule::ChangeDriver(IAudioDriver* driver) {
  system_->Stop();
  driver_ = driver;
  return system_->Start(driver_);
}

}  // namespace rex::apu
