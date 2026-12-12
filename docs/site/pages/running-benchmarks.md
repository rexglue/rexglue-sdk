# Running the Benchmarks

This page is for anyone who wants to measure the SDK on their own machine. You need no knowledge of the SDK code. The run builds a test program, runs every benchmark and writes one CSV file.

## What You Need

- A checkout of the SDK with its submodules.
- The build tools from [Getting Started](getting-started.md#install-the-tools).

You do not need to build the SDK first. The commands below build a Release configuration and then run the benchmarks.

## Prepare the Machine

Other load on the machine changes the figures. Before the run:

- Close other programs, and stop downloads and updates.
- Plug in a laptop and select the high performance power mode. A balanced power plan parks idle cores, and a benchmark that wakes a waiting thread then measures the wake of the core. On a Mac, turn Low Power Mode off.
- Run without a debugger attached.
- Leave the machine alone until the run ends.

The run raises its own priority: the high priority class on Windows, and nice -10 on Linux when the user may lower the niceness. On macOS it runs at normal priority. The `priority` column of the CSV records it. [Notes for Each Machine](#notes-for-each-machine) has more steps for a laptop with two GPUs, the Steam Deck and a Mac.

## Run

Open the same shell you use to build the SDK, which is the x64 Developer PowerShell on Windows, and run the commands for your system from the folder of the checkout.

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

    On an ARM machine, use the `linux-arm64` preset and its folder.

=== "macOS"

    ```
    cmake --preset mac-arm64
    cmake --build out/build/mac-arm64 --config Release --target rextest_benchmark_all
    ```

    A Mac with Apple silicon, such as an M2, uses `mac-arm64`. On an Intel Mac, use `mac-amd64`. It builds x86-64 code for x86-64-v3, so an Apple silicon Mac must not use it.

Keep `--config Release` in the command. A Debug build prints a warning, and its figures do not reflect the speed of the SDK. Debug and RelWithDebInfo builds also update the performance counters of the GPU code, atomic adds that the GPU cases then time.

The first run builds the SDK and the test programs, then runs every benchmark case of the system. It takes about 15 to 25 minutes on a 6 core machine, most of it the build. A later run on the same build folder skips the build.

## The Benchmark Cases

A test case tagged `[benchmark]` holds one or more benchmarks, and each benchmark is one row of the CSV. To list the cases of a build, run `unit_tests "[benchmark]" --list-tests` from the `out/<preset>/Release` folder of the checkout, for example `out/win-amd64/Release`. The cases tagged `[dxbc]` time the Direct3D 12 shader translator, which only Windows builds have. The `[base][thread]` yield cases run on macOS only. Every other case runs on Windows, Linux and macOS.

### GPU Cases

The GPU cases time code of the graphics drivers on the CPU alone, with no GPU and no title. Each serves the changes the table names: a change reports the figures of its cases before and after it. To run only the GPU cases, configure with `-DREXTEST_BENCHMARK_FILTER="[gpu][benchmark]"`.

| Cases | What they time | Changes they serve |
| --- | --- | --- |
| The four `[shared_memory]` cases | `RequestRange` of valid ranges and of invalid ranges that upload, 4 and 16 valid ranges, alone and with one invalid page, in one batch and one by one, CPU writes that invalidate pages with and without watches, and requests on one thread while three other threads take write faults | A lock-free check for ranges that are all valid, exact invalidation of the written pages, one range request for each draw, and shared memory uploads before the main command buffer |
| `SPIR-V translation of the synthetic corpus` | Translation of a vertex shader, of a pixel shader for host render targets and for fragment shader interlock (FSI), of a loop pixel shader for FSI, and of a corpus of 64 shaders on one thread | A late interlock and no depth code for FSI draws without depth, the MSAA sample count, render target formats and blending built into FSI shaders, and translation of the stored shaders on several threads at startup |
| `DXBC translation of the synthetic corpus` | Translation of a vertex shader, of a pixel shader for render target views (RTV) and rasterizer ordered views (ROV), and of a loop pixel shader for ROV | A late interlock and no depth code for ROV draws without depth, and the MSAA sample count, render target formats and blending built into ROV shaders |
| `Choosing whether to analyze a shader that is already analyzed` | The old and the new check on the draw path | None planned. It keeps the check that skips the analysis of an analyzed shader fast |

Each case starts with a baseline, `baseline: an empty call` or a similar empty body, that no change alters, so a moved baseline shows that the machine was busy.

## The Result

While it runs, the target prints the Catch2 result table. The last two lines give the path of the CSV file and the number of rows. The file is in the `rextest` folder of the build folder, for example `out/build/win-amd64/rextest/rextest-benchmark-3f9a1c2-Release-20261121T180500Z.csv`. The file name holds the commit, the configuration and the UTC time of the run. A new run never replaces an earlier file. An `.xml` file with the same name holds the full Catch2 results.

The CSV file has one header row and one row for each benchmark.

| Column | Meaning |
| --- | --- |
| `schema` | Version of the column layout, 2 for this layout |
| `test_case` | Name of the Catch2 test case |
| `benchmark` | Name of the benchmark inside the test case |
| `samples` | Number of samples taken |
| `iterations` | Calls timed in each sample |
| `mean_ns` | Mean time of one call in nanoseconds |
| `mean_low_ns` | Lower bound of the confidence interval of the mean, in nanoseconds |
| `mean_high_ns` | Upper bound of the confidence interval of the mean, in nanoseconds |
| `std_dev_ns` | Standard deviation in nanoseconds |
| `outlier_variance` | Share of the variance that comes from outliers, from 0 to 1, as Catch2 reports it |
| `outliers_low_severe` | Samples far below the others |
| `outliers_high_severe` | Samples far above the others |
| `config` | Build configuration, which is `Release` for useful figures |
| `commit` | Short commit hash of the checkout, empty when the folder is not a git checkout |
| `commit_dirty` | 1 when tracked files differ from the commit, 0 when they do not, empty without git |
| `sdk_version` | Version string of the SDK build |
| `compiler` | Compiler name and version |
| `os` | Operating system name |
| `os_version` | Operating system release |
| `os_build` | Build of the system: the build number on Windows, the distribution, its version or build and the kernel on Linux, and the build version on macOS |
| `arch` | CPU architecture of the operating system |
| `arch_norm` | The architecture as `x86_64` or `arm64` on every system |
| `cpu` | Name of the processor, or `unknown` when the system gives none |
| `logical_cores` | Number of logical cores |
| `memory_mb` | Installed memory in megabytes |
| `priority` | `high` for the high priority class on Windows, `nice-10` when Linux allowed nice -10, otherwise `normal` |
| `power_source` | `ac` or `battery`. A run on battery prints a warning |
| `power_profile` | The power plan and its overlay on Windows, the platform profile and the GPU power level on Linux, `low_power` or `normal` on macOS |
| `cpu_governor` | CPU frequency governor of the first core on Linux, `n/a` elsewhere |
| `run_utc` | Start time of the run in UTC |

A text field that holds a comma or a quote is in double quotes, as spreadsheets expect.

## Compare Two Builds

To compare a change B with its base A, check out each in its own worktree and configure both build folders as above. Configure a worktree again with `cmake --fresh --preset <preset>` after you check out another commit in it, since the version of the build, which names its commit, is fixed when the folder is configured. Then run the benchmarks five times on each build, alternating them: A, B, A, B, until each build has five CSV files. Alternating spreads a slow minute of the machine over both builds. Each run is the build command of the [Run](#run) section, given in the worktree of that build. Leave the machine alone until the last run ends.

Compare the two sets of files with Python 3.9 or later. The script needs no package. Quote the patterns, since the script expands them itself and PowerShell does not.

```
python tools/bench_compare.py rextest --a "<A worktree>/out/build/win-amd64/rextest/rextest-benchmark-<A commit>-Release-*.csv" --b "<B worktree>/out/build/win-amd64/rextest/rextest-benchmark-<B commit>-Release-*.csv"
```

`<A commit>` and `<B commit>` are the short commit hashes in the file names. The folder keeps the files of every earlier run, so the pattern names the commit to leave out the runs of other commits. Runs of uncommitted changes carry the commit they start from, so move the older files of that commit out of the folder before you measure a new change. On Linux the folder is `out/build/linux-amd64/rextest`. Each file is one run. The script prints the setup the runs share, then one line for each benchmark: the number of runs kept for each build, the median and the median absolute deviation of the mean of each run, the ratio of the B median to the A median, the Mann-Whitney U of B against A with its exact p value, and the verdict.

| Verdict | Meaning |
| --- | --- |
| `faster` | Every B run is faster than every A run, and B is at least 5% faster |
| `no regression` | B is at most 5% slower, and not every B run is slower than every A run |
| `slower` | Anything else |
| `rerun (n_A vs n_B)` | A build kept fewer than five runs. Take more runs |
| `baseline` | The baseline case of the test case, which gets no verdict |

Some runs are left out and listed under `rerun` at the end:

- Each test case has a baseline case whose name starts with `baseline`. When it moved more than 10% from its median over every run of both builds, the machine was busy, and the whole test case of that run is left out.
- A benchmark whose `outlier_variance` is above 0.5 is left out for that run. Files of schema 1 have no such column. A baseline case is never left out for its outlier variance, only the rule above judges it.

The script refuses runs taken on different setups and ends with exit code 2. Every run must have the same `config`, `compiler`, `os`, `os_version`, `os_build`, `arch`, `arch_norm`, `cpu`, `logical_cores`, `memory_mb`, `power_source` and `priority`. A column is compared only when every file has it, so files of schema 1 and 2 can be compared. A difference in `power_profile` or `cpu_governor` prints a warning. `sdk_version` and `run_utc` differ between two builds by design and are never compared. `commit` and `commit_dirty` may differ between A and B, but the runs of one side must all have the same `commit` and the same `commit_dirty`, or the script refuses them with exit code 2.

To compare two setups on purpose, for example two compilers on one commit, name the column with `--vary compiler`. The option can be repeated, and the header shows the values of each side. `--filter <text>` keeps the benchmarks whose test case or name holds the text. The script takes at most 12 runs for each build. It ends with exit code 1 on a usage or file error.

## Send the Result

Send the CSV file to the person who requested the figures. The file holds no host name, user name or folder path. Every row repeats the machine columns, so files from several machines can be appended into one table.

## Counters CSV

A program built on the SDK can also write one row of performance counters for each frame while a title runs. Set `--perf.counters_csv=<file>` on its command line. The folders of the file are created. The counters, the run info file and the run limits below exist in Debug and RelWithDebInfo builds only. A Release build writes no CSV, ignores `perf.exit_after_seconds`, `perf.exit_after_frames`, `perf.wait_timing` and `perf.gpu_timing`, and logs a warning when one of these settings is given. Counters cost a little time in those builds, so take speed figures of the SDK itself from the Release benchmarks above.

The first column is `frame_index`, which starts at 0. The other columns are the counters in the order they were registered. The header is written at the first frame and fixes the columns, so a counter registered later is not in the file, and the log names it.

- `frame_time_us` is the time between two frame ends of the command processor, the interval between its swap packets. It is not the time from one present to the next. The first row has 0.
- `fps` is a whole number.

With `--perf.exit_after_seconds` or `--perf.exit_after_frames` the CSV is closed at the frame that meets the limit, so that frame is the last row, and the program then stops with exit code 0. Frames drawn while it shuts down are not written. With `--perf.exit_after_frames=<n>` alone the file has `n` rows.

### Counters

A counter counts what happened in one frame, unless the table marks it as a gauge, which keeps its value from frame to frame. A module adds its counters when it loads, so the columns of a file depend on the modules of the program. Both graphics drivers have every GPU column. A GPU counter marked Vulkan or Direct3D 12 is counted by that driver only and is 0 with the other.

| Counter | Counted by | Meaning |
| --- | --- | --- |
| `frame_time_us` | GPU, both drivers | Microseconds between the last two frame ends of the command processor |
| `fps` | GPU, both drivers | Frames a second from that interval, a whole number |
| `draw_calls` | GPU, both drivers | Draws issued to the GPU |
| `vertices_processed` | GPU, both drivers | Vertices of those draws, after the primitive processor |
| `command_buffer_stalls` | GPU, both drivers | Waits of the command processor for the GPU to finish a submission. Vulkan does not count a submission that has already finished |
| `texture_cache_hits` | GPU, Direct3D 12 | Texture bindings that reused the shader resource view (SRV) of a texture |
| `texture_cache_misses` | GPU, Direct3D 12 | Texture bindings that created an SRV |
| `pipeline_cache_hits` | GPU, both drivers | Draws that found a pipeline for their state |
| `pipeline_cache_misses` | GPU, both drivers | Draws that found no pipeline and set one up |
| `texture_descriptor_sets_written` | GPU, Vulkan | Texture and sampler descriptor sets written for draws |
| `constants_descriptor_sets_written` | GPU, Vulkan | Constant buffer descriptor sets written for draws |
| `descriptor_writes` | GPU, Vulkan | Descriptor writes in those constant buffer sets |
| `transient_descriptor_sets` | GPU, Vulkan | Single transient descriptor sets allocated |
| `shared_memory_upload_bytes` | GPU, both drivers | Bytes of guest memory uploaded to the GPU copy of guest memory |
| `shared_memory_upload_ranges` | GPU, both drivers | Ranges of those uploads |
| `shared_memory_write_invalidations` | GPU, both drivers | CPU writes that invalidated pages of the GPU copy of guest memory |
| `vertex_fetch_range_requests` | GPU, both drivers | Requests of vertex buffer ranges for draws |
| `pipelines_created_on_gpu_thread` | GPU, both drivers | Pipelines created on the command processor thread, which waits for them. Pipelines loaded from the pipeline storage at startup are not counted |
| `gpu_submissions` | GPU, both drivers | Submissions to the GPU queue |
| `render_passes_begun` | GPU, Vulkan | Render passes begun |
| `render_targets_created` | GPU, both drivers | Host render targets created |
| `render_targets_live` | GPU, both drivers | Gauge. Host render targets that exist |
| `textures_loaded` | GPU, both drivers | Textures loaded from guest memory |
| `texture_load_bytes` | GPU, both drivers | Bytes of those loads |
| `texture_binding_resets` | GPU, both drivers | Resets of every texture binding after a texture became outdated |
| `extent_estimator_vs_executions` | GPU, both drivers | Vertices whose vertex shader ran on the CPU to estimate the extent of a draw |
| `async_placeholder_draws_skipped` | GPU, Vulkan | Draws skipped because their pipeline was still being compiled, with `gpu.xenos.async_shader_compilation` |
| `frames_skipped_incomplete` | GPU, Vulkan | Frames not presented because they skipped such a draw, with `gpu.vulkan.async_skip_incomplete_frames` |
| `cp_idle_us` | GPU, both drivers | With `perf.wait_timing`, microseconds the command processor waited for the title in its ring buffer idle loop |
| `gpu_wait_us` | GPU, both drivers | With `perf.wait_timing`, microseconds the command processor waited for the GPU on submission fences |
| `gpu_busy_us` | GPU, both drivers | With `perf.gpu_timing`, microseconds the GPU was busy with timed submissions |
| `gpu_timed_submissions` | GPU, both drivers | With `perf.gpu_timing`, submissions whose GPU time is in `gpu_busy_us` |
| `gpu_untimed_submissions` | GPU, both drivers | With `perf.gpu_timing`, submissions left out of `gpu_busy_us` |
| `xma_frames_decoded` | kernel | XMA audio decode passes that did work |
| `functions_dispatched` | kernel | Guest functions the host called |
| `interrupt_dispatches` | kernel | Guest interrupt callbacks run |
| `active_threads` | kernel | Gauge. Guest threads that have started and not exited |
| `apc_queue_depth` | kernel | User APCs delivered to guest threads |
| `critical_region_contentions` | kernel | Gauge. Not written yet, always 0 |
| `critical_section_blocks` | kernel | Guest critical section waits that blocked after the spin |
| `audio_frame_latency_us` | audio | Not written yet, always 0 |
| `buffer_queue_depth` | audio | Not written yet, always 0 |

The GPU time counters lag. The timestamps of a submission arrive up to about 3 frames after it, and `gpu_busy_us`, `gpu_timed_submissions` and `gpu_untimed_submissions` count in the frame that collects them, not in the frame that issued the work. So compare them as medians over many frames, never frame by frame. `gpu_busy_us` counts the time of overlapping submissions once, and leaves out the untimed submissions. [`perf.gpu_timing`](reference/cvars.md#perf) has the details.

### Run Info

Beside the CSV the program writes `<file>.info`, for example `counters.csv.info`. It is a CSV with the columns `key` and `value` that says how the run was set up, so two runs can be checked before they are compared. It is written at the first frame, once the graphics settings exist, and again when the CSV closes, at the run limit or when the program closes, if anything changed. It holds these rows, in this order:

- `schema`, 1 for this layout.
- `build`, the build stamp of the SDK, with its version, platform, configuration and configure time.
- `start_utc`, the time the CSV was opened, in UTC.
- `gauges`, the counters of the CSV that keep their value from frame to frame, separated by `;`. The other counters count what happened in one frame.
- Keys the graphics and window drivers add, such as the device and the present mode.
- `setting.<name>` for every setting that differs from its default. A path, and a text setting that accepts any text, is written as `<set>`, so the file holds no folder path, host name or user name.

### Compare Two Builds with the Counters

Run each build five times, alternating them as in [Compare Two Builds](#compare-two-builds), each run with its own `--perf.counters_csv` file and the same settings, and stop each run with `--perf.exit_after_seconds` and `--perf.exit_after_frames`. Then compare the two sets of files:

```
python tools/bench_compare.py counters --a "<A runs>/*/counters.csv" --b "<B runs>/*/counters.csv"
```

Each CSV needs its `.info` file beside it. Without it the script refuses the run, unless `--no-info` is given, which skips the setup check below. With `--no-info` the script still reads each `.info` file for its `gauges` row, and prints a warning for a file it cannot read.

The script compares a window of each run. The time of a row is the sum of `frame_time_us` from the first row, and the window holds the rows whose time is from 10 s up to 40 s. `--window 10:40` sets the window in seconds. When a run draws fewer than 15 frames a second in the window and the window holds fewer than 300 frames, the window takes the 300 frames from 10 s instead, past 40 s. `--min-frames` and `--min-fps` change these two figures. A run that ends before its window ends is too short. It is listed with the reason and left out.

For each run the script takes the frames and the frames a second of the window, the median, p95, p99 and maximum of `frame_time_us` in the window, and the median of every other counter in the window. A counter that is not in every file is left out. It then prints the median of each figure over the runs of each build, the median absolute deviation, and the ratio of the B median to the A median, so the table shows how the counters moved. The last line is the verdict, from the median and the p99 frame time of each run.

| Verdict | Meaning |
| --- | --- |
| `faster` | The median frame time of every B run is below that of every A run, and the median over the B runs is at least 2% below the median over the A runs |
| `no regression` | The median frame time is at most 2% above A, and the p99 frame time at most 5% above A |
| `slower` | Anything else |
| `rerun (n_A vs n_B)` | A build kept fewer than five runs. Take more runs |

Some figures are taken over the whole run instead of the window, from the row with `frame_index` 0:

- `total:<counter>` is the sum of the counter over every row. A counter that counts what happens in a frame, such as a cache miss, has its total.
- `last:<counter>` is the value in the last row, and `max:<counter>` the largest value of the run, for a gauge, a counter that keeps its value from frame to frame. The gauges are the counters that the `gauges` row of any run's `.info` file names. When a run has no `gauges` row the script prints a warning, and a counter that no run names counts as one that counts what happens in a frame. For other counters `max:` is the largest value in the window.

The table always shows `total:pipeline_cache_misses`, `total:pipelines_created_on_gpu_thread`, `total:render_targets_created` and `last:render_targets_live` when the files have these counters. Pipelines and render targets are mostly created in the first seconds, before the window, so their median in the window is 0.

`--metric <kind>:<counter>` adds a verdict for one figure of each run, for example `--metric total:pipeline_cache_misses`. The kind is `median`, `p95`, `p99` or `max` in the window, or `total` or `last` of the whole run. The option can be repeated, and `frame_time_us` is a counter too. Lower is better for every figure. The verdict is in the last columns of its table row, with the Mann-Whitney U of B against A and its exact p value.

| Verdict | Meaning |
| --- | --- |
| `faster` | Every B run is below every A run, and the B median is at least 2% below the A median |
| `no regression` | The B median is at most 2% above the A median |
| `slower` | Anything else |
| `rerun (n_A vs n_B)` | A build kept fewer than five runs |

When the A median is 0 the ratio is `n/a`, and U alone decides: `faster` when every B run is below every A run, `slower` when every B run is above every A run, and `no regression` otherwise.

The median of `draw_calls`, `vertices_processed` and each `--workload <counter>` must be equal for A and B, since both builds should draw the same scene. When it is not, the script prints a warning that names the counters. `--target <counter>` names a counter that the change alters by design, such as the descriptor writes a change saves. It leaves the counter out of that check, and gives it a verdict on its median in the window, unless a `--metric` names a figure of that counter.

The script refuses runs taken on different setups and ends with exit code 2. These keys of the `.info` file must be equal in every run, and a key that a run lacks counts as a value of its own: `backend`, `render_path`, `gpu`, `vendor_id`, `device_id`, `driver_id`, `driver_name`, `driver_info`, `driver_version`, `api_version`, `present_mode`, `sync_interval`, `tearing`, `surface_px` and `sdl_video_driver`. So must the platform and the configuration in `build`, and every other key the file holds. Every `setting.` row must be equal as well, and a setting a run does not list has its default, so `--gpu.vsync=false` on one build only is refused. These are never compared:

- The version, commit and configure time in `build`. The runs of one build must all have the same version.
- `schema`, `start_utc` and `gauges`.
- A setting written as `<set>`, such as the folder settings and `perf.counters_csv`.
- `gpu_timing`, which prints a warning when it differs.

To compare two setups on purpose, name the key with `--vary <key>`, for example `--vary present_mode`, or a setting by its name, for example `--vary gpu.xenos.clear_memory_page_state`. The option can be repeated, and the header shows the values of each build. Every other difference is still refused. The script takes at most 12 runs for each build, and ends with exit code 1 on a usage or file error.

## Measure a Title End to End

The benchmarks above time parts of the SDK on the CPU. A change to the graphics drivers is also measured end to end: a title or a test program built on the SDK runs a fixed scene, writes the counters CSV, and stops itself, and `bench_compare.py counters` compares the runs. This section is the procedure for the four test machines, a Windows laptop with an NVIDIA RTX 3050, a Windows machine with an AMD Radeon RX 5700 XT, a Steam Deck and a MacBook Air M2. Any program that draws the same scene in every run will do.

### Rules

- Never compare the figures of two machines. A and B always run on the same machine, with the same graphics driver and the same render path. Across machines only the verdicts and the B/A ratios are compared.
- The benchmarks of [Run](#run) run in Release on all four machines, with the cases of [The Benchmark Cases](#the-benchmark-cases) for each system: the DXBC case on the two Windows machines only, the yield cases on the M2 only. Keep the default warm up of 100 ms on the M2, since a longer one fails its empty baselines. Run on AC power everywhere.
- Each file says where it was taken, in the machine columns of the rextest CSV and in the `.info` file of the counters CSV, and `bench_compare.py` refuses runs taken on different setups.

### Launch Settings

Give every run of A and B these settings, with its own folder for the CSV:

```
--gpu.vsync=false --gpu.frame_limit=0 --gpu.resolution_scale_x=1 --gpu.resolution_scale_y=1 --ui.fullscreen=false --ui.window_width=1280 --ui.window_height=720 --gpu.xenos.clear_memory_page_state=true --perf.counters_csv=<run folder>/counters.csv --perf.exit_after_seconds=41 --perf.exit_after_frames=400
```

- With both limits the run stops at the first frame where both are met. A fast run stops at 41 s. A run at 4 frames a second, as an FSI or ROV path can be, stops after 400 frames, about 100 s, which covers the 10 s the window skips and 300 frames.
- The window of the comparison stays at its default, `--window 10:40 --min-frames 300 --min-fps 15`.
- A hitch test, which measures shader and pipeline creation, also gives `--app.cache_root=<empty folder>`, with a new empty folder for every run, so no run finds the shaders and pipelines of an earlier run.
- `--gpu.driver=d3d12` or `--gpu.driver=vulkan` picks the driver. `--gpu.d3d12.render_target_path=rtv` or `rov` and `--gpu.vulkan.render_target_path=fbo` or `fsi` pick the render path, which the `render_path` row of `.info` records as `rtv`, `rov`, `host_rt` or `fsi`.
- `gpu_busy_us` and `gpu_wait_us` are the GPU figures on every vendor. They need `--perf.gpu_timing=true` and `--perf.wait_timing=true`, which are off by default. Give the same values to A and B.

### Take and Compare the Runs

1. Build A and B in RelWithDebInfo, each in its own worktree.
2. Run A and B five times each, alternating them, with 15 s of idle time between two launches. Leave Tracy off: do not set `perf.profiler` and do not connect the Tracy profiler.
3. Take a run again when its log has an error or a critical line, the GPU device was lost, the `gpu` row of its `.info` file names the wrong GPU, or its exit code is not 0.
4. Compare the runs with `python tools/bench_compare.py counters --a ... --b ...`, as [Compare Two Builds with the Counters](#compare-two-builds-with-the-counters) shows.
    - The counters of the workload, `draw_calls`, `vertices_processed` and each `--workload` counter, must be equal for A and B. Name a counter that the change alters by design with `--target`.
    - `--metric` adds a verdict for one figure, for example `--metric total:pipelines_created_on_gpu_thread` for a change that creates fewer pipelines.
    - `--vary <setting>` compares two values of one setting on one build, for example `--vary perf.gpu_timing`.

A change to a GPU case of [The Benchmark Cases](#the-benchmark-cases) also reports the Release figures of its cases, taken as [Compare Two Builds](#compare-two-builds) shows, with the filter of its cases.

### Render Paths on Each Machine

| Machine | Paths |
| --- | --- |
| Windows laptop with an NVIDIA RTX 3050 | Direct3D 12 RTV and ROV, Vulkan host render targets and FSI |
| Windows with an AMD Radeon RX 5700 XT | Direct3D 12 RTV and ROV, Vulkan host render targets, and Vulkan FSI if the AMD driver offers fragment shader interlock, which is not checked yet |
| Steam Deck, Linux with RADV | Vulkan host render targets, and FSI if RADV offers it, which is not checked yet |
| MacBook Air M2, macOS with MoltenVK | Vulkan host render targets only. MoltenVK has no geometry shaders, and the FSI path does not work there |

### Notes for Each Machine

- **Laptop with two GPUs (NVIDIA Optimus).** The automatic choice can take the integrated GPU. Pin the NVIDIA GPU with `--gpu.d3d12.adapter=<index>` and `--gpu.vulkan.device=<index>`, since the index differs between machines, and check that the `gpu` row of `.info` names it in every run.
- **Steam Deck.** Use a native Linux build. Wine and Proton are not accepted, see [Benchmarks](contributing.md#benchmarks) in the contributing page. Fix the TDP limit and the GPU clock in the performance overlay, and turn the frame limit of gamescope off. Give `--ui.sdl.video_driver` the same value, such as `wayland` or `x11`, in every run, since the `sdl_video_driver` row of `.info` must match. The `driver_info` row holds the Mesa version, which must match as well.
- **MacBook Air M2.** Turn Low Power Mode off and plug it in. It has no fan and slows down when it is hot, so let it cool down between runs, and check before each run that `pmset -g therm` reports no thermal or performance warning. Trust `gpu_busy_us` on the M2 only after it agreed once with an Xcode GPU trace of the same scene. When MoltenVK gives no usable timestamps, the `gpu_timing` row of `.info` is `unavailable`.

### Check the Measurement on a New Machine

Do this once on each machine, for each graphics driver, before you measure a change.

1. Build with the preset of the machine and run ctest. Run `rextest_benchmark_all` with `-DREXTEST_BENCHMARK_FILTER="[gpu][benchmark]"`. The CSV files of all machines must join with the same header.
2. Check that the measurement itself costs no measurable time. Compare these pairs, five runs of each, in RelWithDebInfo with Tracy off, on Direct3D 12 RTV and on Vulkan. Each must give `no regression`. A commit before the one that adds `perf.counters_csv` cannot be A, since it writes no CSV.
    - Counters: A is the commit `feat(gpu): log the time taken to load the Vulkan pipeline storage`, B the commit `feat(gpu): add command processor idle and GPU wait time counters`, with `perf.wait_timing` off.
    - Profiling scopes: A is the commit `feat(gpu): add command processor idle and GPU wait time counters`, B the commit `feat(gpu): add profiling scopes to the cache and draw paths`.
    - GPU timing: one build, `--perf.gpu_timing=false` for A and `true` for B, compared with `--vary perf.gpu_timing`.
    - Wait timing: one build, `--perf.wait_timing=false` for A and `true` for B, compared with `--vary perf.wait_timing`.
3. Check the figures of a run:
    - 1000000 divided by the median `frame_time_us` agrees with the frame rate the program shows.
    - The median `gpu_busy_us` is at most the median `frame_time_us`.
    - `gpu_untimed_submissions` is 0 after the first seconds.
    - `draw_calls` in a frame is the same on Direct3D 12 and Vulkan, with `--gpu.xenos.async_shader_compilation=false`.
    - With an empty `app.cache_root`, `async_placeholder_draws_skipped` and `frames_skipped_incomplete` are above 0 in the first frames and 0 later.
    - With `perf.wait_timing` on, `cp_idle_us` plus `gpu_wait_us` is at most `frame_time_us`.
4. With a Tracy build, take one capture and check that the profiling scopes of the cache and draw paths are in it.
5. Record a baseline before the first change: five runs of each render path, and a comparison of `--gpu.xenos.clear_memory_page_state=true` for A against `false` for B with `--vary gpu.xenos.clear_memory_page_state`.

### Tracy and Frame Times

The fine-grained profiling scopes of the draw path are compiled into both graphics drivers in Debug and RelWithDebInfo builds. On Direct3D 12 this also compiles the scopes of the texture, pipeline and command list code, with one scope for each shader resource view, so Direct3D 12 captures taken now have other timings than captures taken before. While Tracy is off, each scope costs one check. A running Tracy changes the frame times, so never mix runs with Tracy into a frame time comparison.
