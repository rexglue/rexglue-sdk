# Threads

A program built with the SDK runs the game, the graphics and the audio on separate threads. Use this page to identify a thread in a debugger or a profiler by its name.

The name that you see can differ from the name in the tables:

- The threads that can run code of the game, except `GPU VSync`, have their handle in parentheses after the name, such as `Main XThread (<handle>)`. The [Tracy profiler](../contributing/profiling-with-tracy.md) shows `GPU Commands` without it.
- On Linux and Android, a thread name has at most 15 characters. Longer names are cut, such as `Vulkan Pipeline`. The threads `rex::platform::TimerQueue` and `Shutdown Signals` show the name of the thread that started them instead.
- On macOS, the names with a handle are cut to 15 characters. `Vulkan Pipelines`, `Vulkan Storage writer` and `Shader Translation` have no name.

The code of the game runs on `Main XThread`, on the `XThread` threads and on `Audio Worker`. The graphics interrupt callback of the game runs on `GPU VSync` and `GPU Commands`, and its deferred procedure calls run on `Kernel Dispatch`.

## Program Threads

| Thread | Purpose | Lifetime |
|---|---|---|
| UI thread, which has no name | Runs the window and the functions of your app class, such as `OnInit`. It is the thread that calls `App::Init`, usually the main thread. See [App Lifecycle](../app/app-lifecycle.md#ui-thread). | The whole program |
| `rex::platform::TimerQueue` | Runs the timers of the game. | From the first timer until the program shuts down |
| Log thread, which has no name | Writes the log to disk at the interval in `log.flush_interval`. | While the log file is open |
| `Shutdown Signals` | Handles SIGINT and SIGTERM on Linux, macOS and Android. | From `App::Init` to `App::Shutdown` |

On Windows, the system creates a thread when the user presses Ctrl+C or closes the console window.

## Game Threads

| Thread | Purpose | Lifetime |
|---|---|---|
| `Main XThread` | Runs the game from its start address. | While the game runs |
| `XThread` and a hexadecimal ID, such as `XThread000A` | Runs a thread that the game creates. If the game names the thread, it shows that name. See [Kernel Services](../runtime/kernel.md). | Until the thread exits or the game unloads |
| `Title Monitor` | Waits for the main thread of the game and reports its exit. | While the game runs |
| `Kernel Dispatch` | Completes asynchronous kernel operations and runs deferred procedure calls. | While the game is loaded |
| `Kernel Prompts` | Shows the message boxes, keyboards and other system UI that the game opens without waiting for the result. | From the first of these calls until the game unloads |
| Socket threads, which have no name | Wait for data when the game starts an asynchronous receive on a socket. | Until the data arrives or the game cancels the receive |

## Graphics Threads

| Thread | Purpose | Lifetime |
|---|---|---|
| Present thread, which has no name | Shows the frames in the window and draws the overlays. | While a graphics module is active |
| `GPU VSync` | Raises the vertical blank interrupt of the console at the rate that `gpu.vblank_rate` sets. | While the game runs |
| `GPU Commands` | Reads the graphics commands of the game and sends work to the GPU. | While the game runs with a Xenos graphics module |
| `D3D12 Pipelines`, `Vulkan Pipelines` | Create graphics pipelines in the background. The settings `gpu.d3d12.pipeline_creation_threads` and `gpu.vulkan.pipeline_creation_threads` set the number of threads. | While the game runs |
| `xd3d pipelines` | Create graphics pipelines in the background. | While the game runs with the `rexgpu-xd3d` module |
| `xd3d pipeline files` | Writes the list of graphics pipelines to the cache folder. | While the game runs with the `rexgpu-xd3d` module |
| `Shader Translation` | Translates the [saved shaders](../filesystem/filesystem.md#saved-shaders-and-pipelines) of the game. | While the game loads |
| `D3D12 Storage writer`, `Vulkan Storage writer` | Write shaders and pipelines to the cache folder. | While the files are open |
| `DXGI UI Tick` | Waits for each refresh of the display, so that the overlays are drawn once for each refresh. Exists on Windows only. | While a graphics module is active |

## Audio and Input Threads

| Thread | Purpose | Lifetime |
|---|---|---|
| `Audio Worker` | Calls the audio callbacks of the game. | While the game runs |
| `XMA Decoder` | Decodes XMA audio. | While the game runs |
| Mix thread, which has no name | Reopens a lost audio device, and mixes the audio while no device is open. | While the audio system runs |
| XInput thread, which has no name | Checks which gamepads are connected. Exists only with the XInput module. | While the module runs |
