/**
 * @file        app/app.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/cli.h>
#include <rex/platform.h>
#include <rex/platform/process.h>
#include <rex/app_info.h>
#include <rex/module.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace rex {

namespace gpu {
class IGraphicsSystem;
}  // namespace gpu
namespace apu {
class IAudioSystem;
}  // namespace apu
namespace hid {
class IInputSystem;
}  // namespace hid
namespace ui {
class IUISystem;
}  // namespace ui

}  // namespace rex

namespace rex::app {

/**
 * Phase of the app lifecycle. kTitleLaunch, kTitleRunning and kTitleStop exist only in a
 * TitleApp.
 */
enum class AppPhase : u8 {
  kStart,       /**< Init. Modules load and connect, and the settings layers apply. */
  kModuleStart, /**< Host modules load, and every module starts. */
  kRunning,     /**< Window, input, audio, UI and overlays work, with no title. */
  kTitleLaunch, /**< rex::kernel::TitleRuntime loads and launches. */
  kTitleRunning,
  kTitleStop, /**< rex::kernel::TitleRuntime stops, then kRunning again. */
  kShutdown,  /**< Modules shut down and unload in reverse and logging goes last. */
};

/**
 * A program derives from it, overrides the hooks it needs and hands the class to REX_TITLE_APP or
 * REX_CONSOLE_APP. It owns the app.* path settings.
 */
class REX_EXPORT_TYPE_INFO App : public SettingOwner {
 public:
  REX_SETTING(std::string, name, "", "App name, set by the constructor", kInitOnly, kNoSave);
  REX_SETTING(std::filesystem::path, root, "",
              "Folder the app keeps its files in, the folder of the executable when empty",
              kInitOnly);
  REX_SETTING(std::filesystem::path, log_root, "{app.root}/logs", "Log folder", kInitOnly);
  REX_SETTING(std::string, instance_lock, "",
              "Lock name only one running copy may hold, empty for none", kInitOnly);

  /**
   * @param name The app name, which names the config file and the log file.
   */
  REX_APP_API explicit App(std::string_view name);
  REX_APP_API ~App() override;

  App(const App&) = delete;
  App& operator=(const App&) = delete;

  REX_APP_API std::string_view GetName() const;

  REX_APP_API AppPhase GetPhase() const;

  /**
   * Returns the positional command line arguments the framework did not consume.
   */
  REX_APP_API std::span<const std::string> GetPositionalArgs() const;

  /**
   * Returns the command line that Init received, with every option and positional argument.
   *
   * @return The list, valid from the start of Init, including OnConfigure, until the app is
   *         destroyed. Before Init it fails a check.
   */
  [[nodiscard]] REX_APP_API const CLIArgList& GetCommandLine() const;

  /**
   * Returns the tool action given on the command line, or null in a game run.
   *
   * @return The action and the text given with it, valid from the start of OnConfigure until the
   *         app is destroyed, including OnShutdown.
   */
  REX_APP_API const CLIActionMatch* FindToolAction() const;

  /**
   * Returns the input system of a program that lists one. Its settings register in Init and it
   * starts with the modules.
   */
  REX_APP_API rex::hid::IInputSystem& GetInput();

  /** Returns the graphics system of a program that lists one. */
  REX_APP_API rex::gpu::IGraphicsSystem& GetGraphics();

  /** Returns the audio system of a program that lists one. */
  REX_APP_API rex::apu::IAudioSystem& GetAudio();

  /** Returns the UI system of a program that lists one. */
  REX_APP_API rex::ui::IUISystem& GetUI();

  /**
   * Asks the app to shut down, stopping a running title first. Any thread.
   */
  REX_APP_API void RequestShutdown();

  /**
   * Asks the app to shut down and start the process again with the same arguments, so
   * kRequiresRestart settings take effect. Any thread.
   */
  REX_APP_API void RequestRestart();

  /**
   * The start and modules phases. Ends with OnInit.
   *
   * Before the modules load, Init applies the environment and the command line to the settings
   * registered then, such as log.console, and reads both again after OnConfigure. Until that later
   * read, a setting the user gave reports the default layer.
   *
   * A shutdown or restart requested in OnConfigure or in OnAction ends startup once the
   * log file is open, before the crash reporter and before any host module loads. OnInit does not
   * run, Init returns Ok and logs no error, and the caller goes on to Shutdown. A caller that runs
   * Init itself checks rex::app::IsShutdownRequested to know which of the two happened.
   *
   * A command line with a tool action starts a tool run. Lines at warn and above go to stderr, no
   * host module loads and no dialog shows. log.console is locked off, and log.file too unless the
   * action declares kLogFile. A title layer write to either in OnConfigure returns an error. The
   * instance lock is taken only when the action declares kInstanceLock. OnToolAction runs in place
   * of OnInit. Its exit code is requested as the shutdown, and Run returns immediately.
   *
   * @return Ok after OnInit or OnToolAction, or Ok with startup ended early because a shutdown or
   *         restart was requested, or an error, which the app logged and showed.
   */
  [[nodiscard]] REX_APP_API Result<void> Init(const CLIArgList& args);

