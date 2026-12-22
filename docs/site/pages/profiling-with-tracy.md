# Profiling with Tracy

[Tracy](https://github.com/wolfpld/tracy) is a profiler with a timeline. This page shows how to record a running title with it, and how to find out if the CPU or the GPU limits the frame rate.

## What You Need

- A Debug or RelWithDebInfo build of the program and the SDK. Use RelWithDebInfo, because the CPU times of a Debug build do not reflect the speed of the program. A Release build has no Tracy.
- An SDK built with `REXGLUE_ENABLE_TRACY`, which is on by default.
- The Tracy profiler 0.13.1 from the [Tracy releases](https://github.com/wolfpld/tracy/releases/tag/v0.13.1). Another version can refuse the connection.

## Record a Title

1. Start the program with `--perf.profiler=true` and your usual arguments.
2. Go to the scene you want to measure.
3. Open the Tracy profiler and connect to `127.0.0.1`. The recording starts with the connection.
4. Record 10 to 20 seconds of the scene, then disconnect.
5. Save the recording from the profiler.

You can disconnect and connect again while the title runs.

## Read the Recording

Start with the plots, then look at the thread of the command processor, then at the GPU.

### Plots

Each plot has one value for each frame of the title.

| Plot | Meaning |
| --- | --- |
| `GPU busy time (ms)` | Milliseconds the GPU worked on the emulated graphics, without the presentation to the window |
| `Draws` | Draws issued to the GPU |
| `Render target changes` | Changes of the host render targets between draws. The value is 0 on the render paths that use pixel shader interlock |
| `Texture loads` | Textures loaded from guest memory |
| `Bytes uploaded` | Bytes of guest memory uploaded to the GPU copy of guest memory |
| `Pipelines created` | Draws that found no pipeline and set one up |
| `Submissions` | Submissions to the GPU queue |

`GPU busy time (ms)` lags by some frames, because the times of a submission arrive after the GPU has completed it. Compare it as an average over many frames, never frame by frame.

### The GPU Commands Thread

The `GPU Commands` thread runs the command processor. Three zones show what it waits for:

- `Wait for guest commands` is time in which the title has sent no work.
- `Wait for the GPU` is time in which the GPU has not completed earlier work. Long waits in every frame show that the GPU limits the frame rate.
- `Wait for register or memory` is time in which a command of the title waits for a value.

The rest of the time is work of the CPU for the graphics. Zones such as `Texture load`, `Pipeline creation` and `Shader translation` show which work it is.

### GPU Zones

The `GPU emulation` row shows the work of the GPU for the title.

| Zone | Work |
| --- | --- |
| `Submission` | All work of one submission |
| `Draws` | Consecutive draws to the same render targets |
| `Render target transfers` | Copies between host render targets that share [EDRAM](reference/glossary.md#edram), and clears by a resolve |
| `EDRAM dump` | Host render targets written to the EDRAM buffer |
| `Resolve` | A copy from EDRAM to guest memory |
| `Direct resolve` | A resolve that reads the host render target without an EDRAM dump |
| `Texture load` | A texture converted from guest memory |
| `Shared memory upload` | Guest memory copied to the GPU |
| `Gamma and FXAA` | The gamma ramp and the anti-aliasing of the finished frame |

The `Presentation` row shows the work for the window, with `Guest output` for the picture of the title and `UI drawing` for the overlays.

A single draw has no zone. A texture load or an upload that a draw needs is inside the `Draws` zone. Sort the zone statistics by self time to separate them.

### Frames

The default frame set holds the frames of the title. The frame set `Presented frame` holds the frames shown in the window. The two differ when the title runs at another rate than the window.

## Troubleshooting

| Problem | Solution |
| --- | --- |
| The profiler finds no program | Check that the build is not a Release build and that `--perf.profiler=true` is on the command line. The setting has no effect after the start. |
| The profiler refuses the connection because of the protocol version | Use the Tracy profiler 0.13.1. |
| The recording has CPU zones but no GPU zones | Look for a warning in the log that starts with `No timestamp queries for`. The graphics driver then has no usable timestamps. |

A running Tracy changes the frame times. To compare two builds, use the [counters CSV](running-benchmarks.md#measure-a-title-end-to-end) with the profiler off.
