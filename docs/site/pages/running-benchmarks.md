# Running the Benchmarks

This page is for anyone who wants to measure the SDK on their own machine. You need no knowledge of the SDK code. The run builds a test program, runs every benchmark and writes one CSV file.

## What You Need

- A checkout of the SDK with its submodules.
- The build tools from [Getting Started](getting-started.md#install-the-tools).

You do not need to build the SDK first. The commands below build a Release configuration and then run the benchmarks.

## Prepare the Machine

Other load on the machine changes the figures. Before the run:

- Close other programs, and stop downloads and updates.
- Plug in a laptop and select the high performance power mode. A balanced power plan parks idle cores, and a benchmark that wakes a waiting thread then measures the wake of the core.
- Run without a debugger attached.
- Leave the machine alone until the run ends.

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

    On an Intel Mac, use `mac-amd64`.

Keep `--config Release` in the command. A Debug build prints a warning, and its figures do not reflect the speed of the SDK.

The first run builds the SDK and the test programs, then runs every benchmark case. It takes about 15 to 25 minutes on a 6 core machine, most of it the build. A later run on the same build folder skips the build.

In Debug and RelWithDebInfo builds the GPU code updates performance counters, atomic adds that the GPU cases then time.

## The Benchmark Cases

A test case tagged `[benchmark]` holds one or more benchmarks, and each benchmark is one row of the CSV. To list the cases of a build, run `unit_tests "[benchmark]" --list-tests` from the `out/<preset>/Release` folder of the checkout, for example `out/win-amd64/Release`. `DXBC translation of the synthetic corpus` times the Direct3D 12 shader translator and runs on Windows only. `A yield with nothing else to run` runs on macOS only. Every other case runs on Windows, Linux and macOS.

### GPU Cases

The GPU cases time code of the graphics drivers on the CPU alone, with no GPU and no title. To run only the GPU cases, configure with `-DREXTEST_BENCHMARK_FILTER="[gpu][benchmark]"`.

| Case | What it times |
| --- | --- |
| `Shared memory requests of valid ranges and one invalid page` | `RequestRange` of valid ranges and of ranges with one invalid page that uploads, in one batch and one by one |
| `Shared memory write invalidations with watched pages` | CPU writes that invalidate pages, with and without watches, and with exact invalidation |
| `Shared memory requests while other threads take write faults` | Range requests on one thread while three other threads take write faults |
| `SPIR-V translation of the synthetic corpus` | Translation of a vertex shader, of a pixel shader for host render targets and for fragment shader interlock (FSI), of a loop pixel shader for FSI, and of a corpus of 64 shaders on one thread and on N threads, with a baseline that releases and joins N idle threads |
| `DXBC translation of the synthetic corpus` | Translation of a vertex shader, of a pixel shader for render target views (RTV) and rasterizer ordered views (ROV), and of a loop pixel shader for ROV, and of a ROV pixel shader specialized for no depth, 1x MSAA, an 8_8_8_8 RT0 and no blending against one with depth, 4x MSAA, a 16_16_16_16_FLOAT RT0 and blending |
| `Choosing whether to analyze a shader that is already analyzed` | The check on the draw path that skips the analysis of an analyzed shader |
| `Vulkan texture descriptor reuse check` | The check of 16 image infos against the kept texture descriptor set when all match and when the last info differs, and keeping 16 infos |
| `Vulkan constant buffer binding update` | The update of the 5 guest constant buffer bindings when only their offsets change and when their page changes |
| `Vulkan sampler reuse check` | The reuse check of 4 kept samplers against 4 finds in a sampler map keyed by `u32`, the lookup it skips |
| `SPIR-V translation of specialized FSI pixel shaders` | Translation of the generic FSI pixel shader of 4 tfetch and 32 ALU against the same shader with depth and stencil off, with the MSAA sample count built in, with the RT0 format built in and with no blending |
| `Texture requests of 16 bound textures after one or all are written` | `RequestTextures` of 16 bound textures in sync, after one is written and after all 16 are written, at resolution scales 1 and 2. Its warnings give the loads, host binding slots and write-watch locks per call. `-DREXTEST_BENCHMARK_FILTER="[texture_cache][benchmark]"` runs it alone |
| `Analyzing the ucode of fresh corpus shaders` | `AnalyzeUcode` on 64 fresh shaders of the synthetic corpus, and with the disassembly forced on as for a shader dump, a row the build before the change does not have |
| `CPU vertex shader extent estimate` | `EstimateVertexMaxY` on a 64x64 grid of 23814 indices, on 4096 auto-indexed vertices and on a 6-index quad |
| `register runs through WriteRegistersFromMem, one at a time and in bulk` | A reference loop of one `WriteRegister` call per register, in the `old:` rows, against `WriteRegistersFromMem`, in the `new:` rows, for 39 known registers at 0x2300-0x2326, 16 known and 48 unknown registers at 0x2000-0x203F, the whole 0x2000-0x23FF context block, and 0x0570-0x058F across the scratch registers. The `old:` rows are a fixed reference, so only the `new:` rows should move. To run only this case, configure with `-DREXTEST_BENCHMARK_FILTER="[register_run][benchmark]"` |
| `Computing the host viewport of a draw` | The host viewport of one draw, computed on every draw and taken from the `HostViewportCache` with an unchanged key and with keys that change on every draw |

Each case starts with a baseline, `baseline: an empty call` or a similar empty body. A moved baseline shows that the machine was busy.

A case that comes in the same commit as the change it serves, such as the Vulkan cases, has no figures before that change. Read such a case within one build, against its baseline, and compare the commit that adds it with a later commit to find a regression.

In `SPIR-V translation of the synthetic corpus`, N is the number of logical processors minus one, and at least 1, so it differs between machines, and the case prints it. The N threads start before the timing. Each has its own translator and takes the next shader from a shared index, as the driver does when it translates the stored shaders at startup. Read the two rows within one build: divide the median of the one-thread row by the median of the N-thread row of the same build instead. The ratio is an upper bound for the gain at startup, which also starts its threads and keeps the translations of one shader on one thread.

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
| `sdk_version` | Version string of the SDK build |
| `compiler` | Compiler name and version |
| `os` | Operating system name |
| `os_version` | Operating system release |
| `arch` | CPU architecture of the operating system |
| `cpu` | Name of the processor, or `unknown` when the system gives none |
| `logical_cores` | Number of logical cores |
| `memory_mb` | Installed memory in megabytes |
| `run_utc` | Start time of the run in UTC |

A text field that holds a comma or a quote is in double quotes, as spreadsheets expect.

## Send the Result

Send the CSV file to the person who requested the figures. The file holds no host name, user name or folder path. Every row repeats the machine columns, so files from several machines can be appended into one table.

## Counters CSV {#counters-csv}

A program built on the SDK can write one row of performance counters for each frame while a title runs. Give it `--perf.counters_csv=<file>` on its command line. The program creates the folders of the file. The counters, the run info file and the run limits work in Debug and RelWithDebInfo builds only. A Release build writes no CSV, ignores the limits and `perf.gpu_timing`, and logs one warning when one of these settings is given. The counters cost time in those builds. Take speed figures of the SDK itself from the Release benchmarks above.

The first column is `frame_index`, starting at 0. The other columns are the counters in the order they were registered. The header is written at the first frame and fixes the columns. A counter registered later is not in the file, and the log names it.

- `frame_time_us` is the time between two frame ends of the command processor, the interval between its swap packets. It is not the time from one present to the next. The first row of the file has 0.
- `fps` is a whole number.

With `--perf.exit_after_seconds` or `--perf.exit_after_frames` the program closes the CSV at the frame that meets the limit and then stops with exit code 0. That frame is the last row, and frames drawn while the program shuts down are not written. With `--perf.exit_after_frames=<n>` alone the file has a header and `n` rows. With both limits the program stops at the first frame that meets both. Without a limit the program closes the CSV when it shuts down.

After a [reload](app/app-lifecycle.md#reload) the new run writes to the same file. `frame_index` continues, the run info keeps its rows, and the limits count again from the start of the new run. A cleared `perf.counters_csv` closes the file. Once a limit has closed the file, the runs after a reload write no rows.

### Counters

A counter counts what happened in one frame, unless the table marks it as a gauge. A gauge keeps its value from frame to frame. The columns of a file depend on the modules of the program. Both graphics drivers have every GPU column. A GPU counter marked Vulkan or Direct3D 12 is counted by that driver only and is 0 with the other.

| Counter | Counted by | Meaning |
| --- | --- | --- |
| `frame_time_us` | GPU, both drivers | Microseconds between the last two frame ends of the command processor |
| `fps` | GPU, both drivers | Frames a second from that interval, a whole number |
| `draw_calls` | GPU, both drivers | Draws issued to the GPU |
| `vertices_processed` | GPU, both drivers | Vertices of those draws, after the primitive processor |
| `command_buffer_stalls` | GPU, both drivers | Waits of the command processor for the GPU to finish a submission. Vulkan does not count a submission that has finished before the wait |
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
| `shared_memory_early_uploads` | GPU, Vulkan | Upload requests recorded ahead of the submission with `gpu.vulkan.early_shared_memory_uploads` |
| `shared_memory_write_invalidations` | GPU, both drivers | CPU writes that invalidated pages of the GPU copy of guest memory |
| `shared_memory_write_faults` | GPU, both drivers | CPU write faults on watched pages that invalidated the GPU copy of guest memory |
| `vertex_fetch_range_requests` | GPU, both drivers | Requests of vertex buffer ranges for draws |
| `pipelines_created_on_gpu_thread` | GPU, both drivers | Pipelines created on the command processor thread while it waits for them. Pipelines loaded from the pipeline storage at startup are not counted |
| `gpu_submissions` | GPU, both drivers | Submissions to the GPU queue |
| `render_passes_begun` | GPU, Vulkan | Render passes begun |
| `render_targets_created` | GPU, both drivers | Host render targets created |
| `render_targets_reused` | GPU, both drivers | Idle host render targets given to a surface at another EDRAM base instead of creating one |
| `render_targets_live` | GPU, both drivers | Gauge. Host render targets that exist |
| `render_target_memory_bytes` | GPU, both drivers | Gauge. Bytes of host GPU memory those render targets take |
| `textures_loaded` | GPU, both drivers | Textures loaded from guest memory |
| `texture_load_bytes` | GPU, both drivers | Bytes of those loads |
| `texture_binding_resets` | GPU, both drivers | Texture requests that found a texture had become outdated since the previous request; each binding is then rechecked at its next use |
| `extent_estimator_vs_executions` | GPU, both drivers | Vertices whose vertex shader ran on the CPU to estimate the extent of a draw |
| `async_placeholder_draws_skipped` | GPU, Vulkan | Draws skipped while their pipeline compiled, with `gpu.xenos.async_shader_compilation` |
| `extent_estimator_vs_indices` | GPU, both drivers | Indices read to estimate the extent of a draw on the CPU |
| `frames_skipped_incomplete` | GPU, Vulkan | Frames not presented because they skipped such a draw, with `gpu.vulkan.async_skip_incomplete_frames` |
| `cp_idle_us` | GPU, both drivers | Microseconds the command processor waited for the title in its ring buffer idle loop |
| `gpu_wait_us` | GPU, both drivers | Microseconds the command processor waited for the GPU on submission fences |
| `gpu_busy_us` | GPU, both drivers | With `perf.gpu_timing`, microseconds the GPU was busy with timed submissions |
| `gpu_timed_submissions` | GPU, both drivers | With `perf.gpu_timing`, submissions whose GPU time is in `gpu_busy_us` |
| `gpu_untimed_submissions` | GPU, both drivers | With `perf.gpu_timing`, submissions left out of `gpu_busy_us` |
| `pm4_read_ptr_writebacks` | GPU, both drivers | Stores of the ring buffer read pointer to the title's write-back address, including the store when the title enables write-back |
| `pm4_burst_dwords` | GPU, both drivers | Dwords the command processor read from the primary ring buffer, not counting indirect buffers |
| `host_viewport_recomputed` | GPU, both drivers | Draws that computed the host viewport instead of reusing the one of an earlier draw |
| `zpd_events` | GPU, both drivers | Z pass done events (`PM4_EVENT_WRITE_ZPD`), which begin or end an occlusion query |
| `zpd_host_results` | GPU, both drivers | Occlusion query results the host GPU counted and wrote to the guest, instead of the fake sample count |
| `zpd_query_splits` | GPU, both drivers | With `gpu.xenos.zpd_query_lifecycle`, submission ends inside an occlusion query, where its host query closes a segment and resumes in the next submission |
| `viz_query_events` | GPU, both drivers | Visibility query begin and end packets (`PM4_VIZ_QUERY`) |
| `viz_predicated_draws` | GPU, both drivers | With `gpu.xenos.viz_predication`, conditional draws recorded under a host predicate from their ID's survey |
| `extent_events` | GPU, both drivers | Screen extent events (`PM4_EVENT_WRITE_EXT`) |
| `screen_extent_vertices` | GPU, both drivers | With `gpu.xenos.screen_extent_draw_bounds`, vertices processed on the CPU for the bounds of draws |
| `memexport_whole_memory_draws` | GPU, both drivers | Memory exporting draws that marked all of guest memory as written, because an export may write through an address that is not a stream constant (`gpu.xenos.memexport_unknown_streams`), or a stream constant failed the address checks while the eA multiplier is not const0100, so the shader may still write through it |
| `memexport_readback_changed_bytes` | GPU, both drivers | Bytes memexport readback wrote to guest memory because a draw changed them (`gpu.xenos.readback_memexport_changed_bytes`) |
| `memexport_index_snapshots` | GPU, Vulkan | Memory exporting draws with guest indices that copied the indices first, because an export of the draw may write them. Direct3D 12 copies the indices of every such draw |
| `xma_frames_decoded` | kernel | XMA audio decode passes that did work |
| `functions_dispatched` | kernel | Guest functions the host called |
| `interrupt_dispatches` | kernel | Guest interrupt callbacks run |
| `active_threads` | kernel | Gauge. Guest threads that have started and not exited |
| `apc_queue_depth` | kernel | User APCs delivered to guest threads |
| `critical_region_contentions` | kernel | Gauge. Not written yet, always 0 |
| `critical_section_blocks` | kernel | Guest critical section waits that blocked after the spin |
| `audio_frame_latency_us` | audio | Not written yet, always 0 |
| `buffer_queue_depth` | audio | Not written yet, always 0 |

The GPU time counters lag. The timestamps of a submission arrive frames after it, and `gpu_busy_us`, `gpu_timed_submissions` and `gpu_untimed_submissions` count in the frame that collects them, not in the frame that issued the work. Compare them as medians over many frames, never frame by frame. `gpu_busy_us` counts the time of overlapping submissions once and leaves out the untimed submissions. A submission is untimed when none of the 16 timestamp slots is free or its timestamps are not usable.

### Run Info

Beside the CSV the program writes `<file>.info`, for example `counters.csv.info`. It is a CSV with the columns `key` and `value`. It states how the run was set up, to check two runs before you compare them. The program writes it at the first frame, once the graphics settings exist, and again when the CSV closes if anything changed. It holds these rows, in this order:

- `schema`, 1 for this layout.
- `build`, the build stamp of the SDK, with its version, platform, configuration and configure time.
- `start_utc`, the time the CSV was opened, in UTC.
- `gauges`, the counters of the CSV that keep their value from frame to frame, separated by `;`.
- Keys the graphics and window drivers add, such as the device and the present mode.
- `setting.<name>` for every setting that differs from its default. A path, and a text setting that accepts any text, is written as `<set>`. The file holds no folder path, host name or user name.

## Measure a Title End to End

The benchmarks above time parts of the SDK on the CPU. To measure a change to the graphics drivers end to end, run a program built on the SDK on a fixed scene in a RelWithDebInfo build. It writes the counters CSV and stops itself. Give every run the same settings and its own CSV file, for example:

```
--gpu.vsync=false --gpu.frame_limit=0 --perf.counters_csv=<run folder>/counters.csv --perf.exit_after_seconds=41 --perf.exit_after_frames=400
```

- Compare runs taken on one machine, with the same graphics driver and render path. The `.info` file of each run holds its setup.
- `--perf.gpu_timing=true` adds the GPU busy time. Give it the same value in every run.
- Leave the Tracy profiler off. A running Tracy changes the frame times.
2. A and B must have the same pipeline storage version, the sum of `PipelineDescription::kVersion` in `vulkan/pipeline_cache.h` and `SPIRVShaderTranslator::Modification::kVersion`. A build with another version discards the stored pipelines, translates nothing and prints no line.
