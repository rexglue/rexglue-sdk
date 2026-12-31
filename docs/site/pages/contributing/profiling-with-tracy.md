# Profiling with Tracy

[Tracy](https://github.com/wolfpld/tracy) is a profiler that shows the work of a program on a timeline. The SDK sends it the activity of each thread and of the GPU. You can use it to find out what a frame spends its time on, and if the CPU or the GPU limits the frame rate.

## Requirements

- Your program and the SDK in the RelWithDebInfo configuration. A Release build does not support Tracy, and the CPU times of a Debug build do not show the real speed.
- [Tracy 0.13.1](https://github.com/wolfpld/tracy/releases/tag/v0.13.1). Other versions may not be able to connect.

If you build the SDK yourself, keep the CMake option `REXGLUE_ENABLE_TRACY` on, which is the default.

## Create a Recording

1. Start the program with the profiler turned on:

    ```
    mygame --perf.profiler=true
    ```

2. Go to the scene that you want to measure.
3. Open the Tracy profiler and connect to `127.0.0.1`. The recording starts when you connect.
4. Wait 10 to 20 seconds, then disconnect.
5. Save the recording in the profiler.

You can connect again while the program runs to create another recording.

## Find the Limit

Look at the `GPU Commands` thread first. This thread reads the graphics commands of the game and sends work to the GPU. Its zones show what it waits for:

| Zone | Meaning when it takes long in every frame |
|---|---|
| `Wait for the GPU` | The GPU limits the frame rate. Continue with [GPU Zones](#gpu-zones). |
| `Wait for guest commands` | The game sends no work. Its own threads or a frame rate limit set the pace. |
| `Wait for register or memory` | The game makes the GPU wait for a value that a CPU thread or another command writes. |

If the thread rarely waits, the CPU work for graphics limits the frame rate. Zones such as `Texture load`, `Pipeline creation` and `Shader translation` show which work it is.

See [Threads](../appendix/thread-list.md) for the other threads.

## Plots

Each plot has one value for each frame of the game:

| Plot | Meaning |
|---|---|
| `GPU busy time (ms)` | Time that the GPU worked on the graphics of the game, without the work to show them in the window |
| `Draws` | Draws sent to the GPU |
| `Render target changes` | Changes of the render targets between draws. The value is 0 when the module emulates EDRAM in the pixel shader. |
| `Texture loads` | Textures loaded from guest memory |
| `Bytes uploaded` | Bytes of guest memory uploaded to the GPU |
| `Pipelines created` | Draws that needed a new pipeline |
| `Submissions` | Submissions to the GPU queue |

The GPU busy time arrives a few frames late. Compare averages over many frames, not single frames.

## GPU Zones

The `GPU emulation` row shows the work of the GPU for the game:

| Zone | Work |
|---|---|
| `Submission` | All work of one submission |
| `Draws` | Consecutive draws to the same render targets |
| `Render target transfers` | Copies between render targets that share the same [EDRAM](../reference/glossary.md#edram), and clears of render targets by a resolve |
| `EDRAM dump` | Copies from render targets to the EDRAM buffer |
| `Resolve` | A copy from EDRAM to guest memory |
| `Direct resolve` | A copy from a render target to guest memory without an EDRAM dump |
| `Texture load` | Conversion of a texture from guest memory |
| `Shared memory upload` | Copies of guest memory to the GPU |
| `Gamma and FXAA` | Gamma correction and anti-aliasing of the finished frame. The zone `FXAA` inside it shows the anti-aliasing alone. |

With the [XD3D renderer](../devices/xd3d.md), the `XD3D renderer` row shows this work instead:

| Zone | Work |
|---|---|
| `Command list` | All work of one command list |
| `Resolve copy` | A copy from a render target to a texture |
| `Copy pass` | A copy to a texture that needs a draw, such as one from a multisample render target |
| `Full screen pass` | An effect of `DrawManager::DrawFullscreenPass` |
| `Texture upload` | Copies of guest memory to a texture |
| Name of an event | The commands between `RenderDevice::BeginGPUEvent` and `EndGPUEvent` |

With a Xenos graphics module, the `Presentation` row shows the work for the window. `Guest output` draws the picture of the game, and `UI drawing` draws the overlays.

Single draws have no zones. A `Draws` zone includes the texture loads and uploads that its draws need. Sort the statistics by self time to separate them.

## Frames

The default frame set of Tracy contains the frames of the game. The frame set `Presented frame` contains the frames that the window shows. The two differ when the game runs at a different rate than the window.

## Troubleshooting

| Problem | Solution |
|---|---|
| The profiler does not find the program. | Check that the program is not a Release build and that you started it with `--perf.profiler=true`. You cannot turn the profiler on while the program runs. |
| The profiler reports a different protocol version. | Use Tracy 0.13.1. |
| The recording has no GPU zones. | Search the log for a warning that starts with `No timestamp queries for`. The GPU driver of the system then provides no timestamps. |
| The program runs slower than usual. | Tracy changes the frame times. To compare two builds, use the [performance counters](running-benchmarks.md#measure-a-title-end-to-end) without Tracy. |
