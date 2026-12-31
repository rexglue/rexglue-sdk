/**
 * @file        app/title_app.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>
#include <span>
#include <string_view>

#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace rex::kernel {
class RecompiledModule;
}  // namespace rex::kernel

namespace rex::app {

/**
 * An app that runs a title. REX_TITLE_APP calls Init, LaunchTitle, Run and Shutdown in order. A
 * project with an installer or a launcher uses REX_TITLE_APP_MAIN, calling RunFrame until it is
 * ready to launch. LaunchTitle and UnloadTitle may run any number of times, each launch from a
 * fresh mapping. When the title exits on its own the app asks the user to restart it or exit, or
 * shuts down when headless. Every step and hook runs on the UI thread that called Init.
 */
class REX_EXPORT_TYPE_INFO TitleApp : public App {
 public:
  /**
   * @param app_name The app name.
   * @param code The recompiled module, such as the one GetRecompiledModule returns. It must have
   * static storage duration. The first Load adds it to the module group.
   */
  REX_APP_API TitleApp(std::string_view app_name, kernel::RecompiledModule& code);

  /**
   * @param app_name The app name.
   * @param variants The recompiled module of each variant of the title, such as
   * GetRecompiledModules returns. The app keeps the span. The span and the modules must have static
   * storage duration. Load selects the module whose section digest equals the one of the
   * game executable and adds it to the module group. A later Load of another variant fails until a
   * reload.
   */
  REX_APP_API TitleApp(std::string_view app_name,
                       std::span<kernel::RecompiledModule* const> variants);
  REX_APP_API ~TitleApp() override;

  /**
   * The launch phase. Runs CreateTitleFileSystemProvider, TitleRuntime::Load, OnTitleLaunch, then
   * TitleRuntime::Launch. Launch calls OnTitleLaunch of the modules that serve ITitleEvents. Call
   * on the UI thread after Init. Returns Ok and does nothing once shutdown is requested.
   *
   * @return Ok, or an error. The app shows the error to the user.
   */
  [[nodiscard]] REX_APP_API Result<void> LaunchTitle();

  /**
   * The unload phase. Runs TitleRuntime::Unload with TitleUnloadReason::kTitleExit and returns to
   * running. Does nothing while the app unloads the title, such as inside OnTitleUnload. Call on
   * the UI thread.
   */
  REX_APP_API void UnloadTitle();

  /**
   * Returns the title runtime, loaded or not.
   */
  REX_APP_API rex::kernel::TitleRuntime& GetTitleRuntime();

 protected:
  /**
   * Returns the file tree that LaunchTitle mounts as the game, before TitleRuntime::Load. A tree
   * replaces title.game_root, which LaunchTitle then neither requires nor checks. A restart calls
   * it again.
   *
   * @return The file tree, null to mount title.game_root, or the error that stops the launch. The
   *         default returns null.
   */
  [[nodiscard]] REX_APP_API virtual Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>>
  CreateTitleFileSystemProvider();

  /**
   * Runs after TitleRuntime::Load and before TitleRuntime::Launch, ahead of the OnTitleLaunch of
   * the modules that serve ITitleEvents.
   *
   * @param title The loaded runtime.
   * @return Ok, or an error that stops the launch.
   */
  [[nodiscard]] REX_APP_API virtual Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title);

  /**
   * The title exited on its own. The default asks the player to restart or exit. With no window or
   * a shutdown requested it requests shutdown with 0 for kNormalExit and kHardExit, and 1 for
   * kTitleDataError and kBugCheck.
   */
  REX_APP_API virtual void OnTitleExit(rex::kernel::TitleExitReason reason);

  /**
   * Runs each time a loaded title unloads, after every guest thread has stopped and the modules
   * that serve ITitleEvents got OnTitleUnload, before the drivers detach and guest memory is freed.
   * Guest memory is mapped, the runtime services work and REX_RUNTIME() returns the runtime. It
   * runs on the thread that unloads, the UI thread for UnloadTitle, RestartTitle and Shutdown. The
   * default does nothing.
   *
   * @param title The runtime that unloads.
   */
  REX_APP_API virtual void OnTitleUnload(rex::kernel::TitleRuntime& title);

  /** Runs the title until it exits or shutdown is requested. */
  REX_APP_API void OnRun() override;

  /**
   * Reports an error through the host.
   *
   * @param message The error text.
   */
  REX_APP_API void ReportError(std::string_view message) override;

  /**
   * Returns the options the crash reporter starts with.
   */
  REX_APP_API platform::CrashReporterOptions GetCrashOptions() override;

  /**
   * Ends the frame loop, cancels open prompts and unloads the title, with
   * TitleUnloadReason::kReload when Shutdown accepted a reload and kAppStop otherwise. An
   * override calls TitleApp::OnShutdownBegin() first. The rest of the override then runs with the
   * guest threads stopped and guest memory freed.
   */
  REX_APP_API void OnShutdownBegin() override;

  REX_APP_API void OnShutdownEnd() override;

  REX_APP_API void RestartTitle();

 private:
  void InstallRecompiledImageSelector();
  void UnloadTitle(rex::kernel::TitleUnloadReason reason);
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace rex::app

/**
 * Defines main, and wWinMain on Windows, for a title app. An exception that escapes is printed to
 * stderr and the exit code is rex::ExitCode::kFailure.
 *
 * @param AppClass A class deriving from rex::app::TitleApp whose default constructor passes the app
 * name and the module GetRecompiledModule returns to TitleApp.
 *
 * @code
 * #include "generated/default/foo_init.h"
 *
 * class FooApp : public rex::app::TitleApp {
 *  public:
 *   FooApp() : TitleApp("foo", GetRecompiledModule()) {}
 * };
 * REX_TITLE_APP(FooApp)
 * @endcode
 */
#define REX_TITLE_APP(AppClass)                             \
  static int ReXTitleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                       \
    if (rex_app.Init(args) && rex_app.LaunchTitle()) {      \
      rex_app.Run();                                        \
    }                                                       \
    return rex_app.Shutdown();                              \
  }                                                         \
  REX_DETAIL_ENTRY_POINTS(ReXTitleEntry)

/**
 * Defines the entry point for a title app that calls its own steps, such as one with an installer.
 *
 * @param AppClass A class deriving from rex::app::TitleApp with a default constructor.
 * @param Function A function taking AppClass& and const rex::CLIArgList&, returning int.
 *
 * @code
 * int GameMain(Game& game, const rex::CLIArgList& args) {
 *   if (game.Init(args)) {
 *     while (game.RequiresInstall() && game.RunFrame()) {
 *     }
 *     if (game.LaunchTitle()) {
 *       game.Run();
 *     }
 *   }
 *   return game.Shutdown();
 * }
 * REX_TITLE_APP_MAIN(Game, GameMain)
 * @endcode
 */
#define REX_TITLE_APP_MAIN(AppClass, Function)              \
  static int ReXTitleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                       \
    return Function(rex_app, args);                         \
  }                                                         \
  REX_DETAIL_ENTRY_POINTS(ReXTitleEntry)
