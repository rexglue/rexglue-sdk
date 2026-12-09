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
| `schema` | Version of the column layout, 1 for this layout |
| `test_case` | Name of the Catch2 test case |
| `benchmark` | Name of the benchmark inside the test case |
| `samples` | Number of samples taken |
| `iterations` | Calls timed in each sample |
| `mean_ns` | Mean time of one call in nanoseconds |
| `mean_low_ns` | Lower bound of the confidence interval of the mean, in nanoseconds |
| `mean_high_ns` | Upper bound of the confidence interval of the mean, in nanoseconds |
| `std_dev_ns` | Standard deviation in nanoseconds |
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
