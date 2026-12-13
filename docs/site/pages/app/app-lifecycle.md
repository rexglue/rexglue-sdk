# App Lifecycle

Every ReXGlue program is a class derived from `rex::app::App`, or from `rex::app::TitleApp` when it runs a game. The app object starts and stops the SDK. This page lists the lifecycle calls of the app, the hooks it calls during them, and the order in which a program starts, runs a game and stops.

## Lifecycle Calls and Hooks

A lifecycle call is a public method of the app that the program calls. A hook is a virtual method that a lifecycle call runs at a fixed point, and that your class overrides to add its own work. Every hook except `OnToolAction` does nothing or returns success by default. The default `OnToolAction` returns an error.

`App` has four lifecycle calls.

- `Init` loads the modules, applies the settings and starts the systems.
- `RunFrame` runs one frame of the UI loop.
- `Run` calls the `OnRun` hook, which by default calls `RunFrame` until a shutdown is requested.
- `Shutdown` stops everything that `Init` started and returns the exit code. It is safe to call after a failed `Init`.

`TitleApp` adds two lifecycle calls for the game.

- `LaunchTitle` loads the game, calls `OnTitleLaunch` and starts it.
- `UnloadTitle` stops the game and frees its memory. A program can launch and unload the game any number of times.

### Hooks

`App` calls these hooks.