  /**
   * Runs one frame of the running phase, delivering window events and the work posted to the UI
   * thread.
   *
   * @return False once a shutdown was requested or the UI loop ended, and before the modules
   *         connect. In a program that lists no UI system, true until a shutdown is requested.
   */
  REX_APP_API bool RunFrame();

  /** The running phase. Calls OnRun. */
  REX_APP_API void Run();

  /**
   * The shutdown phase. Safe after a failed Init.
   *
   * @return The exit code passed to rex::app::RequestShutdown when it is not 0. Otherwise
   *         rex::ExitCode::kUsage for a command line error, rex::ExitCode::kTempFail for an
   *         instance lock held by another instance, rex::ExitCode::kFailure for any other failed
   *         step, or 0. A requested code outside 0 to 255 gives 1.
   */
  REX_APP_API int Shutdown();

 protected:
  /**
   * Init, after the modules connect and before the config file, environment and command line
   * apply. Set title layer values and register the program's own setting owners here. A shutdown or
   * restart requested here ends startup before any host module loads.
   *
   * @return Ok, or an error that fails Init.
   */
  [[nodiscard]] REX_APP_API virtual Result<void> OnConfigure(SettingsRegistry& settings);

  /**
   * Returns the command line actions this program accepts, such as --version. The default has none.
   */
  REX_APP_API virtual std::span<const CLIAction> GetActions() const;

  /**
   * Init, after the command line is read, once for each action given. A shutdown or restart
   * requested here ends startup once the log file is open, before any host module loads.
   *
   * @param match The action and the text given with it.
   * @return Ok, or an error that fails Init.
   */
  [[nodiscard]] REX_APP_API virtual Result<void> OnAction(const CLIActionMatch& match);

  /**
   * Init, in place of OnInit in a tool run, once the modules start. No host module is loaded and no
   * window is open. Interfaces such as the file system factory answer through REX_INTERFACE. The
   * default returns an error that states the app declares a tool action and does not handle it.
   *
   * Init logs a warning for each unknown setting name before this runs, and again after it for the
   * names that became unknown during it, only when it returns exit code 0. A name logs once. An
   * owner registered here can get the early warning for its names. A tool registers its owners in
   * OnConfigure.
   *
   * @param match The tool action and the text given with it.
   * @return The exit code, which Shutdown returns, or an error, which fails Init and makes
   *         Shutdown return rex::ExitCode::kFailure.
   */
  [[nodiscard]] REX_APP_API virtual Result<i32> OnToolAction(const CLIActionMatch& match);

  /**
   * Init, last. The systems run and the window is open. Add fonts, styles and overlays here.
   *
   * @return Ok, or an error that fails Init.
   */
  [[nodiscard]] REX_APP_API virtual Result<void> OnInit();

  /** The default calls RunFrame until a shutdown is requested. */
  REX_APP_API virtual void OnRun();

  /**
   * RunFrame, on its thread, once for each loss of the graphics device. The default reports the
   * loss with ReportError and requests shutdown with rex::ExitCode::kFailure.
   */
  REX_APP_API virtual void OnGraphicsDeviceLost();

  /** Shutdown, before the modules shut down. Logging and settings work. */
  REX_APP_API virtual void OnShutdown();

  /** Reports an error from a lifecycle step. The base class logs it. */
  REX_APP_API virtual void ReportError(std::string_view message);

  /** The base class names the app after the executable and shows no dialog. */
  REX_APP_API virtual platform::CrashReporterOptions GetCrashOptions();

  /**
   * Returns the title of the window. Init calls it once, before the window opens. The graphics
   * driver is loaded, so GetGraphics().RequiresVulkanSurface() is valid. The setting
   * ui.window_title replaces the title when it has a value.
   *
   * @return The title. The default is the app name and the build label.
   */
  REX_APP_API virtual std::string GetWindowTitle();

  /**
   * Returns the UI system, or null while the systems are not connected, after a failed start
   * released them and after Shutdown.
   */
  REX_APP_API rex::ui::IUISystem* FindUI();

  /**
   * Reports whether the program set ui.driver to none, in any layer or on the command line. The
   * answer holds after the UI system is gone.
   */
  REX_APP_API bool IsHeadlessRequested() const;

