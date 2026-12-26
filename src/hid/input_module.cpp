#include "hid/input_module.h"

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

namespace rex::hid {

InputSystem& InputModule::GetOrCreateSystem() {
  if (!system_ || retired_) {
    system_ = std::make_unique<InputSystem>();
    retired_ = false;
  }
  return *system_;
}

Result<void> InputModule::Connect(IInterfaceFactory& factory) {
  GetOrCreateSystem();
  needs_ = &factory.Get<IAppInfo>()->GetRequirements();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  REX_TRY_VOID(logger_->AddCategories(log::kInputLog));
  if (auto registered = settings_->Register(system_->GetSettings()); !registered) {
    logger_->RemoveCategories(log::kInputLog);
    return registered;
  }
  if (auto registered = system_->RegisterBindings(*settings_); !registered) {
    settings_->Unregister(system_->GetSettings());
    logger_->RemoveCategories(log::kInputLog);
    return registered;
  }
  return Ok();
}

void InputModule::Disconnect() {
  system_->UnregisterBindings();
  settings_->Unregister(system_->GetSettings());
  logger_->RemoveCategories(log::kInputLog);
  retired_ = true;
  ::rex::detail::ForgetAppInterfaces();
  settings_ = nullptr;
  logger_ = nullptr;
  needs_ = nullptr;
  drivers_.clear();
}

Result<void> InputModule::PreInit(IModuleManager& modules) {
  auto loaded = LoadAll<IInputDriver>(modules, system_->GetSettings().drivers.Get());
  for (const Error& error : loaded.errors) {
    REXHID_WARN("input drivers: {}", error.message);
  }
  drivers_ = std::move(loaded.interfaces);
  if (drivers_.empty() && needs_->input) {
    return Err(ErrorCategory::kConfig, "no input driver started, and the app needs input");
  }
  return Ok();
}

Result<void> InputModule::Init() {
  if (auto result = system_->Start(drivers_); !result) {
    system_->Stop();
    return result;
  }
  return Ok();
}

void InputModule::Shutdown() {
  if (system_) {
    system_->Stop();
  }
  drivers_.clear();
}

}  // namespace rex::hid
