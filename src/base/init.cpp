#include <rex/init.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/memory/host.h>
#include <rex/platform/perf.h>
#include <rex/platform/process.h>
#include <rex/platform/timer.h>
#include <rex/settings_registry.h>
#include <rex/ui_thread.h>

#include "base/app_state.h"
#include "base/core_unload.h"
#include "base/core_settings.h"
#include "base/module_group.h"
#include "base/process_control.h"
#include "base/ui_thread.h"

namespace rex {

namespace {

struct InitState {
  std::unique_ptr<ModuleGroup> group;
  std::unique_ptr<HostUIThread> ui_thread;
  ScopeGuard alloc_stack_depth_watch;
  /** The modules with keep_on_reload of the first run. */
  std::vector<DeclaredModule> kept_modules;
  bool live = false;
  bool timer_resolution = false;
  bool stopped = false;
  bool unloaded = false;
  std::filesystem::path counters_csv;
  bool perf_warned = false;
};

InitState g_state;

void CallModulesStop(bool reload) {
  for (ICoreUnload* unload : g_state.group->GetPrivateFactory().FindAll<ICoreUnload>()) {
    unload->OnModulesStop(reload);
  }
}

void StopModules() {
  detail::SetAPIFactory(nullptr);
  if (g_state.group) {
    g_state.group->Disconnect();
    g_state.group.reset();
  }
  g_state.ui_thread.reset();
}

Result<void> Unwind(Error error) {
  StopModules();
  platform::detail::ShutdownTimerQueue();
  return std::unexpected(std::move(error));
}

void UnloadAboveCore() {
  g_state.group->UnloadNonCoreModules([] {
    detail::SetAPIFactory(nullptr);
    platform::detail::ShutdownTimerQueue();
  });
  g_state.unloaded = true;
}

Result<void> UnloadRun(Error error) {
  UnloadAboveCore();
  return std::unexpected(std::move(error));
}

/** Returns the modules with keep_on_reload, in list order. */
std::vector<DeclaredModule> ListKept(const std::vector<DeclaredModule>& modules) {
  std::vector<DeclaredModule> kept;
  std::ranges::copy_if(modules, std::back_inserter(kept), &DeclaredModule::keep_on_reload);
  return kept;
}

std::string ListText(const std::vector<DeclaredModule>& modules) {
  std::string text;
  for (const DeclaredModule& module : modules) {
    text += std::format("{}{}", text.empty() ? "" : ", ", module.name.GetText());
  }
  return text.empty() ? std::string("none") : text;
}

Result<void> CheckCore(const Config& config) {
  const std::vector<DeclaredModule> kept = ListKept(config.modules);
  if (std::ranges::equal(kept, g_state.kept_modules,
                         [](const DeclaredModule& left, const DeclaredModule& right) {
                           return left.name == right.name && left.compiled_in == right.compiled_in;
                         })) {
    return Ok();
  }
  return Err(ErrorCategory::kRuntime,
             std::format("rex::Init lists the core modules [{}] and the loaded core is [{}]",
                         ListText(kept), ListText(g_state.kept_modules)));
}

/** Checks that each module compiled into the program has the name the module list gives it. */
Result<void> CheckNames(const std::vector<DeclaredModule>& modules) {
  for (const DeclaredModule& module : modules) {
    if (module.compiled_in && module.compiled_in->GetName() != module.name) {
      return Err(ErrorCategory::kModule,
                 std::format("the module list has '{}', and the module compiled in has the name "
                             "'{}'",
                             module.name.GetText(), module.compiled_in->GetName().GetText()));
    }
  }
  return Ok();
}

/** Adds the module compiled into the program, or else loads the library. */
Result<void> AddRequired(ModuleGroup& group, const DeclaredModule& module) {
  return module.compiled_in ? group.Add(*module.compiled_in) : group.Load(module.name.GetText());
}

/** Starts the process: crash reporter, settings, logger, group and the core modules. */
Result<void> StartCore(const Config& config) {
  if (auto crash = platform::InstallCrashReporter({}); !crash) {
    return crash;
  }
  g_state.live = true;
  g_state.stopped = false;
  detail::RegisterCoreSettings();
  (void)REX_LOGGER();
  PerfSettings& perf = GetPerfSettings();
  g_state.alloc_stack_depth_watch =
      perf.alloc_stack_depth.Bind([](const i32& depth) { memory::SetAllocStackDepth(depth); });

  g_state.group = std::make_unique<ModuleGroup>();
  g_state.ui_thread = std::make_unique<HostUIThread>();
  ModuleGroup& group = *g_state.group;
  group.Serve(static_cast<IUIThread&>(*g_state.ui_thread), IUIThread::kInterface);
  group.Observe([host = g_state.ui_thread.get()](IModule& module, bool inited) {
    auto* ui = static_cast<IUIThread*>(
        module.QueryInterface(IUIThread::kInterface.name, IUIThread::kInterface.version));
    if (ui) {
      host->SetUI(inited ? ui : nullptr);
    }
  });

  g_state.kept_modules = ListKept(config.modules);
  group.SetDeclaredModules(config.modules);
  for (const DeclaredModule& module : config.modules) {
    if (module.is_required && module.keep_on_reload) {
      if (auto added = AddRequired(group, module); !added) {
        return Unwind(added.error());
      }
    }
  }
  if (auto connected = group.ConnectCore(); !connected) {
    return Unwind(connected.error());
  }

  detail::BeginTimerResolution();
  g_state.timer_resolution = true;
  return Ok();
}

/** Starts the modules above core. A failure after the first run unloads them again. */
Result<void> StartRun(const Config& config, bool first_run) {
  ModuleGroup& group = *g_state.group;
  group.RemoveUnloaded();
  group.SetDeclaredModules(config.modules);
  g_state.unloaded = false;
  const auto fail = [&](Error error) {
    return first_run ? Unwind(std::move(error)) : UnloadRun(std::move(error));
  };
  for (const DeclaredModule& module : config.modules) {
    if (module.is_required && !module.keep_on_reload) {
      if (auto added = AddRequired(group, module); !added) {
        return fail(added.error());
      }
    }
  }
  if (auto connected = group.Connect(); !connected) {
    return fail(connected.error());
  }
  for (const DeclaredModule& module : config.modules) {
    if (!module.is_required && module.compiled_in) {
      if (auto registered = group.Register(*module.compiled_in); !registered) {
        return fail(registered.error());
      }
    }
  }

  detail::SetAPIFactory(&group);
  if (config.on_connected) {
    if (auto done = config.on_connected(group, group.GetPrivateFactory()); !done) {
      return fail(done.error());
    }
  }

  if (GetPerfSettings().profiler.Get()) {
    platform::Profiler::Init();
  }
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  platform::detail::ResetRunLimit();
  if (const auto csv = GetPerfSettings().counters_csv.Get(); csv != g_state.counters_csv) {
    platform::OpenCSVLog(csv);
    g_state.counters_csv = csv;
  }
#else
  if (!g_state.perf_warned &&
      (!GetPerfSettings().counters_csv.Get().empty() ||
       GetPerfSettings().exit_after_seconds.Get() > 0 ||
       GetPerfSettings().exit_after_frames.Get() > 0 || GetPerfSettings().gpu_timing.Get())) {
    g_state.perf_warned = true;
    REXLOG_WARN(
        "perf: perf.counters_csv, perf.exit_after_seconds, perf.exit_after_frames and "
        "perf.gpu_timing need a build with perf counters. Release writes no CSV, does not stop "
        "the run and measures no GPU time");
  }
#endif

  if (auto started = group.Init(config.pre_init); !started) {
    return fail(started.error());
  }
  return Ok();
}

}  // namespace

Result<void> Init(const Config& config) {
  REX_TRY_VOID(CheckNames(config.modules));
  if (g_state.live && g_state.stopped) {
    Shutdown();
  }
  const bool first_run = !g_state.live;
  if (g_state.live) {
    if (!g_state.unloaded) {
      return Err(ErrorCategory::kRuntime, "rex::Init called twice");
    }
    REX_TRY_VOID(CheckCore(config));
  } else {
    REX_TRY_VOID(StartCore(config));
  }
  return StartRun(config, first_run);
}

void UnloadNonCoreModules() {
  if (!g_state.live || !g_state.group || g_state.stopped || g_state.unloaded) {
    return;
  }
  CallModulesStop(true);
  UnloadAboveCore();
  GetProcessSettingsControl().Thaw(SettingMode::kInitOnly);
}

void ShutdownModules() {
  if (!g_state.live || !g_state.group || g_state.stopped) {
    return;
  }
  CallModulesStop(false);
  g_state.group->Disconnect();
  detail::SetAPIFactory(nullptr);
  platform::detail::ShutdownTimerQueue();
  g_state.stopped = true;
}

void Shutdown() {
  if (!g_state.live) {
    return;
  }
  ShutdownModules();
  platform::Profiler::Shutdown();
  if (g_state.timer_resolution) {
    detail::EndTimerResolution();
    g_state.timer_resolution = false;
  }
  platform::detail::ShutdownTimerQueue();
  StopModules();
  g_state.alloc_stack_depth_watch.Reset();
  platform::CloseCSVLog();
  platform::UninstallCrashReporter();
  for (const std::string& notice : GetProcessSettingsControl().TakeNotices()) {
    REXLOG_WARN("{}", notice);
  }
  REX_LOGGER().Flush();
  GetProcessSettingsControl().EndSession();
  GetProcessLoggerControl().EndSession();
  g_state.kept_modules.clear();
  g_state.counters_csv.clear();
  g_state.perf_warned = false;
  g_state.live = false;
  g_state.stopped = false;
  g_state.unloaded = false;
}

}  // namespace rex