  /**
   * Marks a failed lifecycle step so Shutdown returns rex::ExitCode::kFailure, and reports it.
   *
   * @param step Name of the step, used in the report.
   * @return The error, for the step to return.
   */
  [[nodiscard]] REX_APP_API Result<void> ReportStepFailure(std::string_view step, Error error);

  /** Stops what a derived app type runs. Shutdown calls it first, before OnShutdown. */
  REX_APP_API virtual void OnShutdownBegin();

  /**
   * Releases what a derived app type created after Init. Runs after OnShutdown.
   */
  REX_APP_API virtual void OnShutdownEnd();

  /** Returns the internal interfaces of the systems, for TitleRuntime::Launch. */
  REX_APP_API IInterfaceFactory& GetPrivateInterfaceFactory();

  /**
   * Returns the internal interfaces of the systems, or null before the modules connect and after a
   * failed Init.
   */
  REX_APP_API IInterfaceFactory* FindPrivateInterfaceFactory();

  /** Moves the app to a phase between kRunning and kTitleStop, for an app that runs a title. */
  REX_APP_API void SetPhase(AppPhase phase);

 private:
  void ReportUnknownSettings();

  struct State;
  std::unique_ptr<State> state_;
};

/**
 * Requests shutdown of the running app. Any thread. A later request does not change the exit code,
 * unless App::Shutdown accepted a reload and the later code is not 0.
 *
 * @param exit_code The exit code Shutdown returns. 0 gives the code of a failed step. A value
 *                  outside 0 to 255 gives 1.
 */
REX_APP_API void RequestShutdown(i32 exit_code);

/**
 * Requests shutdown of the running app and a new process of it once Shutdown completes. Any thread.
 * A request made after App::Shutdown accepted a reload starts no new process when the reload
 * runs.
 *
 * @param args Arguments for the new process. Empty reuses the current arguments.
 */
REX_APP_API void RequestRestart(std::vector<std::string> args = {});

/**
 * Requests shutdown of the running app with exit code 0 and, when the entry point comes from
 * REX_CONSOLE_APP, REX_CONSOLE_APP_MAIN, REX_TITLE_APP or REX_TITLE_APP_MAIN, a new run of the
 * program in the same process. Shutdown unloads everything above the core modules and the entry
 * point builds a new app. Settings values and the log file stay. Any thread. A pending
 * RequestRestart wins and no new run starts. A tool run and a run that failed to start end the
 * process. Shutdown accepts or refuses the reload before OnShutdownBegin runs. A request that
 * arrives later starts no new run. A failed step or a requested exit code other than 0 during
 * OnShutdownBegin, OnShutdown or OnShutdownEnd cancels an accepted reload, and the process ends
 * with that code.
 */
REX_APP_API void RequestReload();

/**
 * Requests that the running title app unloads its title and launches it again, on the UI thread.
 * Any thread. Requests that arrive before the restart runs make one restart.
 *
 * @return True when the restart was queued. False when no title app has launched a title, a
 *         restart is queued, or shutdown has been requested.
 */
REX_APP_API bool RequestTitleRestart();

/**
 * Saves the settings to app.config_file, as ISettingsRegistry::Save does for that file. Any thread.
 *
 * @return Ok, or an error when no app has run Init, app.config_file is empty or the file cannot be
 *         written.
 */
[[nodiscard]] REX_APP_API Result<void> SaveSettings();

/**
 * Reports whether shutdown of the running app has been requested.
 *
 * @return True once rex::app::RequestShutdown or rex::app::RequestRestart has been called.
 */
REX_APP_API bool IsShutdownRequested();

}  // namespace rex::app

/**
 * Defines the entry point for a console app. An exception that escapes is printed to stderr and the
 * exit code is rex::ExitCode::kFailure.
 *
 * @param AppClass A class deriving from rex::app::App with a default constructor.
 *
 * @code
 * class FooTool : public rex::app::App {
 *  public:
 *   FooTool() : App("foo") {}
 * };
 * REX_CONSOLE_APP(FooTool)
 * @endcode
 */
#define REX_CONSOLE_APP(AppClass)                             \
  static int ReXConsoleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                         \
    if (rex_app.Init(args)) {                                 \
      rex_app.Run();                                          \
    }                                                         \
    return rex_app.Shutdown();                                \
  }                                                           \
  REX_DETAIL_ENTRY_POINTS(ReXConsoleEntry)

