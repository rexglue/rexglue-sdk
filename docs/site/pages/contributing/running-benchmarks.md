# Running the Benchmarks

The SDK contains benchmarks that measure the speed of its own functions. In this guide, you run them on your computer and get a CSV file with the results. You can then compare two versions of the SDK, or send the file to the person who requested it.

To measure a running game instead, see [Measuring a Game](#measure-a-title-end-to-end).

## Requirements

You need the source of the SDK with its submodules and the tools from [Getting Started](../getting-started.md#install-the-tools). You do not need to build the SDK first.

## Prepare the Computer

Other work on the computer changes the results. Before you start:

- Close other programs, and pause downloads and updates.
- Connect a laptop to power and select the high performance power mode.
- Do not use the computer until the run ends.

## Run the Benchmarks

Open the shell that you use to build the SDK. On Windows, this is the x64 Developer PowerShell. Run these commands in the folder of the SDK source:

=== "Windows"

    ```
    cmake --preset win-amd64
    cmake --build out/build/win-amd64 --config Release --target rextest_benchmark_all
    ```

=== "Linux"

    ```
    cmake --preset linux-amd64
    cmake --build out/build/linux-amd64 --config Release --target rextest_benchmark_all
    ```

    On ARM64, use `linux-arm64` in place of `linux-amd64`.

=== "macOS"

    ```
    cmake --preset mac-arm64
    cmake --build out/build/mac-arm64 --config Release --target rextest_benchmark_all
    ```

    On an Intel Mac, use `mac-amd64` in place of `mac-arm64`.

Always use `--config Release`. The results of a Debug build do not show the speed of the SDK.

The first run takes about 15 to 25 minutes on a computer with six cores, because it builds the SDK. Later runs skip most of the build. At the end, the command prints the path of the CSV file and the number of rows:

```
-- csv: <build folder>/rextest/rextest-benchmark-3f9a1c2-Release-20261121T180500Z.csv
-- rows: <number of benchmarks>
```

The file name contains the commit, the configuration and the time of the run in UTC. Each run creates new files. An `.xml` file with the same name contains the complete results of the test framework, Catch2.

The CSV file contains no computer name, user name or folder path.

## Select Benchmarks

Set `REXTEST_BENCHMARK_FILTER` when you configure to run only some of the benchmarks:

```
cmake --preset win-amd64 -DREXTEST_BENCHMARK_FILTER="[gpu][benchmark]"
```

| Filter | Benchmarks |
|---|---|
| `[benchmark]` | All benchmarks. This is the default. |
| `[base][benchmark]` | Settings, logging, clocks, memory allocation and module lookup |
| `[kernel][benchmark]` | Waits, locks, handles, events and memory of the emulated kernel |
| `[gpu][benchmark]` | The parts of the graphics modules that run on the CPU, such as shader translation and texture requests. They need no GPU. |

To see the name and tags of each benchmark, run the test program from the folder `out/<preset>/Release`:

```
./unit_tests "[benchmark]" --list-tests
```

You can use a name from this list as the filter. A filter that matches no benchmark makes the run fail.

The benchmark of the [XD3D renderer](../devices/xd3d.md) needs a graphics device and is in another test program. Run it from the same folder:

```
./cross_module_tests "[benchmark]"
```

These variables change how the benchmarks run:

| Variable | Default | Purpose |
|---|---|---|
| `REXTEST_BENCHMARK_SAMPLES` | `100` | The number of samples for each benchmark |
| `REXTEST_BENCHMARK_WARMUP_MS` | `100` | The time in milliseconds that each benchmark runs before the first sample. Keep it at or below 150, because the fastest benchmarks fail with a longer time. |
| `REXTEST_BENCHMARK_HIGH_PRIORITY` | `ON` | Runs the benchmarks with high priority on Windows. |

## Read the Results

The CSV file has one row for each benchmark. Compare the mean times of two files that were created on the same computer with the same options.

Most groups of benchmarks contain a baseline, which measures an empty call. If the baseline differs between two runs, the computer was busy and you need to repeat them. The multithreaded shader translation benchmarks use one thread less than the computer has logical cores, so do not compare their results between computers.

| Column | Meaning |
|---|---|
| `schema` | Version of the column layout, which is 2 |
| `test_case` | Name of the group of benchmarks |
| `benchmark` | Name of the benchmark |
| `samples` | Number of samples |
| `iterations` | Number of calls in each sample |
| `mean_ns` | Mean time of one call in nanoseconds |
| `mean_low_ns`, `mean_high_ns` | Confidence interval of the mean in nanoseconds |
| `std_dev_ns` | Standard deviation in nanoseconds |
| `outlier_variance` | Share of the variance that comes from outliers, from 0 to 1 |
| `outliers_low_severe`, `outliers_high_severe` | Number of samples far below or far above the others |
| `config` | Build configuration |
| `commit` | Short commit hash, or empty outside a Git checkout |
| `sdk_version` | Version of the SDK |
| `compiler` | Name and version of the compiler |
| `os`, `os_version`, `arch` | Operating system, its version and its processor architecture |
| `cpu` | Name of the processor, or `unknown` |
| `logical_cores` | Number of logical cores |
| `memory_mb` | Installed memory in megabytes |
| `run_utc` | Start time of the run in UTC |

Each row repeats the columns about the computer, so you can combine the files of several computers in one table.

## Measuring a Game {#measure-a-title-end-to-end}

The benchmarks measure single functions. To measure the effect of a change on a game, run your program on the same scene before and after the change and write its performance counters to a file.

1. Build the program and the SDK in the RelWithDebInfo configuration. A Release build has no counters. It ignores the options in the next step that start with `perf.` and writes a warning to the log.
2. Start the program with these options, and use a different file for each run:

    ```
    mygame --gpu.vsync=false --gpu.vblank_rate=1000 --gpu.frame_limit=0 --perf.counters_csv=run1/counters.csv --perf.exit_after_seconds=60
    ```

The program ends 60 seconds after the first frame. These settings control the measurement:

| Setting | Purpose |
|---|---|
| `perf.counters_csv` | Selects the file for the counters. |
| `perf.exit_after_seconds` | Ends the program after a number of seconds. |
| `perf.exit_after_frames` | Ends the program after a number of frames. If you set both limits, the program ends when both are reached. |
| `perf.gpu_timing` | Measures how long the GPU works on each frame. |

See [Settings](../app/settings.md) for their values. For results that you can compare:

- Use the same computer, GPU driver and settings for every run.
- Do not run the [Tracy profiler](profiling-with-tracy.md) at the same time, because it changes the frame times.
- Measure the speed of the SDK itself with the benchmarks, because the counters cost time.

### Counters CSV {#counters-csv}

The file has one row for each frame. The first column is `frame_index`, which starts at 0. The other columns are the [counters](#counters). The columns are fixed at the first frame, and the log lists any counter that a module adds later.

The frame that reaches the limit is the last row. Without a limit, the program closes the file when it exits.

If you [reload](../app/app-lifecycle.md#reload) the app, it continues with the same file and the limits start again. If a limit has closed the file, the app writes no more rows after a reload.

### Run Info

The program writes a second file next to the CSV file, such as `counters.csv.info`. Use it to check that two runs had the same setup. It is a CSV file with the columns `key` and `value`:

| Key | Value |
|---|---|
| `schema` | Version of the file layout, which is 1 |
| `build` | Version, platform, configuration and configure time of the SDK |
| `start_utc` | Start time of the measurement in UTC |
| `gauges` | Names of the counters that are gauges, separated by semicolons |
| Keys of the modules | Information such as the GPU, the version of its driver and the size of the window |
| `setting.<name>` | Value of each setting that differs from its default |

The value of a path or free text setting appears as `<set>`, so the file contains no folder path, computer name or user name.

## Counters

Most counters start at zero in each frame. A gauge keeps its value from one frame to the next. The available counters depend on the modules that the program loads.

### Frame Counters

| Counter | Meaning |
|---|---|
| `frame_time_us` | Microseconds between the ends of the last two frames of the game. The first row contains 0. |
| `fps` | Frames per second for this frame time, as a whole number |

These values refer to the frames that the game completes, not to the frames that the window shows.

### Graphics Counters

The Xenos graphics modules provide these counters. A counter for one graphics API is 0 with the other.

| Counter | API | Meaning |
|---|---|---|
| `draw_calls` | Both | Draws sent to the GPU |
| `vertices_processed` | Both | Vertices of all draws |
| `command_buffer_stalls` | Both | Waits for the GPU to complete a submission |
| `gpu_submissions` | Both | Submissions to the GPU queue |
| `pipeline_cache_hits` | Both | Draws that found an existing pipeline |
| `pipeline_cache_misses` | Both | Draws that needed a new pipeline |
| `pipelines_created_on_gpu_thread` | Both | Pipelines that the `GPU Commands` thread created itself while the draw waited |
| `async_placeholder_draws_skipped` | Both | Draws skipped because their pipeline was not ready |
| `frames_skipped_incomplete` | Both | Frames not shown because of skipped draws |
| `texture_cache_hits` | Direct3D 12 | Texture bindings that reused an existing view |
| `texture_cache_misses` | Direct3D 12 | Texture bindings that created a view |
| `textures_loaded` | Both | Textures loaded from guest memory |
| `texture_load_bytes` | Both | Bytes of the textures loaded from guest memory |
| `texture_binding_resets` | Both | Texture requests that found an outdated texture. All bindings are then checked again at their next use. |
| `texture_descriptor_sets_written` | Vulkan | Texture and sampler descriptor sets written |
| `constants_descriptor_sets_written` | Vulkan | Constant buffer descriptor sets written |
| `descriptor_writes` | Vulkan | Descriptors written in constant buffer sets |
| `transient_descriptor_sets` | Vulkan | Descriptor sets allocated for temporary use |
| `shared_memory_upload_bytes` | Both | Bytes of guest memory uploaded to the GPU |
| `shared_memory_upload_ranges` | Both | Memory ranges uploaded to the GPU |
| `shared_memory_write_invalidations` | Both | CPU writes that made memory on the GPU outdated |
| `shared_memory_write_faults` | Both | Page faults caused by CPU writes to memory that the GPU uses |
| `vertex_fetch_range_requests` | Both | Requests for ranges of vertex data |
| `render_passes_begun` | Vulkan | Render passes started |
| `render_target_changes` | Both | Changes of the render targets between draws. The value is 0 when the module emulates EDRAM in the pixel shader. |
| `render_targets_created` | Both | Render targets created |
| `render_targets_reused` | Both | Unused render targets that were assigned to another surface |
| `render_targets_live` | Both | Gauge. Number of render targets |
| `render_target_memory_bytes` | Both | Gauge. GPU memory of all render targets in bytes |
| `extent_estimator_vs_indices` | Both | Indices read on the CPU to estimate the size of a draw |
| `extent_estimator_vs_executions` | Both | Vertices processed on the CPU to estimate the size of a draw |
| `host_viewport_recomputed` | Both | Draws that calculated a new viewport |
| `cp_idle_us` | Both | Microseconds that the `GPU Commands` thread waited for the game |
| `gpu_wait_us` | Both | Microseconds that the `GPU Commands` thread waited for the GPU |
| `gpu_busy_us` | Both | Microseconds that the GPU worked. Needs `perf.gpu_timing`. |
| `gpu_timed_submissions` | Both | Submissions included in `gpu_busy_us`. Needs `perf.gpu_timing`. |
| `gpu_untimed_submissions` | Both | Submissions left out of `gpu_busy_us` because they had no usable timestamps. Needs `perf.gpu_timing`. |
| `pm4_burst_dwords` | Both | 32 bit words read from the primary command buffer of the game |
| `pm4_read_ptr_writebacks` | Both | Updates of the read position that the game sees |
| `zpd_events` | Both | Commands that begin or end an occlusion query |
| `zpd_host_results` | Both | Occlusion query results that the host GPU counted |
| `viz_query_events` | Both | Commands that begin or end a visibility query |
| `extent_events` | Both | Screen extent commands |
| `memexport_whole_memory_draws` | Both | Draws whose shaders can write to any guest address, so all of guest memory counts as changed |
| `memexport_index_snapshots` | Vulkan | Draws that copied their indices first because their shaders can overwrite them |

The GPU time of a submission arrives several frames later. Compare the medians of `gpu_busy_us` over many frames, not the values of single frames.

### Kernel and Audio Counters

| Counter | Meaning |
|---|---|
| `functions_dispatched` | Guest functions called by the SDK |
| `interrupt_dispatches` | Interrupt callbacks of the game that ran |
| `active_threads` | Gauge. Number of running guest threads |
| `apc_queue_depth` | Asynchronous procedure calls delivered to guest threads |
| `critical_section_blocks` | Critical section waits that blocked the thread |
| `xma_frames_decoded` | Passes of the XMA decoder that decoded audio |
| `critical_region_contentions`, `audio_frame_latency_us`, `buffer_queue_depth` | Reserved. The value is always 0. |
