#include "kernel/rexkernel_module.h"

#include <array>
#include <atomic>
#include <span>

#include <rex/filesystem/file_system_factory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform/perf.h>
#include <rex/settings_registry.h>

#include "kernel/categories.h"
#include "kernel/kernel_control.h"
#include "kernel/ppc_hooks.h"
#include "kernel/title_state.h"
#include "kernel/settings_access.h"
#include "kernel/xam/forward.h"
#include "kernel/xbdm/forward.h"

REXLOG_TABLE(kRuntimeLog, kernel, cpu)

namespace rex::kernel {

namespace {

KernelServices g_services;
std::atomic<bool> g_connected{false};

}  // namespace

const KernelServices* GetKernelServices() {
  return g_connected.load(std::memory_order_acquire) ? &g_services : nullptr;
}

std::span<const InterfaceType> KernelModule::GetServedInterfaces() const {
  return ::rex::detail::kInterfaceTypes<IKernelControl, ICoreUnload, IModuleEvents, IObjectTable,
                                        IThreadRegistry, IModuleRegistry, INotificationBroadcaster,
                                        IOverlappedDispatcher>;
}

void KernelModule::RegisterCounters() {
  struct Entry {
    const char* name;
    platform::CounterType type;
  };
  constexpr std::array<Entry, 7> kCounters = {{
      {"xma_frames_decoded", platform::CounterType::kAccumulator},
      {"functions_dispatched", platform::CounterType::kAccumulator},
      {"interrupt_dispatches", platform::CounterType::kAccumulator},
      {"active_threads", platform::CounterType::kGauge},
      {"apc_queue_depth", platform::CounterType::kAccumulator},
      {"critical_region_contentions", platform::CounterType::kGauge},
      {"critical_section_blocks", platform::CounterType::kAccumulator},
  }};
  for (const Entry& entry : kCounters) {
    if (auto counter = platform::RegisterCounter(entry.name, entry.type); !counter) {
      REXSYS_WARN("{}", counter.error().message);
    }
  }
}

Result<void> KernelModule::Connect(IInterfaceFactory& factory) {
  factory_ = &factory;
  modules_ = factory.Get<IModuleManager>();
  settings_ = factory.Get<ISettingsRegistry>();
  logger_ = factory.Get<ILogger>();
  REX_TRY_VOID(logger_->AddCategories(log::kRuntimeLog));
  if (auto registered = RegisterSettings(); !registered) {
    logger_->RemoveCategories(log::kRuntimeLog);
    return registered;
  }
  RegisterCounters();
  g_services = {};
  g_services.file_system = factory.Get<filesystem::IFileSystemFactory>();
  g_services.language = factory.Get<xam::IXAMLanguageDetector>();
  g_services.xam = factory.Get<xam::IXAMTitleLifecycle>();
  g_services.managers = factory.Get<xam::IXAMTitleServices>();
  g_services.kernel_settings = &kernel_settings_;
  g_connected.store(true, std::memory_order_release);
  return {};
}

void KernelModule::Disconnect() {
  g_connected.store(false, std::memory_order_release);
  g_services = {};
  settings_->Unregister(GetTitlePaths());
  settings_->Unregister(kernel_settings_);
  settings_->Unregister(GetRuntimeSettings());
  logger_->RemoveCategories(log::kRuntimeLog);
  factory_ = nullptr;
  modules_ = nullptr;
  settings_ = nullptr;
  logger_ = nullptr;
}

Result<void> KernelModule::Init() {
  if (!g_services.controls) {
    return Err(ErrorCategory::kModule, "the kernel was given no controls");
  }
  if (auto* exports = g_services.controls->Get<xam::IXAMExports>()) {
    REX_TRY_VOID(BindXAMForwards(exports->GetExports()));
    forwards_ = true;
  }
  if (auto* exports = g_services.controls->Get<::rex::xbdm::IXBDMExports>()) {
    if (auto bound = BindXBDMForwards(exports->GetExports()); !bound) {
      if (forwards_) {
        UnbindXAMForwards();
        forwards_ = false;
      }
      return bound;
    }
    xbdm_forwards_ = true;
  }
  RegisterPPCHooks();
  hooks_ = true;
  return {};
}

void KernelModule::Shutdown() {
  if (forwards_) {
    UnbindXAMForwards();
    forwards_ = false;
  }
  if (xbdm_forwards_) {
    UnbindXBDMForwards();
    xbdm_forwards_ = false;
  }
  if (hooks_) {
    UnregisterPPCHooks();
    hooks_ = false;
  }
}

IInterface* KernelModule::QueryInterface(std::string_view name, u32 version) {
  if (IInterface* found =
          FindModuleInterface<IKernelControl, ICoreUnload, IModuleEvents>(*this, name, version)) {
    return found;
  }
  return TitleState::FindServedInterface(name, version);
}

void KernelModule::SetControls(IInterfaceFactory& controls) {
  g_services.controls = &controls;
}

void KernelModule::OnModulesStop(bool reload) {
  if (TitleRuntime* runtime = TitleState::GetActive()) {
    runtime->Unload(reload ? TitleUnloadReason::kReload : TitleUnloadReason::kAppStop);
  }
}

bool KernelModule::IsTitleLoaded() const {
  return TitleState::GetActive() != nullptr;
}

void KernelModule::SetTitleEndHandler(std::function<void()> handler) {
  g_services.title_ended = std::move(handler);
}

bool KernelModule::IsTitleChanging() const {
  TitleRuntime* runtime = TitleState::GetActive();
  return runtime && StateOf(*runtime).IsChanging();
}

Result<void> KernelModule::CheckModuleUnload(const ModuleName& name) {
  TitleRuntime* runtime = TitleState::GetActive();
  if (runtime) {
    IRecompiledImage* image = modules_->GetInterface<IRecompiledImage>(name);
    if (image && image == StateOf(*runtime).GetImage()) {
      return Err(ErrorCategory::kRuntime, "it is the code of the loaded title");
    }
  }
  return Ok();
}

Result<void> KernelModule::OnModuleLoad(const ModuleName& name) {
  TitleRuntime* runtime = TitleState::GetActive();
  ITitleEvents* events = modules_->GetInterface<ITitleEvents>(name);
  return runtime && events ? StateOf(*runtime).AddTitleEvents(*events) : Ok();
}

void KernelModule::OnModuleUnload(const ModuleName& name) {
  TitleRuntime* runtime = TitleState::GetActive();
  ITitleEvents* events = modules_->GetInterface<ITitleEvents>(name);
  if (runtime && events) {
    StateOf(*runtime).RemoveTitleEvents(*events);
  }
}

Result<void> KernelModule::RegisterSettings() {
  if (auto added = settings_->Register(GetRuntimeSettings()); !added) {
    return added;
  }
  if (auto added = settings_->Register(kernel_settings_); !added) {
    settings_->Unregister(GetRuntimeSettings());
    return added;
  }
  if (auto added = settings_->Register(GetTitlePaths()); !added) {
    settings_->Unregister(kernel_settings_);
    settings_->Unregister(GetRuntimeSettings());
    return added;
  }
  return {};
}

}  // namespace rex::kernel
