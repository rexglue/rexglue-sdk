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

To compare a change B with its base A, check out each in its own worktree and configure both build folders as above. Then run the benchmarks five times on each build, alternating them: A, B, A, B, until each build has five CSV files. Alternating spreads a slow minute of the machine over both builds. Each run is the build command of the [Run](#run) section, given in the worktree of that build. Leave the machine alone until the last run ends.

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

A program built on the SDK can also write one row of performance counters for each frame while a title runs. Set `--perf.counters_csv=<file>` on its command line. The folders of the file are created. The counters exist in Debug and RelWithDebInfo builds only, so a Release build writes no CSV and logs a warning when the setting is given. Counters cost a little time in those builds, so take speed figures of the SDK itself from the Release benchmarks above.

The first column is `frame_index`, which starts at 0. The other columns are the counters in the order they were registered. The header is written at the first frame and fixes the columns, so a counter registered later is not in the file, and the log names it.

- `frame_time_us` is the time between two frame ends of the command processor, the interval between its swap packets. It is not the time from one present to the next. The first row has 0.
- `fps` is a whole number.

With `--perf.exit_after_seconds` or `--perf.exit_after_frames` the CSV is closed at the frame that meets the limit, so that frame is the last row, and the program then stops with exit code 0. Frames drawn while it shuts down are not written. With `--perf.exit_after_frames=<n>` alone the file has `n` rows.

### Run info

Beside the CSV the program writes `<file>.info`, for example `counters.csv.info`. It is a CSV with the columns `key` and `value` that says how the run was set up, so two runs can be checked before they are compared. It is written at the first frame, once the graphics settings exist, and again when the CSV closes, at the run limit or when the program closes, if anything changed. It holds these rows, in this order:

- `schema`, 1 for this layout.
- `build`, the build stamp of the SDK, with its version, platform, configuration and configure time.
- `start_utc`, the time the CSV was opened, in UTC.
- `gauges`, the counters of the CSV that keep their value from frame to frame, separated by `;`. The other counters count what happened in one frame.
- Keys the graphics and window drivers add, such as the device and the present mode.
- `setting.<name>` for every setting that differs from its default. A path, and a text setting that accepts any text, is written as `<set>`, so the file holds no folder path, host name or user name.
