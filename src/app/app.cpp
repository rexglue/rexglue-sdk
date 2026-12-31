#include <rex/app/app.h>
#include <rex/exit_code.h>
#include <rex/gpu/graphics_system_impl.h>
#include <rex/path_settings.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <thread>

#include "kernel/kernel_control.h"
#include <rex/platform/file.h>
#include <rex/platform/perf.h>
#include <rex/platform/process.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/apu/audio_system.h>
#include <rex/app_info.h>
#include <rex/init.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/ui/ui_system.h>
#include <rex/string/text.h>
#include <rex/ui/ui_system_impl.h>
#include <rex/utility.h>

#include <rex/version.h>

#include "app/lifecycle.h"
#include "base/settings/settings_control.h"
#include "base/logger_control.h"
#include "app/command_line.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace rex::app {
namespace {

constexpr u32 kFrameWaitMs = 16;

#if REX_PLATFORM_WIN32
constexpr int kLockHeldCode = ERROR_ALREADY_EXISTS;
#else
constexpr int kLockHeldCode = EWOULDBLOCK;
#endif

std::string DescribeLimit(u64 value) {
  return value == std::numeric_limits<u64>::max() ? "unlimited" : std::to_string(value);
}

void LogOpenFileLimit() {
  const auto raised = platform::RaiseOpenFileLimit();
  if (!raised) {
    REXLOG_WARN("cannot raise the open file limit, {}", raised.error().message);
    return;
  }
  if (raised->hard == 0) {
    return;
  }
  if (raised->after > raised->before) {
    REXLOG_INFO("open file limit raised from {} to {}, hard limit {}",
                DescribeLimit(raised->before), DescribeLimit(raised->after),
                DescribeLimit(raised->hard));
  } else {
    REXLOG_INFO("open file limit is {}, hard limit {}", DescribeLimit(raised->after),
                DescribeLimit(raised->hard));
  }
}

/** Writes the lines at warn and above to stderr, for a tool run with the console log off. */
class StderrSink final : public log::ILogSink {
 public:
  void Write(const log::Message& message) override {
    if (message.level < log::Level::kWarn) {
      return;
    }
    const std::string line = log::FormatLine(message, {.color = false});
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fputc('\n', stderr);
  }

  void Flush() override { std::fflush(stderr); }
};

/**
 * Returns the tool actions given on the command line, in command line order.
 */
std::vector<CLIActionMatch> FindToolHits(const CLIArgList& args,
                                         std::span<const CLIAction> actions) {
  std::vector<CLIActionMatch> hits;
  for (const CLIOption& option : args.GetOptions()) {
    if (auto action = std::ranges::find(actions, option.name, &CLIAction::name);
        action != actions.end() && action->tool) {
      hits.push_back({*action, option});
    }
  }
  return hits;
}

}  // namespace

namespace detail {

#if REX_PLATFORM_WIN32
CLIArgList GetWindowsCommandLine() {
  i32 count = 0;
  LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!wide) {
    return CLIArgList::Parse(std::span<const std::string>{});
  }
  std::vector<std::string> args;
  for (i32 index = 1; index < count; ++index) {
    args.push_back(rex::string::ToUTF8(reinterpret_cast<const char16_t*>(wide[index])));
  }
  LocalFree(static_cast<HLOCAL>(wide));
  return CLIArgList::Parse(args);
}
#endif

int ReportEntryFailure(const char* what) noexcept {
  std::fprintf(stderr, "unhandled exception, %s\n", what);
  return static_cast<int>(ExitCode::kFailure);
}

int RunEntry(int (*entry)(const CLIArgList&), const CLIArgList& args,
             std::span<const DeclaredModule> modules) {
  SetDeclaredModules(
      [modules] { return std::vector<DeclaredModule>(modules.begin(), modules.end()); });
  const ScopeGuard finish([] {
    SetEntryRunning(false);
    ClearUnloaded();
    rex::Shutdown();
  });
  ClearUnloaded();
  SetEntryRunning(true);
  int code = 0;
  do {
    code = entry(args);
  } while (TakeUnloaded());
  return code;
}

}  // namespace detail

class AppInfoModule final : public Module {
 public:
  REX_MODULE_NAME(rex::modules::kAppInfo)
  REX_SERVES_FROM(info_, IAppInfo)

