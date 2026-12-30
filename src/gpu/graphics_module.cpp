#include "gpu/graphics_module.h"

#include <string>
#include <string_view>
#include <utility>

#include <rex/logging/logger.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

namespace rex::gpu {

namespace {

/** Returns the name of the module of the module list that serves the driver. */
std::string FindDriverName(IModuleManager& modules, const IGraphicsDriver* driver) {
  for (const DeclaredModule& module : modules.GetDeclaredModules()) {
    if (modules.GetInterface<IGraphicsDriver>(module.name) == driver) {
      return std::string(module.name.GetText());
    }
  }
  return {};
}

}  // namespace

GraphicsSystem& GraphicsModule::GetOrCreateSystem() {
  if (!system_ || retired_) {
    system_ = std::make_unique<GraphicsSystem>();
    retired_ = false;
  }
  return *system_;
}

Result<void> GraphicsModule::Connect(IInterfaceFactory& factory) {
  GetOrCreateSystem();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  modules_ = factory.Get<IModuleManager>();
  factory_ = &factory;
  system_->SetFrameEventSource(&factory);
  REX_TRY_VOID(logger_->AddCategories(log::kGraphicsLog));
  if (auto registered = settings_->Register(system_->GetSettings()); !registered) {
    logger_->RemoveCategories(log::kGraphicsLog);
    return registered;
  }
  return Ok();
}

void GraphicsModule::Disconnect() {
  settings_->Unregister(system_->GetSettings());
  logger_->RemoveCategories(log::kGraphicsLog);
  retired_ = true;
  ::rex::detail::ResetAppInterfaces();
  settings_ = nullptr;
  logger_ = nullptr;
  modules_ = nullptr;
  system_->SetLoadedDriver(nullptr, {});
  system_->SetFrameEventSource(nullptr);
  driver_ = nullptr;
  factory_ = nullptr;
}

Result<void> GraphicsModule::PreInit(IModuleManager& modules) {
  auto loaded = LoadFirstModule<IGraphicsDriver>(modules, system_->GetSettings().driver);
  if (!loaded) {
    return std::unexpected(std::move(loaded.error()));
  }
  driver_ = *loaded;
  if (driver_ == nullptr) {
    return Ok();
  }
  system_->SetLoadedDriver(driver_, FindDriverName(modules, driver_));
  return Ok();
}

Result<void> GraphicsModule::Init() {
  if (driver_ == nullptr) {
    return Ok();
  }
  rex::ui::IUISystem* ui = factory_->Get<rex::ui::IUISystem>();
  if (!ui) {
    return Err(ErrorCategory::kModule, "the graphics module finds no UI system");
  }
  if (auto window = ui->GetNativeWindow()) {
    system_->OnNativeWindowChanged(*window);
  }
  REX_TRY_VOID(system_->AttachDriver(*driver_));
  system_->SetOverlayHook([ui](IOverlayRenderer& renderer) { ui->DrawOverlays(renderer); },
                          [ui] { ui->ResetOverlayTextures(); });
  return Ok();
}

void GraphicsModule::Shutdown() {
  if (system_) {
    system_->DetachDriver();
    system_->SetLoadedDriver(nullptr, {});
  }
  driver_ = nullptr;
}

std::span<const InterfaceType> GraphicsModule::GetServedInterfaces() const {
  return ::rex::detail::kInterfaceTypes<IGraphicsSystem, IGraphicsSystemImpl, IModuleEvents>;
}

IInterface* GraphicsModule::QueryInterface(std::string_view name, u32 version) {
  if (IInterface* found = FindModuleInterface<IModuleEvents>(*this, name, version)) {
    return found;
  }
  return FindModuleInterface<IGraphicsSystem, IGraphicsSystemImpl>(GetOrCreateSystem(), name,
                                                                   version);
}

Result<void> GraphicsModule::CheckModuleUnload(const ModuleName& name) {
  if (driver_ && modules_->GetInterface<IGraphicsDriver>(name) == driver_) {
    return Err(ErrorCategory::kRuntime, "it is the graphics driver, change gpu.driver and reload");
  }
  return Ok();
}

}  // namespace rex::gpu

REX_DECLARE_MODULE(rex::gpu::GraphicsModule)
