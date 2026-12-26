#include "gpu/graphics_module.h"

#include <format>
#include <ranges>
#include <string>
#include <string_view>

#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/ui/ui_system.h>

namespace rex::gpu {

namespace {

/** The drivers gpu.driver "any" tries, in order. */
#if REX_PLATFORM_WIN32
constexpr std::string_view kAnyDrivers = "xenos-d3d12,xenos-vulkan";
#else
constexpr std::string_view kAnyDrivers = "xenos-vulkan";
#endif

/** Returns the entry of the list whose module serves the driver, as LoadFirst resolves it. */
std::string FindDriverName(IModuleManager& modules, std::string_view names,
                           const IGraphicsDriver* driver) {
  for (const auto part : std::views::split(names, ',')) {
    const std::string_view name = rex::string::Trim(std::string_view(part.begin(), part.end()));
    const std::string joined = std::format("{}-{}", rex::modules::kGraphics.GetText(), name);
    for (const std::string_view module : {std::string_view(joined), name}) {
      if (ModuleName::IsValid(module) &&
          modules.GetInterface<IGraphicsDriver>(ModuleName(module)) == driver) {
        return std::string(name);
      }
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
  needs_ = &factory.Get<IAppInfo>()->GetRequirements();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  factory_ = &factory;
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
  ::rex::detail::ForgetAppInterfaces();
  settings_ = nullptr;
  logger_ = nullptr;
  needs_ = nullptr;
  system_->SetLoadedDriver(nullptr, {});
  driver_ = nullptr;
  factory_ = nullptr;
}

Result<void> GraphicsModule::PreInit(IModuleManager& modules) {
  if (!needs_->graphics) {
    return Ok();
  }
  const std::string setting = system_->GetSettings().driver.Get();
  const std::string_view names = setting == "any" ? kAnyDrivers : std::string_view(setting);
  auto loaded = LoadFirst<IGraphicsDriver>(modules, names);
  if (!loaded) {
    return Err(loaded.error().category,
               std::format("gpu.driver '{}': {}", setting, loaded.error().message),
               loaded.error().code);
  }
  if (*loaded == nullptr) {
    return Err(
        ErrorCategory::kConfig,
        std::format("gpu.driver '{}' selects no graphics driver, and the app needs one", setting));
  }
  driver_ = *loaded;
  system_->SetLoadedDriver(driver_, FindDriverName(modules, names, driver_));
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

}  // namespace rex::gpu

REX_DECLARE_MODULE(rex::gpu::GraphicsModule)