/**
 * Defines the entry point for a console app that calls its own steps.
 *
 * @param AppClass A class deriving from rex::app::App with a default constructor.
 * @param Function A function taking AppClass& and const rex::CLIArgList&, returning int.
 *
 * @code
 * int FooToolMain(FooTool& tool, const rex::CLIArgList& args) {
 *   if (tool.Init(args)) {
 *     tool.Run();
 *   }
 *   return tool.Shutdown();
 * }
 * REX_CONSOLE_APP_MAIN(FooTool, FooToolMain)
 * @endcode
 */
#define REX_CONSOLE_APP_MAIN(AppClass, Function)              \
  static int ReXConsoleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                         \
    return Function(rex_app, args);                           \
  }                                                           \
  REX_DETAIL_ENTRY_POINTS(ReXConsoleEntry)

namespace rex::app {

namespace detail {

/**
 * Prints an exception that escaped an entry point to stderr.
 *
 * @return rex::ExitCode::kFailure.
 */
REX_APP_API int ReportEntryFailure(const char* what) noexcept;

/**
 * Returns the module list of the program, which the build defines from the module lists of
 * rexglue_configure_target.
 */
std::span<const DeclaredModule> GetDeclaredModules();

/**
 * Runs an entry function, runs it again while a reload is pending, then stops the runtime.
 *
 * @param entry The function that builds an app, runs it and returns its exit code.
 * @param args The command line passed to every run.
 * @param modules The module list of the program, which must outlive the call.
 * @return The exit code of the last run.
 */
REX_APP_API int RunEntry(int (*entry)(const CLIArgList&), const CLIArgList& args,
                         std::span<const DeclaredModule> modules);

/**
 * Runs the body of an entry point and turns an escaping exception into a message on stderr.
 *
 * @tparam Fn Callable that takes no arguments and returns the exit code.
 * @return What fn returns, or rex::ExitCode::kFailure when it throws.
 */
template <typename Fn>
int RunGuarded(Fn&& fn) noexcept {
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::exception& error) {
    return ReportEntryFailure(error.what());
  } catch (...) {
    return ReportEntryFailure("unknown exception");
  }
}

#if REX_PLATFORM_WIN32
/**
 * Returns the process command line on Windows, where wWinMain receives no argv. The arguments
 * exclude the program name.
 */
REX_APP_API CLIArgList GetWindowsCommandLine();
#endif

}  // namespace detail

}  // namespace rex::app

#if REX_PLATFORM_WIN32
/**
 * Defines main and wWinMain, both calling fn with the parsed command line.
 *
 * @param fn A function taking const rex::CLIArgList& and returning int.
 *
 * @code
 * REX_DETAIL_ENTRY_POINTS(FooEntry)
 * @endcode
 */
#define REX_DETAIL_ENTRY_POINTS(fn)                                                        \
  int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {                                  \
    return ::rex::app::detail::RunGuarded([] {                                             \
      return ::rex::app::detail::RunEntry(fn, ::rex::app::detail::GetWindowsCommandLine(), \
                                          ::rex::app::detail::GetDeclaredModules());       \
    });                                                                                    \
  }                                                                                        \
  int main(int argc, char** argv) {                                                        \
    return ::rex::app::detail::RunGuarded([&] {                                            \
      return ::rex::app::detail::RunEntry(fn, ::rex::CLIArgList::Parse(argc, argv),        \
                                          ::rex::app::detail::GetDeclaredModules());       \
    });                                                                                    \
  }
#elif REX_PLATFORM_ANDROID
/**
 * Defines SDL_main and main, both calling fn with the parsed command line. SDL_main has C linkage
 * and default visibility. An Android app loads the program as a shared library and SDL calls its
 * SDL_main.
 *
 * @param fn A function taking const rex::CLIArgList& and returning int.
 *
 * @code
 * REX_DETAIL_ENTRY_POINTS(FooEntry)
 * @endcode
 */
#define REX_DETAIL_ENTRY_POINTS(fn)                                                       \
  extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) { \
    return ::rex::app::detail::RunGuarded([&] {                                           \
      return ::rex::app::detail::RunEntry(fn, ::rex::CLIArgList::Parse(argc, argv),       \
                                          ::rex::app::detail::GetDeclaredModules());      \
    });                                                                                   \
  }                                                                                       \
  int main(int argc, char** argv) {                                                       \
    return SDL_main(argc, argv);                                                          \
  }
#else
#define REX_DETAIL_ENTRY_POINTS(fn)                                                  \
  int main(int argc, char** argv) {                                                  \
    return ::rex::app::detail::RunGuarded([&] {                                      \
      return ::rex::app::detail::RunEntry(fn, ::rex::CLIArgList::Parse(argc, argv),  \
                                          ::rex::app::detail::GetDeclaredModules()); \
    });                                                                              \
  }
#endif
