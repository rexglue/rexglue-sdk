#include <rex/init.h>

#include <algorithm>
#include <format>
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
#include <rex/driver_context.h>
#include <rex/ui_thread.h>

#include "base/app_state.h"
#include "base/driver_context.h"
#include "base/core_settings.h"
#include "base/module_group.h"
#include "base/module_loader.h"
#include "base/process_control.h"

namespace rex {

namespace {

struct InitState {
  std::unique_ptr<ModuleGroup> group;
  std::unique_ptr<AppDriverContext> context;
  ScopeGuard alloc_stack_depth_watch;
  std::vector<std::string> core_modules;
  std::vector<IModule*> core_code_modules;
  size_t core_mark = 0;
  bool live = false;
  bool timer_resolution = false;
  bool stopped = false;
  bool unloaded = false;
};

InitState g_state;

class GroupLoader final : public IModuleLoader {
 public:
  Result<void> Add(IModule& module) override {
    if (!g_state.live || g_state.stopped || !g_state.group) {
      return Err(ErrorCategory::kRuntime, "the module group is not running");
    }
    if (g_state.unloaded) {
      return Err(ErrorCategory::kRuntime, "the modules above core are unloaded");
    }
    return g_state.group->Add(module);
  }
};

GroupLoader g_loader;

void StopModules() {
  detail::SetAPIFactory(nullptr);
  if (g_state.group) {
    g_state.group->Disconnect();
    g_state.group.reset();
  }
  g_state.context.reset();
}

Result<void> Unwind(Error error) {
  StopModules();
  platform::detail::ShutdownTimerQueue();
  return std::unexpected(std::move(error));
}

void UnloadAboveCore() {
  g_state.group->StopAfter(g_state.core_mark, [] {
    detail::SetAPIFactory(nullptr);
    platform::detail::ShutdownTimerQueue();
  });
  g_state.unloaded = true;
}

Result<void> UnloadRun(Error error) {
  UnloadAboveCore();
  return std::unexpected(std::move(error));
}

std::string ListText(const std::vector<std::string>& names, const std::vector<IModule*>& modules) {
  std::string text;
  for (const IModule* module : modules) {
    text += std::format("{}{}", text.empty() ? "" : ", ", module->GetName());
  }
  for (const std::string& name : names) {
    text += std::format("{}{}", text.empty() ? "" : ", ", name);
  }
  return text.empty() ? std::string("none") : text;
}

Result<void> CheckCore(const Config& config) {
  if (config.core_modules == g_state.core_modules &&
      config.core_code_modules == g_state.core_code_modules) {
    return Ok();
  }
  return Err(ErrorCategory::kRuntime,
             std::format("rex::Init lists the core modules [{}] and the loaded core is [{}]",
                         ListText(config.core_modules, config.core_code_modules),
                         ListText(g_state.core_modules, g_state.core_code_modules)));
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
  g_state.context = std::make_unique<AppDriverContext>(REX_SETTINGS(), REX_LOGGER());
  ModuleGroup& group = *g_state.group;
  group.Serve(static_cast<IDriverContext&>(*g_state.context), IDriverContext::kInterface);
  group.Serve(g_loader, IModuleLoader::kInterface);
  group.Observe([context = g_state.context.get()](IModule& module, bool inited) {
    auto* ui = static_cast<IUIThread*>(
        module.QueryInterface(IUIThread::kInterface.name, IUIThread::kInterface.version));
    if (ui) {
      context->SetUI(inited ? ui : nullptr);
    }
  });

  g_state.core_modules = config.core_modules;
  g_state.core_code_modules = config.core_code_modules;
  std::vector<IModule*> unnamed;
  for (IModule* module : config.core_code_modules) {
    if (std::ranges::find(config.core_modules, std::string(module->GetName())) ==
        config.core_modules.end()) {
      unnamed.push_back(module);
    }
  }
  if (auto added = group.Add(unnamed); !added) {
    return Unwind(added.error());
  }
  for (const std::string& name : config.core_modules) {
    const auto replacement = std::ranges::find_if(
        config.core_code_modules, [&](const IModule* module) { return module->GetName() == name; });
    const Result<void> started =
        replacement != config.core_code_modules.end() ? group.Add(**replacement) : group.Load(name);
    if (!started) {
      return Unwind(started.error());
    }
  }
  if (auto connected = group.Connect(); !connected) {
    return Unwind(connected.error());
  }
  g_state.core_mark = group.Mark();
  group.StopAfter(g_state.core_mark);

  detail::BeginTimerResolution();
  g_state.timer_resolution = true;
  return Ok();
}

/** Starts the modules above core. A failure after the first run unloads them again. */
Result<void> StartRun(const Config& config, bool first_run) {
  ModuleGroup& group = *g_state.group;
  group.CloseAfter(g_state.core_mark);
  g_state.unloaded = false;
  const auto fail = [&](Error error) {
    return first_run ? Unwind(std::move(error)) : UnloadRun(std::move(error));
  };
  if (auto added = group.Add(config.code_modules); !added) {
    return fail(added.error());
  }
  for (const std::string& name : config.modules) {
    if (auto loaded = group.Load(name); !loaded) {
      return fail(loaded.error());
    }
  }
  if (auto connected = group.Connect(); !connected) {
    return fail(connected.error());
  }

  std::vector<std::string> plugins;
  if (config.select_plugins) {
    auto selected = config.select_plugins(group, group.GetPrivateFactory());
    if (!selected) {
      return fail(selected.error());
    }
    plugins = std::move(*selected);
  }
  std::string load_errors;
  for (const std::string& plugin : plugins) {
    if (auto loaded = group.Load(plugin); !loaded) {
      REXLOG_WARN("driver module '{}': {}", plugin, loaded.error().message);
      load_errors += std::format("; driver module '{}': {}", plugin, loaded.error().message);
    }
  }

  detail::SetAPIFactory(&group);
  if (GetPerfSettings().profiler.Get()) {
    platform::Profiler::Startup();
  }
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  platform::detail::ResetRunLimit();
  if (const auto csv = GetPerfSettings().counters_csv.Get(); !csv.empty()) {
    platform::SetCSVLogPath(csv);
  }
#else
  if (!GetPerfSettings().counters_csv.Get().empty() ||
      GetPerfSettings().exit_after_seconds.Get() > 0 ||
      GetPerfSettings().exit_after_frames.Get() > 0 || GetPerfSettings().wait_timing.Get() ||
      GetPerfSettings().gpu_timing.Get()) {
    REXLOG_WARN(
        "perf: perf.counters_csv, perf.exit_after_seconds, perf.exit_after_frames, "
        "perf.wait_timing and perf.gpu_timing need a build with perf counters; Release writes no "
        "CSV, does not stop the run, times no waits and measures no GPU time");
  }
#endif
  if (auto started = group.Init(); !started) {
    Error error = started.error();
    error.message += load_errors;
    return fail(std::move(error));
  }
  return Ok();
}

}  // namespace

Result<void> Init(const Config& config) {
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

void UnloadToCore() {
  if (!g_state.live || !g_state.group || g_state.stopped || g_state.unloaded) {
    return;
  }
  UnloadAboveCore();
  GetProcessSettingsControl().Thaw(SettingMode::kInitOnly);
}

void Stop() {
  if (!g_state.live || !g_state.group || g_state.stopped) {
    return;
  }
  g_state.group->Disconnect();
  detail::SetAPIFactory(nullptr);
  platform::detail::ShutdownTimerQueue();
  g_state.stopped = true;
}

void Shutdown() {
  if (!g_state.live) {
    return;
  }
  Stop();
  platform::Profiler::Shutdown();
  if (g_state.timer_resolution) {
    detail::EndTimerResolution();
    g_state.timer_resolution = false;
  }
  platform::detail::ShutdownTimerQueue();
  StopModules();
  g_state.alloc_stack_depth_watch.Reset();
  platform::UninstallCrashReporter();
  for (const std::string& notice : GetProcessSettingsControl().TakeNotices()) {
    REXLOG_WARN("{}", notice);
  }
  REX_LOGGER().Flush();
  GetProcessSettingsControl().EndSession();
  GetProcessLoggerControl().EndSession();
  g_state.core_modules.clear();
  g_state.core_code_modules.clear();
  g_state.core_mark = 0;
  g_state.live = false;
  g_state.stopped = false;
  g_state.unloaded = false;
}

}  // namespace rex