  explicit AppInfoModule(IAppInfo& info) : info_(info) {}

 private:
  IAppInfo& info_;
};

struct App::State final : IAppInfo {
  enum class Stage : u8 { kNone, kStarted, kShutdown };

  explicit State(App& owner) : app(owner) {}

  App& app;
  std::string name;
  std::atomic<AppPhase> phase{AppPhase::kStart};
  CLIArgList args;
  std::vector<std::string> positionals;
  std::optional<platform::InstanceLock> lock;
  Stage stage = Stage::kNone;
  bool failed = false;
  ExitCode failure_code = ExitCode::kFailure;
  bool error_reported = false;
  bool registered = false;
  bool signals = false;
  bool init_done = false;
  bool headless = false;
  bool on_init_done = false;
  bool device_lost = false;
  std::set<std::string> reported_unknown;
  bool ended_early = false;
  i32 final_code = 0;
  std::optional<CLIActionMatch> tool;
  StderrSink stderr_sink;
  ScopeGuard stderr_guard;
  IInterfaceFactory* private_host = nullptr;
  ILogger* logger = nullptr;
  rex::apu::IAudioSystem* audio = nullptr;
  rex::hid::IInputSystem* input = nullptr;
  rex::gpu::IGraphicsSystem* graphics = nullptr;
  gpu::IGraphicsSystemImpl* graphics_system_impl = nullptr;
  rex::ui::IUISystem* ui = nullptr;
  ui::IUISystemImpl* ui_system_impl = nullptr;
  AppInfoModule info_module{*this};

  std::string_view GetAppName() const override { return name; }
  std::string GetWindowTitle() override { return app.GetWindowTitle(); }

  void DetectHeadless() {
    if (ui && ui->GetSettings().driver.Get() == "none") {
      headless = true;
    }
    const std::span<const std::string> all = args.GetAll();
    for (size_t i = 0; i < all.size(); ++i) {
      if (all[i] == "--ui.driver=none" ||
          (all[i] == "--ui.driver" && i + 1 < all.size() && all[i + 1] == "none")) {
        headless = true;
      }
    }
  }

  i32 ResolveExitCode() const {
    const std::optional<i32> requested = detail::GetRequestedExitCode();
    if (requested && *requested != 0) {
      if (*requested < 0 || *requested > 255) {
        REXLOG_WARN("exit code {} is outside 0 to 255, ending with {}", *requested,
                    static_cast<i32>(ExitCode::kFailure));
        return static_cast<i32>(ExitCode::kFailure);
      }
      return *requested;
    }
    return failed ? static_cast<i32>(failure_code) : 0;
  }

  void ForgetSystems() {
    private_host = nullptr;
    logger = nullptr;
    audio = nullptr;
    input = nullptr;
    graphics = nullptr;
    graphics_system_impl = nullptr;
    ui = nullptr;
    ui_system_impl = nullptr;
  }

  static void DrainNotices(ISettingsRegistryControl& control) {
    for (const std::string& notice : control.TakeNotices()) {
      REXLOG_WARN("{}", notice);
    }
  }
};

namespace {

std::filesystem::path DefaultRoot(const std::string& name) {
  const std::filesystem::path root = platform::GetAppRoot(name);
  return root.empty() ? platform::GetExecutableFolder() : root;
}

}  // namespace

App::App(std::string_view name) : SettingOwner("app"), state_(std::make_unique<State>(*this)) {
  state_->name = name;
}

App::~App() {
  if (state_->stage == State::Stage::kStarted) {
    try {
      Shutdown();
    } catch (const std::exception& error) {
      REXLOG_ERROR("Shutdown from the destructor failed, {}", error.what());
    } catch (...) {
      REXLOG_ERROR("Shutdown from the destructor failed with an unknown exception");
    }
  }
  if (state_->stage != State::Stage::kNone && detail::ReleaseInitOwner(this)) {
    if (!detail::IsEntryRunning() || !detail::IsUnloaded()) {
      detail::ClearUnloaded();
      rex::Shutdown();
    }
  }
}

std::string_view App::GetName() const {
  return state_->name;
}

AppPhase App::GetPhase() const {
  return state_->phase.load();
}

void App::SetPhase(AppPhase phase) {
  state_->phase = phase;
}

