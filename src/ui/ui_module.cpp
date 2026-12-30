#include "ui/ui_module.h"

#include <rex/apu/audio_system.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/version.h>
#include <rex/ui_thread.h>

namespace rex::ui {

UISystem& UIModule::GetOrCreateSystem() {
  if (!system_ || retired_) {
    system_ = std::make_unique<UISystem>();
    retired_ = false;
  }
  return *system_;
}

Result<void> UIModule::Connect(IInterfaceFactory& factory) {
  GetOrCreateSystem();
  info_ = factory.Get<IAppInfo>();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  modules_ = factory.Get<IModuleManager>();
  factory_ = &factory;
  REX_TRY_VOID(logger_->AddCategories(log::kUILog));
  if (auto registered = settings_->Register(system_->GetSettings()); !registered) {
    logger_->RemoveCategories(log::kUILog);
    return registered;
  }
  return Ok();
}

void UIModule::Disconnect() {
  settings_->Unregister(system_->GetSettings());
  logger_->RemoveCategories(log::kUILog);
  retired_ = true;
  ::rex::detail::ResetAppInterfaces();
  info_ = nullptr;
  settings_ = nullptr;
  logger_ = nullptr;
  modules_ = nullptr;
  driver_ = nullptr;
  factory_ = nullptr;
}

Result<void> UIModule::PreInit(IModuleManager& modules) {
  auto loaded = LoadFirstModule<IUIDriver>(modules, system_->GetSettings().driver);
  if (!loaded) {
    return std::unexpected(std::move(loaded.error()));
  }
  driver_ = *loaded;
  system_->SetHeadless(!driver_ || !driver_->HasDisplay());
  return Ok();
}

Result<void> UIModule::Init() {
  rex::hid::IInputSystem* input = factory_->Get<rex::hid::IInputSystem>();
  rex::apu::IAudioSystem* audio = factory_->Get<rex::apu::IAudioSystem>();
  rex::gpu::IGraphicsSystem* graphics = factory_->Get<rex::gpu::IGraphicsSystem>();
  if (!audio || !graphics) {
    return Err(ErrorCategory::kModule, "the UI module finds no audio or graphics system");
  }
  const auto fail = [this](Error error) -> Result<void> {
    system_->Stop();
    system_->SetHeadless(!driver_ || !driver_->HasDisplay());
    return std::unexpected(std::move(error));
  };
  if (system_->GetSettings().window_title.Get().empty() && driver_ && driver_->HasDisplay()) {
    if (auto set = system_->GetSettings().window_title.SetText(
            SettingLayer::kTitle,
            std::string(info_->GetAppName()) + " " + std::string(REXGLUE_BUILD_LABEL));
        !set) {
      REXUI_WARN("window title: {}", set.error().message);
    }
  }
  if (auto started = system_->Start(driver_, input, *audio, *graphics, *settings_, *logger_);
      !started) {
    return fail(started.error());
  }
  if (driver_ && system_->IsHeadless()) {
    return fail(Error(ErrorCategory::kConfig,
                      "ui.driver selects a driver, but it has no display or the window did not "
                      "open"));
  }
  return Ok();
}

void UIModule::Shutdown() {
  if (system_) {
    system_->Stop();
    system_->SetHeadless(true);
  }
  driver_ = nullptr;
}

std::span<const InterfaceType> UIModule::GetServedInterfaces() const {
  return ::rex::detail::kInterfaceTypes<IUISystem, IUISystemImpl, ::rex::IUIThread, IModuleEvents>;
}

IInterface* UIModule::QueryInterface(std::string_view name, u32 version) {
  if (IInterface* found = FindModuleInterface<IModuleEvents>(*this, name, version)) {
    return found;
  }
  return FindModuleInterface<IUISystem, IUISystemImpl, ::rex::IUIThread>(GetOrCreateSystem(), name,
                                                                         version);
}

Result<void> UIModule::CheckModuleUnload(const ModuleName& name) {
  if (driver_ && modules_->GetInterface<IUIDriver>(name) == driver_) {
    return Err(ErrorCategory::kRuntime, "it is the UI driver, change ui.driver and reload");
  }
  return Ok();
}

}  // namespace rex::ui