| Hook | Runs | Use it to |
|---|---|---|
| `OnRegisterCoreModules` | `Init`, before the modules load | Replace a [core module](modules.md#core-modules) library with a module compiled into the program. |
| `OnModules` | `Init`, before the modules load | Change the list of module libraries above core. |
| `OnRegisterModules` | `Init`, before the modules load | Add modules compiled into the program. |
| `OnConfigure` | `Init`, after the modules connect and before the config file is read | Register your settings classes and set title layer values. |
| `GetActions` | `Init`, before the command line is read | Declare command line actions. |
| `OnAction` | `Init`, once for each action on the command line | Handle an action. |
| `OnToolAction` | `Init`, in place of `OnInit` in a tool run | Do the job of a tool action and return its exit code. |
| `GetRequirements` | `Init`, before the drivers are selected | State which systems the program needs. |
| `GetCrashOptions` | `Init`, before the crash reporter is installed | Set the crash reporter options. |
| `OnInit` | `Init`, last, with the window open | Start your own work, such as adding fonts, styles and UI overlays. |
| `OnRun` | `Run` | Replace the frame loop. |
| `ReportError` | A step fails | Show the error your own way. |
| `OnStop` | `Shutdown`, first | Stop what your class runs and reset what it holds from the game. |
| `OnShutdown` | `Shutdown`, when `OnInit` or `OnToolAction` finished | Stop your own work. Logging and settings work. |
| `OnRelease` | `Shutdown`, after `OnShutdown` | Release what your class created after `Init`. |

`TitleApp` adds these hooks.

| Hook | Runs | Use it to |
|---|---|---|
| `CreateGameSource` | `LaunchTitle`, first | Provide the game files from your own file tree in place of `title.game_root`. |
| `OnTitleLaunch` | `LaunchTitle`, after the game loads and before it starts | Do work that needs the loaded game before its threads start. |
| `OnTitleExit` | The game ends on its own | Replace the restart prompt. |
| `OnTitleUnload` | The game unloads, after its guest threads stop and before its memory is freed | Release what your program holds in guest memory. |

See `App` and `TitleApp` in the API reference for the signatures.

### UI Thread

The UI thread is the thread that calls `App::Init`. It runs the window and its event loop. In a `TitleApp`, every lifecycle call and every hook runs on the UI thread.

- To run code on the UI thread from another thread, call `IUISystem::PostTask`.
- `IUISystem::HasWindow` returns false when the program runs headless, with no window.

### Phases

`App::GetPhase` returns the `AppPhase`, the part of the lifecycle that is running. Only a `TitleApp` enters the three phases of the game.

```mermaid
stateDiagram-v2
    [*] --> kStart : Init
    kStart --> kProviders : settings applied
    kStart --> kShutdown : Shutdown
    kProviders --> kRunning : modules started
    kProviders --> kShutdown : Shutdown
    kRunning --> kTitleLaunch : LaunchTitle
    kTitleLaunch --> kTitleRunning : launched
    kTitleLaunch --> kRunning : launch fails
    kTitleRunning --> kTitleStop : UnloadTitle
    kTitleStop --> kRunning
    kRunning --> kShutdown : Shutdown
    kTitleRunning --> kShutdown : Shutdown
    kShutdown --> [*]
```

| Phase | Meaning |
|---|---|
| `kStart` | `Init` has begun. The modules load and connect, and the settings from the config file, the environment and the command line apply. |
| `kProviders` | The driver modules load, every module inits and the drivers start. |
| `kRunning` | The window, input, audio, UI and UI overlays work, and no game is loaded. |
| `kTitleLaunch` | `LaunchTitle` loads and launches the game, and the drivers attach. |
| `kTitleRunning` | The game runs. |
| `kTitleStop` | `UnloadTitle` stops the game and the drivers detach. The phase then returns to `kRunning`. |
| `kShutdown` | The drivers shut down, the modules unload in reverse order and logging goes last. |

## Entry Macros

An entry macro defines `main`, and `wWinMain` on Windows. It parses the command line, constructs the app with its default constructor and runs the lifecycle calls.

| Macro | Runs |
|---|---|
| `REX_CONSOLE_APP` | `Init`, then `Run` if it succeeded, then `Shutdown`. |
| `REX_TITLE_APP` | `Init`, then `LaunchTitle`, then `Run`, each only if the one before succeeded. Then `Shutdown` in every case. |
| `REX_CONSOLE_APP_MAIN`, `REX_TITLE_APP_MAIN` | Your function, which receives the app and the command line and returns the exit code. |

To run work between lifecycle calls, such as an installer before the launch, use a `_MAIN` macro.

```cpp
int GameMain(Game& game, const rex::CLIArgList& args) {
  if (game.Init(args)) {
    while (game.NeedsInstall() && game.RunFrame()) {
    }
    if (game.LaunchTitle()) {
      game.Run();
    }
  }
  return game.Shutdown();
}
REX_TITLE_APP_MAIN(Game, GameMain)
```

If an exception escapes, the entry macro prints it to standard error and returns 1.

## Startup Order

`REX_TITLE_APP` runs the lifecycle calls in this order and goes to `Shutdown` at the first one that fails.

```mermaid
flowchart TD
    A["Parse the command line"] --> B["Construct the app"]
    B --> C{"Init ok"}
    C -->|no| S["Shutdown"]
    C -->|yes| E{"LaunchTitle ok"}
    E -->|no| S
    E -->|yes| F["Run the UI loop"]
    F --> S
    S --> G["Return the exit code"]
```

See [Exit Codes](../reference/errors.md#exit-codes) for the value that `main` returns.

### Init

`App::Init` runs these steps on the UI thread:

1. The app installs the signal handlers and registers its own settings `app.name`, `app.root`, `app.log_root` and `app.single_instance`. It then applies the `REX_` environment variables and the command line options for the settings that exist so far, such as `log.console` and `log.level`. The log then has the right level while the modules load. Steps 5 and 8 apply the same values again at their [layers](settings.md#layers).
2. Three hooks run, in this order:
   - `OnRegisterCoreModules` replaces a [core module](modules.md#core-modules) library with a code module.
   - `OnModules` changes the list of module libraries above core.
   - `OnRegisterModules` adds code modules.
3. `rex::Init` loads and connects the core modules in the first run, then the other modules. Each module registers its settings and log categories. On Windows, the first run raises the timer resolution to 1 ms.
4. The app sets `app.name` and `app.root` at the [title layer](settings.md#layers), then calls `OnConfigure`.
5. The app calls `GetActions` and reads the command line.
6. `OnAction` runs once for each action given on the command line.
7. If the config file exists, the app loads it.
8. The app applies the `REX_` environment variables.
9. If `app.single_instance` is not empty, the app takes the instance lock of that name.
10. The app opens the log file, unless a run before a [reload](#reload) opened it.
11. The app installs the crash reporter with the options from `GetCrashOptions`.
12. The app calls `GetRequirements` and collects the driver modules that the driver settings select.
13. `rex::Init` loads the driver modules, starts the profiler if `perf.profiler` is set, and inits every module. Each system starts its drivers.
14. The app freezes the `kInitOnly` settings.
15. `OnInit` runs. The systems run and the window is open.
16. The app reports each setting name that a source set and that no settings class declares.

A program that calls `rex::Init` without `App` gets none of steps 4 to 12. `App` runs them inside the `select_plugins` callback of `rex::Init`, after the modules connect and before they init (see [Modules and Interfaces](modules.md#lifecycle)).

`App::GetCommandLine` returns the `CLIArgList` that `Init` received, with its options and positional arguments. It works from the start of `Init`, so `OnConfigure` can read a named option with `GetCommandLine().Get("name")`, and it stays valid until the app is destroyed. Before `Init` it fails a check. `GetArgs` returns only the positional arguments that the framework did not consume.

The system getters such as `GetUI` work from `OnConfigure` until `Shutdown`. A value that `OnConfigure` sets goes to the [title layer](settings.md#layers), so the config file, the environment and the command line override it. See [Sources and Precedence](settings.md#sources-and-precedence).

#### Ending Init Early

`OnConfigure` and `OnAction` can request a shutdown or a restart, for example for a `--version` action. `Init` then stops after step 10:

- The config file, the environment and the instance lock apply as usual, and a held instance lock is an error.
- The log file is open and holds what `OnConfigure` and `OnAction` logged.
- No driver module loads and `OnInit` does not run.
- `Init` returns success and logs no error. `Shutdown` starts the new process when a restart was requested.

If your code calls `Init` itself, call `rex::app::IsShutdownRequested` after it returns. True means that `Init` stopped early. A request made in `OnInit` or later does not affect `Init`.

#### Failures

A failed step calls `ReportError`, which logs the error, and `App::Init` returns the error. `TitleApp` shows the error in a message box unless the program runs headless.

A command line error shows no message box. The app prints `command line action failed:` and the error to standard error, and `Shutdown` returns 64, the [exit code](../reference/errors.md#exit-codes) for a command line error. This applies when:

- `GetActions` returns an invalid action
- `OnAction` returns an error
- the command line gives more than one tool action

| Step | Fails when |
|---|---|
| 3, 13 | A module fails to load, connect or init. A driver module that fails to load only logs a warning, but a system that needs it then fails to init. |
| 4, 6, 15 | `OnConfigure`, `OnAction` or `OnInit` returns an error. |
| 5 | `GetActions` returns an action with an invalid name, a duplicate name or the name of an older option. An option that is not a setting name, an action or one of the [older options](settings.md#command-line), and a refused value, log a warning and are skipped. |
| 9 | Another running copy holds the instance lock. `Shutdown` then returns 75. |
| 11 | The crash reporter cannot be installed. |
| 13 | A system that the app requires has no driver. A `TitleApp` fails when `gpu.driver`, `apu.driver`, `ui.driver` or `hid.drivers` is `none`. |

A wrong setting from the user never fails a step. A config file that does not parse, a refused value and an unknown name or option each log a warning, and the setting keeps its earlier value. See [Values and Errors](settings.md#values-and-errors). An environment variable for an unknown name is never read.

See [Selecting Drivers](modules.md#selecting-drivers) for the driver settings.

### Tool Runs

A tool action is a command line action that does one job and exits, with no window, no driver and no game. Declare it in `GetActions` with `REX_CLI_TOOL_ACTION` and handle it in `OnToolAction`.

```cpp
static constexpr std::array<rex::CLIAction, 2> kActions = {
    REX_CLI_TOOL_ACTION(lua-docs, "Writes the Lua API reference to a folder."),
    REX_CLI_TOOL_ACTION(prepare-content, "Prepares the game content.",
                        rex::CLIToolOption::kInstanceLock, rex::CLIToolOption::kLogFile)};
```

A command line with a tool action starts a tool run. `Init` runs the same steps as for a game, with these differences:

| Step | Game run | Tool run |
|---|---|---|
| After 1 | | The app finds the tool action. More than one on the command line fails `Init` before `OnConfigure`. |
| 6 | `OnAction` runs for each action. | `OnAction` runs for the other actions, not for the tool action. |
| 9 | Takes the instance lock when `app.single_instance` is set. | Takes it only when the action declares `CLIToolOption::kInstanceLock`. |
| 10 | Opens the log file. | Opens it only when the action declares `CLIToolOption::kLogFile`. |
| 12 and 13 | Load the driver modules that the settings select. | Load no driver module, whatever `GetRequirements` returns. |
| 15 | `OnInit` runs. | `OnToolAction` runs with the action and the text given with it. |

From the moment the app finds the tool action:

- `IsHeadlessRequested` returns true, so no message box and no crash dialog appear. Log lines at warn and above go to standard error.
- `log.console` is locked off, and `log.file` too unless the action declares `CLIToolOption::kLogFile`. A title layer write to either in `OnConfigure` returns an error, and a settings save does not write them.
- `FindToolAction` returns the action until the app is destroyed. In a game run it returns null.

The modules run during `OnToolAction`, so `REX_INTERFACE` finds interfaces such as `IFileSystemFactory`.

A shutdown requested in `OnConfigure` or `OnAction` ends `Init` early as in a game run, and `OnToolAction` does not run.

A tool run warns about each unknown setting name before `OnToolAction` runs. A name that becomes unknown while `OnToolAction` runs is reported after it, and only when it returns 0. Register the settings of a tool in `OnConfigure`.

When `OnToolAction` returns an exit code, the app requests a shutdown with it and `Init` returns Ok. `Run` and `LaunchTitle` then return immediately, and `Shutdown` returns the code. When it returns an error, the app reports it once to standard error, `Init` returns the error and `Shutdown` returns 1. The default `OnToolAction` returns an error that states the app declares the tool action and does not handle it.

`OnShutdown` runs after a successful `OnToolAction`, so it can read `FindToolAction`.

### LaunchTitle

`TitleApp::LaunchTitle` returns success and loads nothing when a shutdown was requested. Otherwise it runs these steps:

1. The app calls `CreateGameSource`. The default returns no file tree, and the game files then come from `title.game_root`, which can be a folder, a package file or a disc image file. The launch fails when that setting is empty or the path does not exist. When the hook returns a file tree, the app does not read `title.game_root`.
2. The app calls `TitleRuntime::Load`. `Load` lays the sources of `TitleRuntime::SetVFSOverlays` and the path of `title.game_vfs_overlay` over `game:` as VFS overlays. On the first `Load`, the selector that the `TitleApp` constructor set adds the recompiled module of the app to the module group, after the system libraries, and the module connects and inits. A restart reuses it.
3. The app registers the exit callback, which posts `TitleApp::OnTitleExit` to the UI thread.
4. The app calls `OnTitleLaunch`. If the hook returns an error, the game unloads and the launch fails.
5. The app calls `TitleRuntime::Launch`. Inside it, the modules that serve `ITitleEvents` receive `OnTitleLaunch` (see [Title Events](modules.md#title-events)).

From step 5 until the game unloads, a write to a `kLockedInGame` setting such as `title.game_root` fails. See [Runtime Lifecycle](../runtime/lifecycle.md) for what `Load` and `Launch` do.

### UnloadTitle

`TitleApp::UnloadTitle` calls `TitleRuntime::Unload`. When every guest thread has stopped, the modules that serve `ITitleEvents` receive `OnTitleUnload` (see [Title Events](modules.md#title-events)). The app then calls its `OnTitleUnload` hook with the runtime. Guest memory is mapped and the services of the runtime work inside the hook. `DetachTitle` of the recompiled module runs after the hook returns. The drivers detach and guest memory is freed after that.

`OnTitleUnload` runs each time a loaded game unloads. That covers `UnloadTitle`, a restart, `Shutdown`, and a launch that fails after the game loaded. It runs on the thread that unloads, the UI thread in each of these cases. `REX_RUNTIME()` returns the runtime inside the hook, and null from `DetachTitle` on. A call to `UnloadTitle` from inside the hook does nothing.

See [Unload](../runtime/lifecycle.md#unload) for every step of an unload.

### Restarting the Game {#restarting-the-game}

`rex::app::RequestTitleRestart()` from `rex/app/app.h` unloads the game and launches it again on the UI thread, and the process keeps running. It works from any thread, such as a game thread that runs a settings menu. Requests that arrive before the restart runs make one restart. It returns false and does nothing when no game is launched, a restart is queued or a shutdown was requested. If the new launch fails, the app requests a shutdown with exit code 1.

## Title Exit

A game can end on its own. The runtime then reports one of these `kernel::TitleExitReason` values.

| Reason | Name | Cause |
|---|---|---|
| `kNormalExit` | `normal_exit` | The main thread of the game returns. The other guest threads run until the game unloads. |
| `kHardExit` | `hard_exit` | The game calls `HalReturnToFirmware`. |
| `kTitleDataError` | `title_data_error` | XAM reports that data of the game could not be read from the disc. |
| `kBugCheck` | `bug_check` | The game calls `KeBugCheck` or `KeBugCheckEx`. |

`kernel::GetTitleExitReasonName` returns the name for a log line, and `unknown` for a value outside the enum.

The last three stop every guest thread immediately. In every case `TitleApp::OnTitleExit` runs on the UI thread. It does not run when the program itself unloads the game with `UnloadTitle` or `Shutdown`.

The default `OnTitleExit` requests a shutdown when a shutdown was requested before or no window is open. The exit code then comes from the reason (see [Title Exits](../reference/errors.md#title-exits)). With a window, it shows a prompt with the buttons Restart and Exit. Exit requests a shutdown with exit code 0. Closing the prompt changes nothing. If Restart fails to launch the game, the app requests a shutdown with exit code 1.

```mermaid
flowchart TD
    A["Game exits"] --> B["OnTitleExit"]
    B --> C{"Shutdown requested"}
    C -->|yes| R["Shut down, reason code"]
    C -->|no| W{"Window open"}
    W -->|no| R
    W -->|yes| E["Prompt Restart or Exit"]
    E -->|Exit| D["Shut down, code 0"]
    E -->|Closed| N["No change"]
    E -->|Restart| F["Unload and launch"]
    F -->|fails| X["Shut down, code 1"]
```

To return to your own launcher in place of the prompt, override `OnTitleExit`, unload the game and show the launcher. The app is then back in the `kRunning` phase and can call `LaunchTitle` again. In this example `ShowLauncher` is a method of your own class.

```cpp
void Game::OnTitleExit(rex::kernel::TitleExitReason reason) {
  UnloadTitle();
  ShowLauncher();
}
```

## Shutdown

A shutdown has two parts. A request makes `Run` return, and the program then calls `App::Shutdown`. The entry macros make that call. These requests exist:

- `rex::app::RequestShutdown` requests a shutdown with an exit code. It works from any thread.
- `rex::app::RequestRestart` requests a shutdown with code 0, then starts the process again with the given arguments or the original ones. Under gamescope on Linux the process does not start again.
- `rex::app::RequestReload` requests a shutdown with code 0, then a new run of the program in the same process. See [Reload](#reload).
- Closing the window requests a shutdown with exit code 0.
- Ctrl+C, Ctrl+Break and closing the console window on Windows, and SIGINT and SIGTERM on Linux and macOS, request a shutdown with exit code 0.

### Teardown Order

`App::Shutdown` runs these steps:

1. The app accepts or refuses a requested [reload](#reload).
2. `OnStop` runs. `TitleApp::OnStop` ends the frame loop, cancels open prompts and calls `TitleRuntime::Unload`. Override `OnStop` to reset what your class holds from the game, such as a cached guest memory pointer. Call `TitleApp::OnStop()` first in the override. The guest threads are then stopped and guest memory is freed when the rest of the override runs. Code that reads guest memory one last time belongs in `OnTitleUnload`. That hook runs inside `TitleApp::OnStop()`.
3. The unload waits for every guest thread to stop. See [Stopping a Thread](../runtime/kernel.md#stopping-a-thread).
4. If `OnInit` or `OnToolAction` finished, `OnShutdown` runs. Logging and settings work here.
5. `OnRelease` runs. `TitleApp::OnRelease` shuts down COM on Windows.
6. The app removes its settings, releases the instance lock and calls `rex::Stop`. `rex::Stop` shuts down and disconnects the modules. For a [reload](#reload), it calls `rex::UnloadToCore` in place of `rex::Stop`. `rex::UnloadToCore` shuts down and disconnects only the modules above core. Both calls first unload a loaded game (see [Title Events](modules.md#title-events)).
7. If a restart was requested and no reload runs, the app starts the new process.
8. The app flushes the log and removes the signal handlers.

`Shutdown` returns the exit code of the process (see [Exit Codes](../reference/errors.md#exit-codes)). The `App` destructor then calls `rex::Shutdown`, which unloads the module libraries and resets the settings and the logger. After a reload, the destructor skips it, and the entry macro calls `rex::Shutdown` when the last run ends.

### Reload {#reload}

`rex::app::RequestReload()` from `rex/app/app.h` ends the run and starts the program again in the same process. It works from any thread, in a program whose entry point comes from `REX_CONSOLE_APP`, `REX_CONSOLE_APP_MAIN` or `REX_TITLE_APP`.

`App::Shutdown` stops every module above the core modules. The entry macro then destroys the app, constructs a new one and runs it with the same command line. The `Init` of the new app closes the libraries of the stopped modules and loads them again. Objects that the members of the old app hold from these libraries, such as a dialog, are destroyed before their libraries close. Across a reload:

- The [core modules](modules.md#core-modules) stay loaded, connected and initialized.
- Every setting keeps its value, including values set at the runtime layer. The `kInitOnly` settings can change again until the new run freezes them.
- The log file stays open, and the new run writes to the same file.
- The getters of the old app, such as `GetUI`, fail a check. The new app gets the systems of the new run.
- The new run selects its [variant](../codegen/variants.md) again. A `Load` in the new run can load another variant.

`App::Shutdown` accepts or refuses the reload before `OnStop` runs. It refuses the reload, and the process ends with its exit code, when one of these happened before `Shutdown`:

- `RequestRestart` was called.
- A shutdown with a code other than 0 was requested.
- `Init` failed or [ended early](#ending-init-early), or the run was a [tool run](#tool-runs).

What happens during `Shutdown` can cancel an accepted reload and cannot request a new one:

- A `RequestReload` that arrives during or after `Shutdown`, for example from `OnStop` or from the `Shutdown` of a module, starts no new run.
- A step that fails, or a `RequestShutdown` with a code other than 0, during `OnStop`, `OnShutdown` or `OnRelease` cancels an accepted reload. The process ends with that code.
- A `RequestRestart` made after `Shutdown` accepted the reload starts no new process when the reload runs.

## Lifetimes

Code that keeps a pointer to one of these objects must stop using it at the point the table gives. After that point the pointer is invalid.

| Object | Valid until |
|---|---|
| The `IDriverContext` passed to `IDriver::Initialize`, or the `IInterfaceFactory` passed to `IModule::Connect` | The matching `Shutdown` or `Disconnect` returns. |
| Guest memory of the game | `TitleRuntime::Unload` |
| The process logger from `REX_LOGGER()` | The process ends. |
