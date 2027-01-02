#include "hid/input_module.h"

#include <algorithm>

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
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  modules_ = factory.Get<IModuleManager>();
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
  ::rex::detail::ResetAppInterfaces();
  settings_ = nullptr;
  logger_ = nullptr;
  modules_ = nullptr;
  drivers_.clear();
}

Result<void> InputModule::PreInit(IModuleManager& modules) {
  auto loaded = LoadAllModules<IInputDriver>(modules, system_->GetSettings().drivers);
  for (const Error& error : loaded.errors) {
    REXHID_WARN("input drivers: {}", error.message);
  }
  drivers_ = std::move(loaded.interfaces);
  if (drivers_.empty() && !loaded.errors.empty()) {
    return Err(ErrorCategory::kConfig, "no input driver of hid.drivers started");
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

std::span<const InterfaceType> InputModule::GetServedInterfaces() const {
  return ::rex::detail::kInterfaceTypes<IInputSystem, IModuleEvents>;
}

IInterface* InputModule::QueryInterface(std::string_view name, u32 version) {
  if (IInterface* found = FindModuleInterface<IModuleEvents>(*this, name, version)) {
    return found;
  }
  return FindModuleInterface<IInputSystem>(GetOrCreateSystem(), name, version);
}

Result<void> InputModule::OnModuleLoad(const ModuleName& name) {
  IInputDriver* arrived = modules_->GetInterface<IInputDriver>(name);
  if (!arrived || std::ranges::find(drivers_, arrived) != drivers_.end()) {
    return Ok();
  }
  drivers_.push_back(arrived);
  return system_->Start(drivers_);
}

void InputModule::OnModuleUnload(const ModuleName& name) {
  IInputDriver* leaving = modules_->GetInterface<IInputDriver>(name);
  if (leaving && std::erase(drivers_, leaving) != 0) {
    if (auto started = system_->Start(drivers_); !started) {
      REXHID_WARN("input drivers: {}", started.error().message);
    }
  }
}

}  // namespace rex::hid