std::span<const std::string> App::GetPositionalArgs() const {
  return state_->positionals;
}

const CLIArgList& App::GetCommandLine() const {
  REX_CHECK(state_->stage != State::Stage::kNone, "GetCommandLine is valid from the start of Init");
  return state_->args;
}

const CLIActionMatch* App::FindToolAction() const {
  return state_->tool ? &*state_->tool : nullptr;
}

void App::RequestShutdown() {
  rex::app::RequestShutdown(0);
}

void App::RequestRestart() {
  rex::app::RequestRestart();
}

Result<void> App::OnConfigure(SettingsRegistry&) {
  return Ok();
}

std::span<const CLIAction> App::GetActions() const {
  return {};
}

Result<void> App::OnAction(const CLIActionMatch&) {
  return Ok();
}

Result<i32> App::OnToolAction(const CLIActionMatch& match) {
  return Err<i32>(ErrorCategory::kNotImplemented,
                  std::format("the app declares the tool action '{}' and does not handle it",
                              match.action.name));
}

Result<void> App::OnInit() {
  return Ok();
}

void App::OnRun() {
  while (RunFrame()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void App::OnGraphicsDeviceLost() {
  rex::app::RequestShutdown(static_cast<i32>(ExitCode::kFailure));
  ReportError(
      "The graphics device was lost and the program has to close. The log file has the details.");
}

void App::OnShutdown() {}

void App::OnShutdownBegin() {}

void App::OnShutdownEnd() {}

void App::ReportError(std::string_view message) {
  REXLOG_ERROR("{}", message);
}

platform::CrashReporterOptions App::GetCrashOptions() {
  return {};
}

std::string App::GetWindowTitle() {
  return std::format("{} {}", GetName(), REXGLUE_BUILD_LABEL);
}

rex::ui::IUISystem* App::FindUI() {
  return state_->ui;
}

bool App::IsHeadlessRequested() const {
  return state_->headless;
}

Result<void> App::ReportStepFailure(std::string_view step, Error error) {
  state_->failed = true;
  state_->DetectHeadless();
  ReportError(std::format("{} failed: {}", step, error.GetDescription()));
  return std::unexpected(std::move(error));
}

bool App::RunFrame() {
  State& state = *state_;
  const bool running = state.ui_system_impl ? state.ui_system_impl->RunFrame(kFrameWaitMs)
                                            : state.private_host != nullptr;
  const bool lost = state.graphics != nullptr && state.graphics->IsDeviceLost();
  const bool was_lost = std::exchange(state.device_lost, lost);
  if (lost && !was_lost) {
    OnGraphicsDeviceLost();
  }
  return running && !IsShutdownRequested();
}

Result<void> App::Init(const CLIArgList& args) {
  State& state = *state_;
  if (state.stage != State::Stage::kNone) {
    return ReportStepFailure("Init", Error(ErrorCategory::kRuntime, "App::Init called twice"));
  }
  state.args = args;
  state.stage = State::Stage::kStarted;
  state.phase = AppPhase::kStart;
  detail::ResetAppState();
  detail::InstallSignalHandlers();
  state.signals = true;

  SettingsRegistry& settings = REX_SETTINGS();
  if (auto registered = settings.Register(*this); !registered) {
    return ReportStepFailure("settings", registered.error());
  }
  state.registered = true;
  (void)REX_LOGGER();
  rex::app::detail::ApplyEarlySettings(state.args);

  std::optional<Error> tool_error;
  if (std::vector<CLIActionMatch> tools = FindToolHits(state.args, GetActions()); !tools.empty()) {
    state.headless = true;
    Logger& logger = REX_LOGGER();
    state.stderr_guard = logger.AddSink(state.stderr_sink);
    if (auto off = logger.console.SetText(SettingLayer::kLock, "false"); !off) {
      return ReportStepFailure("tool run", off.error());
    }
    if (tools.size() > 1) {
      tool_error =
          Error(ErrorCategory::kConfig,
                std::format("the command line gives more than one tool action, --{} and --{}",
                            tools[0].action.name, tools[1].action.name));
    } else {
      if (!tools.front().action.tool_options.Has(CLIToolOption::kLogFile)) {
        if (auto off = logger.file.SetText(SettingLayer::kLock, "false"); !off) {
          return ReportStepFailure("tool run", off.error());
        }
      }
      state.tool = std::move(tools.front());
    }
  }

  const std::vector<DeclaredModule> declared = detail::ListDeclaredModules();
  if (declared.empty()) {
    return ReportStepFailure("modules",
                             Error(ErrorCategory::kConfig,
                                   "the program has no module list, set REQUIRED_MODULES in "
                                   "rexglue_configure_target"));
  }
  rex::Config config;
  config.modules = {
      {.name = modules::kAppInfo, .is_required = true, .compiled_in = &state.info_module}};
  config.modules.insert(config.modules.end(), declared.begin(), declared.end());
  config.pre_init = !state.tool;
  config.on_connected = [this, &state, &settings, &tool_error](
                            IInterfaceFactory& factory,
                            IInterfaceFactory& private_factory) -> Result<void> {
    state.private_host = &private_factory;
    const auto failed = [&](std::string_view step, Error error) {
      state.error_reported = true;
      return ReportStepFailure(step, std::move(error));
    };
    const auto rejected = [&](Error error) {
      state.error_reported = true;
      state.failed = true;
      state.failure_code = ExitCode::kUsage;
      const std::string line =
          std::format("command line action failed: {}\n", error.GetDescription());
      std::fwrite(line.data(), 1, line.size(), stderr);
      std::fflush(stderr);
      return Result<void>(std::unexpected(std::move(error)));
    };
    if (tool_error) {
      return rejected(*tool_error);
    }
    state.input = factory.Get<rex::hid::IInputSystem>();
    state.audio = factory.Get<rex::apu::IAudioSystem>();
    state.graphics = factory.Get<rex::gpu::IGraphicsSystem>();
    state.graphics_system_impl = private_factory.Get<gpu::IGraphicsSystemImpl>();
    state.ui = factory.Get<rex::ui::IUISystem>();
    state.ui_system_impl = private_factory.Get<ui::IUISystemImpl>();
    state.logger = factory.Get<ILogger>();
    if (auto* kernel_control = private_factory.Get<kernel::IKernelControl>()) {
      kernel_control->SetControls(private_factory);
    }
    if (state.ui_system_impl) {
      state.ui_system_impl->SetCloseHandler([] { rex::app::RequestShutdown(0); });
    }
    if (state.ui_system_impl && state.graphics_system_impl) {
      state.ui_system_impl->SetResizeHandler(
          [graphics = state.graphics_system_impl](u32 width, u32 height) {
            graphics->OnSurfaceResized(width, height);
          });
      state.ui_system_impl->SetNativeWindowChangedHandler(
          [graphics = state.graphics_system_impl](const NativeWindow& window) {
            graphics->OnNativeWindowChanged(window);
          });
      state.graphics_system_impl->SetTaskRunner(
          [ui = state.ui_system_impl](std::chrono::milliseconds timeout) {
            return ui->RunTasks(timeout);
          });
    }
    ISettingsRegistryControl& settings_control = *private_factory.Get<ISettingsRegistryControl>();
    ILoggerControl& logger_control = *private_factory.Get<ILoggerControl>();
    if (auto set = settings.SetText(SettingLayer::kTitle, name.GetName(), state.name); !set) {
      return failed("name", set.error());
    }
    if (auto set = settings.SetText(SettingLayer::kTitle, root.GetName(),
                                    rex::string::PathToUTF8(DefaultRoot(state.name)));
        !set) {
      return failed("root", set.error());
    }
    LogOpenFileLimit();

    if (auto configured = OnConfigure(settings); !configured) {
      return failed("OnConfigure", configured.error());
    }
    const std::span<const CLIAction> actions = GetActions();
    if (auto valid = rex::app::detail::ValidateCLIActions(actions); !valid) {
      return rejected(valid.error());
    }
    std::vector<CLIActionMatch> hits;
    rex::app::detail::ParseCommandLine(state.args, actions, &hits);
    for (const std::string& positional : state.args.GetPositionals()) {
      state.positionals.push_back(positional);
    }
    for (const CLIActionMatch& match : hits) {
      if (match.action.tool) {
        continue;
      }
      if (auto handled = OnAction(match); !handled) {
        return rejected(handled.error());
      }
    }
    if (const std::filesystem::path file = REX_PATHS().config_file.Get(); !file.empty()) {
      if (auto pinned = REX_PATHS().config_file.Set(SettingLayer::kRuntime, file); !pinned) {
        REXLOG_WARN("{}", pinned.error().GetDescription());
      }
      std::error_code exists;
      if (std::filesystem::exists(file, exists)) {
        if (auto loaded = settings.Load(file, SettingLayer::kFile); !loaded) {
          REXLOG_WARN("{}, so the config file is ignored", loaded.error().GetDescription());
        }
      }
    }
    settings_control.ApplyEnvironment();
    const bool takes_lock =
        !state.tool || state.tool->action.tool_options.Has(CLIToolOption::kInstanceLock);
    if (takes_lock && !instance_lock.Get().empty()) {
      auto lock = platform::InstanceLock::Acquire(instance_lock.Get());
      if (!lock) {
        const bool held = lock.error().code == kLockHeldCode;
        auto result = failed("instance lock", lock.error());
        if (held) {
          state.failure_code = ExitCode::kTempFail;
        }
        return result;
      }
      state.lock.emplace(std::move(*lock));
    }

    logger_control.ApplySettled();
    if (!logger_control.IsFileOpen()) {
      if (auto opened = logger_control.OpenFile(log_root.Get(), state.name); !opened) {
        REXLOG_WARN("{}", opened.error().GetDescription());
      }
    }
    State::DrainNotices(settings_control);

    if (IsShutdownRequested()) {
      // The error only unwinds rex::Init. Init reports success to the caller.
      state.ended_early = true;
      return Result<void>(
          std::unexpected(Error(ErrorCategory::kRuntime, "startup ended by a shutdown request")));
    }
    platform::CrashReporterOptions crash_options = GetCrashOptions();
    if (state.tool) {
      crash_options.show_dialog = false;
    }
    if (auto crash = platform::InstallCrashReporter(crash_options); !crash) {
      return failed("crash reporter", crash.error());
    }
    state.phase = AppPhase::kModuleStart;
    if (!state.tool) {
      state.DetectHeadless();
    }
    return Ok();
  };

  detail::SetInitOwner(this);
  if (auto started = rex::Init(config); !started) {
    ILogger* const logger = state.logger;
    state.ForgetSystems();
    if (state.ended_early) {
      // Shutdown flushes the log file through this pointer.
      state.logger = logger;
      return Ok();
    }
    if (state.error_reported) {
      return started;
    }
    return ReportStepFailure("modules", started.error());
  }
  ISettingsRegistryControl& settings_control = *state.private_host->Get<ISettingsRegistryControl>();
  State::DrainNotices(settings_control);
  if (state.ui_system_impl) {
    detail::SetShutdownWake([ui = state.ui_system_impl] { ui->EndFrameLoop(); });
  }
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  rex::platform::SetRunLimitHandler([] { rex::app::RequestShutdown(0); });
#endif

  settings_control.Freeze(SettingMode::kInitOnly);
  state.phase = AppPhase::kRunning;
  if (state.tool) {
    ReportUnknownSettings();
    auto code = OnToolAction(*state.tool);
    if (!code) {
      return ReportStepFailure("OnToolAction", code.error());
    }
    state.on_init_done = true;
    if (*code == 0) {
      ReportUnknownSettings();
    }
    rex::app::RequestShutdown(*code);
    return Ok();
  }
  if (auto initialized = OnInit(); !initialized) {
    return ReportStepFailure("OnInit", initialized.error());
  }
  state.on_init_done = true;
  ReportUnknownSettings();
  state.init_done = true;
  return Ok();
}

void App::ReportUnknownSettings() {
  for (const UnknownSetting& unknown :
       state_->private_host->Get<ISettingsRegistryControl>()->TakeUnknown()) {
    if (unknown.layer == SettingLayer::kCommandLine || unknown.layer == SettingLayer::kFile ||
        unknown.layer == SettingLayer::kEnvironment) {
      if (!state_->reported_unknown.insert(unknown.name).second) {
        continue;
      }
      REXLOG_WARN("unknown setting '{}' from {}", unknown.name,
                  unknown.layer == SettingLayer::kCommandLine ? "CommandLine"
                  : unknown.layer == SettingLayer::kFile      ? "Config"
                                                              : "Environment");
    }
  }
}

void App::Run() {
  if (state_->init_done) {
    OnRun();
  }
}

rex::hid::IInputSystem& App::GetInput() {
  REX_CHECK(state_->input,
            "GetInput is valid from OnConfigure, once the modules connect, until Shutdown, in a "
            "program that lists an input system");
  return *state_->input;
}

rex::gpu::IGraphicsSystem& App::GetGraphics() {
  REX_CHECK(state_->graphics,
            "GetGraphics is valid from OnConfigure, once the modules connect, until Shutdown, in a "
            "program that lists a graphics system");
  return *state_->graphics;
}

rex::ui::IUISystem& App::GetUI() {
  REX_CHECK(state_->ui,
            "GetUI is valid from OnConfigure, once the modules connect, until Shutdown, in a "
            "program that lists a UI system");
  return *state_->ui;
}

IInterfaceFactory& App::GetPrivateInterfaceFactory() {
  REX_CHECK(state_->private_host,
            "GetPrivateInterfaceFactory is valid from OnConfigure, once the modules connect, until "
            "Shutdown");
  return *state_->private_host;
}

IInterfaceFactory* App::FindPrivateInterfaceFactory() {
  return state_->private_host;
}

rex::apu::IAudioSystem& App::GetAudio() {
  REX_CHECK(state_->audio,
            "GetAudio is valid from OnConfigure, once the modules connect, until Shutdown, in a "
            "program that lists an audio system");
  return *state_->audio;
}

Result<void> SaveSettings() {
  if (!detail::HasInitOwner()) {
    return Err(ErrorCategory::kRuntime, "no app has run Init");
  }
  const std::filesystem::path file = REX_PATHS().config_file.Get();
  if (file.empty()) {
    return Err(ErrorCategory::kConfig, "app.config_file is empty");
  }
  return REX_SETTINGS().Save(file);
}

int App::Shutdown() {
  State& state = *state_;
  if (state.stage == State::Stage::kShutdown) {
    return state.final_code;
  }
  if (state.stage == State::Stage::kNone) {
    state.stage = State::Stage::kShutdown;
    state.phase = AppPhase::kShutdown;
    state.final_code = state.ResolveExitCode();
    return state.final_code;
  }
  state.phase = AppPhase::kShutdown;
  detail::SetShutdownWake({});
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  rex::platform::SetRunLimitHandler(nullptr);
#endif
  if (state.ui_system_impl) {
    state.ui_system_impl->SetCloseHandler({});
    state.ui_system_impl->SetResizeHandler({});
    state.ui_system_impl->SetNativeWindowChangedHandler({});
    state.ui_system_impl->BeginShutdown();
  }
  bool reload = detail::DecideReload(!state.failed && !state.tool && !state.ended_early);
  OnShutdownBegin();
  if (state.on_init_done) {
    OnShutdown();
  }
  OnShutdownEnd();
  if (const std::optional<i32> requested = detail::GetRequestedExitCode();
      reload && (state.failed || (requested && *requested != 0))) {
    detail::ClearUnloaded();
    reload = false;
  }
  if (state.registered) {
    REX_SETTINGS().Unregister(*this);
    state.registered = false;
  }
  state.lock.reset();
  if (reload) {
    rex::UnloadNonCoreModules();
  } else {
    rex::ShutdownModules();
  }

  state.final_code = state.ResolveExitCode();
  if (auto restart = reload ? std::nullopt : detail::TakeRestartArgs();
      restart && detail::CanRelaunchProcess()) {
    std::vector<std::string> relaunch_args = *restart;
    if (relaunch_args.empty()) {
      relaunch_args.assign(state.args.GetAll().begin(), state.args.GetAll().end());
    }
    if (auto relaunched = detail::RelaunchProcess(relaunch_args); !relaunched) {
      REXLOG_ERROR("relaunch failed: {}", relaunched.error().GetDescription());
      state.final_code = static_cast<i32>(ExitCode::kFailure);
    }
  }
  if (state.logger) {
    state.logger->Flush();
  }
  state.ForgetSystems();
  if (state.signals) {
    detail::RemoveSignalHandlers();
    state.signals = false;
  }
  state.stage = State::Stage::kShutdown;
  detail::FinishTeardown();
  return state.final_code;
}

}  // namespace rex::app
