# App Lifecycle

Most programs built with the SDK have an app class. The app class starts the SDK, runs the game and stops everything when the program ends. You derive a class from it and override functions, called hooks, to add your own code at each stage.

There are two base classes. Use `rex::app::TitleApp` for a program that runs a game. Use `rex::app::App` for a tool that needs the SDK but no game. For a program without an app class, see [Programs Without an App Class](../runtime/index.md#programs-without-an-app-class).

## Creating an App

`rexglue init` writes a minimal app class to `src/main.cpp`:

```cpp
#include <rex/app/title_app.h>

#include "generated/default/mygame_init.h"

class MygameApp : public rex::app::TitleApp {
 public:
  MygameApp() : TitleApp("mygame", GetRecompiledModule()) {}
};

REX_TITLE_APP(MygameApp)
```

The first argument of the constructor is the name of the app. The config file and the log file use this name. `GetRecompiledModule` comes from the generated header and returns the recompiled code of the game.

`REX_TITLE_APP` defines the `main` function. It starts the SDK, launches the game, and shuts down when the user closes the window.

### Creating a Tool

A class that derives from `App` runs without a window, graphics, audio and input unless you [select modules](../modules/index.md#host-modules) for them. Override `OnRun` to do the work, and use `REX_CONSOLE_APP`:

```cpp
#include <rex/app/app.h>
#include <rex/logging/log_category.h>

class Inspector : public rex::app::App {
 public:
  Inspector() : App("inspector") {}

 protected:
  void OnRun() override { REXLOG_INFO("the SDK is running"); }
};

REX_CONSOLE_APP(Inspector)
```

The program ends when `OnRun` returns. If you do not override `OnRun`, the program runs until something [requests a shutdown](#shutdown).

## Adding Your Own Code

Override a hook to run code at a stage of the program. This app sets the window title before the systems start and prepares its data before the game runs:

```cpp
class MygameApp : public rex::app::TitleApp {
 public:
  MygameApp() : TitleApp("mygame", GetRecompiledModule()) {}

 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    return settings.SetText(rex::SettingLayer::kTitle, "ui.window_title", "My Game");
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    // The game is in memory and its threads have not started.
    return rex::Ok();
  }
};
```

A hook that returns a `Result` can return an error to stop the startup or the launch. See [Errors](../reference/errors.md) for the `Result` type.

### Startup Hooks

These hooks run while the program starts, in this order. `OnAction` runs once for each action on the command line, and the others run once:

| Hook | Use it to |
|---|---|
| `OnConfigure` | Register your settings and change the defaults of SDK settings. See [Settings](settings.md). |
| `OnAction` | Handle a [command line action](#command-line-actions). |
| `GetCrashOptions` | Set the program name in crash reports and choose whether a crash shows a dialog. |
| `OnInit` | Add fonts, overlays and other parts of your program. The window is open. |

### Game Hooks

`TitleApp` has these hooks for the game:

| Hook | When the SDK calls it | Use it to |
|---|---|---|
| `CreateTitleFileSystemProvider` | Before each launch | Provide the game files from your own [file system provider](../filesystem/filesystem.md#file-system-providers) instead of `title.game_root`. |
| `OnTitleLaunch` | After the game loads and before its threads start | Prepare work that needs the memory of the game. |
| `OnTitleExit` | When the game ends on its own | Replace the default prompt. See [Game Exit](#title-exit). |
| `OnTitleUnload` | After all threads of the game stop and before its memory is freed | Release what your program holds in the memory of the game. |

### Shutdown Hooks

These hooks run once while the program stops, in this order:

| Hook | Use it to |
|---|---|
| `OnShutdownBegin` | Reset pointers into the memory of the game. |
| `OnShutdown` | Stop what you started in `OnInit` or [`OnToolAction`](#tool-runs). The SDK calls it only if that hook succeeded. |
| `OnShutdownEnd` | Release what you created before `OnInit`, such as in `OnConfigure`. |

`TitleApp` unloads the game in its own `OnShutdownBegin`. When you override `OnShutdownBegin` or `OnShutdownEnd`, call the function of `TitleApp` first:

```cpp
void MygameApp::OnShutdownBegin() {
  TitleApp::OnShutdownBegin();
  // The threads of the game have stopped and its memory is freed.
  guest_state_ = nullptr;
}
```

`OnShutdownBegin` and `OnShutdownEnd` run after a failed startup too. The systems may be missing then, so call `FindUI`, which can return null, instead of `GetUI`.

### Other Hooks

- `OnRun` runs the program until it ends. Override it to replace the frame loop. Call `RunFrame` in your loop until it returns false.
- `OnGraphicsDeviceLost` runs on the UI thread when the graphics device is lost, for example after a crash of the graphics driver. The default calls `ReportError` and ends the program with exit code 1. The game draws nothing more until the program restarts.
- `ReportError` receives the text of an error in a startup or launch step, or of a lost graphics device. The default writes it to the log, and `TitleApp` shows it in a message box.

## Using the Systems

The app class has functions that return the systems of the SDK, such as `GetUI`, `GetInput`, `GetAudio` and `GetGraphics`. You can call them from `OnConfigure` until the program has shut down. An earlier call ends the program with an error.

### UI Thread

The UI thread is the thread that starts the app. It runs the window, and the SDK calls every hook on it. Code on another thread, such as a [codegen hook](../codegen/hooks.md) in the game, must not call `LaunchTitle` or `UnloadTitle` itself. Send the work to the UI thread:

```cpp
#include <rex/ui_thread.h>

if (auto* ui = REX_INTERFACE(rex::IUIThread)) {
  ui->PostTask([] {
    // Runs on the UI thread.
  });
}
```

`PostTask` returns immediately. Use `RunSynchronous` to wait until the function has run. It returns false if the function did not run, for example because the call came from a [change function](settings.md#change-callbacks) of a setting.

After the UI system stops, a call from another thread has no effect. `PostTask` discards the function, and `RunSynchronous` returns false.

The functions in `rex::app` that request a [shutdown](#shutdown), a [restart of the game](#restarting-the-game) or a [reload](#reload) work from any thread.

## Entry Macros

Each app needs one entry macro, which defines `main`, and `wWinMain` on Windows:

| Macro | Purpose |
|---|---|
| `REX_TITLE_APP` | Starts the SDK, launches the game and runs it. |
| `REX_CONSOLE_APP` | Starts the SDK and calls `OnRun`. |
| `REX_TITLE_APP_MAIN`, `REX_CONSOLE_APP_MAIN` | Call a function that you write. The function starts the SDK, runs the program and shuts it down. |

Use `REX_TITLE_APP_MAIN` to do work between the start of the SDK and the launch of the game, such as an installer. In this example, `RequiresInstall` is a function of your own class:

```cpp
int GameMain(MygameApp& app, const rex::CLIArgList& args) {
  if (app.Init(args)) {
    while (app.RequiresInstall() && app.RunFrame()) {
    }
    if (app.LaunchTitle()) {
      app.Run();
    }
  }
  return app.Shutdown();
}

REX_TITLE_APP_MAIN(MygameApp, GameMain)
```

`RunFrame` runs one frame of the window and returns false when the program must end. Always end with `Shutdown`, even if `Init` fails. It returns the exit code of the program.

## Command Line Actions

An action is a command line option of your program that is not a setting, such as `--repair`. Declare your actions in `GetActions` and handle them in `OnAction`:

```cpp
static constexpr std::array<rex::CLIAction, 1> kActions = {
    REX_CLI_ACTION(repair, "Installs the game files again.")};

std::span<const rex::CLIAction> MygameApp::GetActions() const {
  return kActions;
}

rex::Result<void> MygameApp::OnAction(const rex::CLIActionMatch& match) {
  if (match.action.name == "repair") {
    repair_ = true;
  }
  return rex::Ok();
}
```

The name of an action starts with a lowercase letter and contains lowercase letters, digits, hyphens and underscores. If the user gives a value, as in `--repair=full`, it is in `match.option.value`.

`OnAction` runs before the config file loads. To read other parts of the command line, call `GetCommandLine` or `GetPositionalArgs`. `GetCommandLine` returns the whole command line and works in every startup hook. For example, `GetCommandLine().Get("name")` returns the value of the option `--name`. `GetPositionalArgs` returns only the arguments that are not options, and works from `OnAction` on.

## Tool Runs

A tool action does one job in place of the game and then ends the program. The program opens no window and loads no game. Use a tool action to export data or prepare files with the same executable that runs the game.

Declare the action with `REX_CLI_TOOL_ACTION` and handle it in `OnToolAction`, which returns the exit code. In this example, `WriteDocs` is a function of your own class that returns true on success:

```cpp
static constexpr std::array<rex::CLIAction, 1> kActions = {
    REX_CLI_TOOL_ACTION(lua-docs, "Writes the Lua API reference to a folder.",
                        rex::CLIToolOption::kLogFile)};

rex::Result<rex::i32> MygameApp::OnToolAction(const rex::CLIActionMatch& match) {
  const std::string folder = match.option.value.value_or("docs");
  return WriteDocs(folder) ? 0 : 1;
}
```

The user starts it with `mygame --lua-docs=out`.

A tool run differs from a normal run in these ways:

- `OnToolAction` runs instead of `OnInit`. The other startup hooks run as usual. From `OnConfigure` on, `FindToolAction` returns the tool action, or null in a normal run.
- The SDK modules run, but the graphics, audio, input and UI systems load no host module. The SDK does not call `PreInit` of any module.
- Messages at `warn` and above go to standard error. The log file is written only if the action has the option `rex::CLIToolOption::kLogFile`. A write to `log.console` in `OnConfigure` returns an error, and so does a write to `log.file` without this option.
- The program takes the [instance lock](../filesystem/filesystem.md#single-instance) only if the action has the option `rex::CLIToolOption::kInstanceLock`.
- No message box and no crash dialog appear.

If `OnToolAction` returns an error instead of a code, the program prints the error and ends with exit code 1.

The command line can contain only one tool action. Register the settings of a tool in `OnConfigure`, so that the SDK does not report their names as unknown.

## Startup Order

The entry macro calls `Init`, which starts the SDK in this order:

1. The modules in `REQUIRED_MODULES` of the [module list](../reference/cmake.md#module-list) load.
2. `OnConfigure` runs.
3. The app reads the command line and calls `OnAction` for each action.
4. The app applies the config file and the environment.
5. The app takes the instance lock, opens the log file and starts the crash reporter.
6. The modules start. The graphics, audio, input and UI systems load their host modules, and the window opens.
7. `OnInit` runs.

Log settings on the command line and in the environment, such as `--log.level=debug`, apply from the first step. See [Settings](settings.md#sources-and-precedence) for the order in which the sources override each other.

### Ending Startup Early

Call `rex::app::RequestShutdown` in `OnConfigure` or `OnAction` to end the program before the window opens. `Init` then returns success, and the host modules and `OnInit` do not run. `LaunchTitle` and `Run` return immediately. If you use a `_MAIN` macro and do work of your own after `Init`, check `rex::app::IsShutdownRequested` first.

### Launching the Game {#launchtitle}

`REX_TITLE_APP` calls `LaunchTitle` after `Init`. It runs these steps:

1. The app calls `CreateTitleFileSystemProvider`. By default, the game files come from the folder, package or disc image in `title.game_root`.
2. The game and its recompiled code load.
3. `OnTitleLaunch` runs in the app, and then in each module that receives [game events](../modules/module-lifecycle.md#game-events).
4. The main thread of the game starts.

If a step fails, the game unloads and `LaunchTitle` returns the error. While a game runs, settings with the restriction [locked in game](settings.md#restriction) cannot change. See [Runtime](../runtime/index.md) for the details of loading a game.

### Unloading the Game {#unloadtitle}

Call `UnloadTitle` to stop the game and keep the program running. All threads of the game stop, then `OnTitleUnload` runs in the modules and in the app, and then the memory of the game is freed. You can call `LaunchTitle` again afterward.

`OnTitleUnload` runs each time a loaded game unloads, including during a restart, at shutdown and after a failed launch.

### Restarting the Game {#restarting-the-game}

Call `rex::app::RequestTitleRestart` to unload the game and launch it again in the same process. It returns false if no game runs, a restart is pending or the program is shutting down. If the new launch fails, the program ends with exit code 1.

## Game Exit {#title-exit}

A game can end on its own. `OnTitleExit` then receives the reason:

| `rex::kernel::TitleExitReason` | Cause |
|---|---|
| `kNormalExit` | The main thread of the game returned. Its other threads run until the game unloads. |
| `kHardExit` | The game returned to the dashboard with `HalReturnToFirmware`. |
| `kTitleDataError` | The game reported that it cannot read its data from the disc. |
| `kBugCheck` | The game stopped with a system error (`KeBugCheck`). |

By default, `TitleApp` prompts the user to restart the game or exit. A program without a window shuts down with an [exit code](../reference/errors.md#title-exits) that depends on the reason.

To return to a launcher of your own instead, override `OnTitleExit`:

```cpp
void MygameApp::OnTitleExit(rex::kernel::TitleExitReason reason) {
  UnloadTitle();
  ShowLauncher();
}
```

The SDK does not call `OnTitleExit` when your program unloads the game itself.

## Shutdown

The program shuts down when the user closes the window, presses Ctrl+C in the terminal or closes the console window on Windows. On Linux and macOS, `SIGTERM` has the same effect. To shut down from code, call one of these functions from `rex/app/app.h`:

| Function | Result |
|---|---|
| `rex::app::RequestShutdown(code)` | The program ends with this exit code. |
| `rex::app::RequestRestart()` | The program ends and starts again as a new process with the same arguments. Pass a list to use other arguments. |
| `rex::app::RequestReload()` | The program starts again in the same process. See [Reload](#reload). |

If the program receives several requests, the first one sets the exit code. In a gamescope session on Linux, `RequestRestart` ends the program but does not start it again. See [Exit Codes](../reference/errors.md#exit-codes) for the codes that the SDK uses.

The program then stops in this order:

1. `OnShutdownBegin` runs. In a `TitleApp`, the game unloads.
2. `OnShutdown` runs if `OnInit` or `OnToolAction` succeeded. Logging and settings work.
3. `OnShutdownEnd` runs.
4. The modules stop, in the reverse of the order in which they started.
5. After `RequestRestart`, the new process starts.

The unload waits for every thread of the game. See [Stopping a Thread](../runtime/kernel.md#stopping-a-thread) if the program does not end.

## Reload {#reload}

A reload shuts the app down and starts it again without ending the process. Use it to apply settings that require a restart or to switch to another [variant](../codegen/variants.md) of the game.

The entry macro destroys the app object and creates a new one with the same command line, so the members of your class start with their initial values. These parts stay the same:

- All settings keep their values. Settings that can change only during startup can change again until `OnInit`.
- The new run continues in the same log file.
- The modules `rexfilesystem`, `rexkernel`, `rexxam` and `rexxbdm` stay loaded, and so do your modules with [`KEEP_ON_RELOAD`](../reference/cmake.md#rexglue_add_module).

Request a reload before the shutdown begins. The program ends without a reload in these cases:

- A startup step or a launch of the game failed, even if your program continued after the failed launch.
- Startup [ended early](#ending-startup-early).
- The run was a [tool run](#tool-runs).
- A shutdown with an exit code other than 0 was requested, including in `OnShutdownBegin`, `OnShutdown` or `OnShutdownEnd`.
- `RequestRestart` was called before the shutdown began.

## Troubleshooting

A `TitleApp` shows startup and launch errors in a message box and writes them to the log. With `ui.driver` set to `none`, no message box appears. An error in a command line action goes to standard error only, and the program ends with exit code 64.

Wrong settings do not stop the startup. The log contains a warning, and the setting keeps its earlier value. See [Invalid Values](settings.md#values-and-errors).

| Error message | Solution |
|---|---|
| `another instance holds '...'` | Close the other copy of the program, or change `app.instance_lock`. |
| `--game_data_root ... does not exist` | Correct the path in `title.game_root`. |
| `the command line gives more than one tool action, ...` | Start the program once for each tool action. |
| `the app declares the tool action '...' and does not handle it` | Override `OnToolAction`. |
| `action '...' shares its name with a command line flag` | Choose another name for the action. The SDK uses this one for an [older option](settings.md#command-line-options). |
| `action '...' is not a valid action name` | Choose a name that follows the [rules for action names](#command-line-actions). |
| `action '...' is declared twice` | Remove one of the entries in `GetActions`. |
| `GetUI is valid from OnConfigure, once the modules connect, until Shutdown, in a program that lists a UI system` | Call `GetUI` in `OnConfigure` or later, not in the constructor, and add `rex::ui` to the [module list](../reference/cmake.md#module-list). The other system functions have the same rules. |
| `the program has no module list, set REQUIRED_MODULES in rexglue_configure_target` | Add the [module list](../reference/cmake.md#module-list) to `rexglue_setup_target` or `rexglue_configure_target`. |
