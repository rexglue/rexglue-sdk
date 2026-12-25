# Contributing

## AI Policy

Write contributions yourself and communicate with maintainers in your own words. AI generated code, tests, documentation, media, issue reports, pull requests and discussion replies are out of scope. Commits authored or co-authored by AI agents are not merged.

Be prepared to explain what your change does, how it interacts with the rest of the SDK and how it affects Xbox 360 titles as a whole.

## Changes for One Title

A change that helps one title belongs in the recompilation project of that title, not in the SDK. The SDK takes a fix or refactor only when it applies to every title with the same problem. Such a change corrects how the SDK models the console. A proposal that rests on a guess about how the console works is declined.

## Building

Install the tools and build the SDK as the [Getting Started](getting-started.md) guide shows. [Install the Tools](getting-started.md#install-the-tools) lists the tool versions.

To build an SDK that matches the released Linux packages, which use libstdc++ 13, install `g++-13` and `libstdc++-13-dev` and configure with `-DREXGLUE_GCC_INSTALL_DIR=/usr/lib/gcc/<triple>/13`. `<triple>` is `x86_64-linux-gnu` or `aarch64-linux-gnu`. Without the variable, Clang uses the newest GCC on the machine.

## Running the Tests

The test programs are not part of the default build. The `rextest_check_all` target builds every test program and then runs ctest for the configuration you build. In a configured build folder, run this command.

```
cmake --build out/build/<preset> --config Release --target rextest_check_all
```

Replace `<preset>` with the preset you configured, such as `win-amd64` or `linux-amd64`. Use `--config Debug` to test a Debug build. A failing test prints its output and fails the target. To run one test, build `rexglue_tests` and call `ctest -C <config> -R <name>` in the build folder.

## Recompiler Tests {#recompile-tests}

The `rexglue recompile-tests` command recompiles PowerPC test programs and writes Catch2 tests that compare registers and memory with the expected values from the assembly source. The command is for work on the recompiler. A project never runs it.

```
rexglue recompile-tests --bin-dir PATH --asm-dir PATH --output PATH [--case-files N]
```

| Option | Meaning |
|---|---|
| `--bin-dir PATH` | Required. Points to a folder of linked `.bin` files, each with a `.map` file of the same name. |
| `--asm-dir PATH` | Required. Points to a folder of `.s` sources that contain the test directives. |
| `--output PATH` | Required. Points to the output folder. |
| `--case-files N` | Splits the test cases over this many files, `ppc_test_cases_0.cpp` to `ppc_test_cases_7.cpp` for 8, so they compile in parallel. The default is 1. |

- It writes `ppc_config.h`, `ppc_test_decls.h`, `ppc_test_functions.cpp` and the case files, `ppc_test_cases_0.cpp` and up.
- It sets every `[vector_math]` key to `exact` and turns on `forward_stack_stores`.
- A test directive is a comment line after a label, one of `#_REGISTER_IN`, `#_MEMORY_IN`, `#_REGISTER_OUT` and `#_MEMORY_OUT`.
- A `.bin` file without a matching `.s` file logs a warning and produces no tests.

The command fails when a map file has no symbols or a label that starts with `test_` has no emitted function.

## Code Style

The code follows the [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html), with the formatting in `.clang-format` and the naming checks in `.clang-tidy`. Format with clang-format before you commit.

| Element | Convention | Example |
| --- | --- | --- |
| Classes and structs | PascalCase | `CommandProcessor` |
| Functions and methods | PascalCase | `GetTitleRuntime()` |
| Local variables and parameters | snake_case | `vertex_count` |
| Member variables | snake_case with a trailing `_` | `chunk_size_` |
| Constants and enumerators | `k` and PascalCase | `kMaxBufferSize` |
| Namespaces | lowercase | `rex::gpu` |
| Macros | UPPER_CASE | `REX_RESTRICT_VAR` |

Headers use `#pragma once`. clang-format sorts the includes into groups. Quoted includes come first, then the C headers, the C++ headers, the platform headers and the third party headers, and last the SDK headers in angle brackets (`<rex/...>`). Prefer `using` over `typedef`.

Name a data structure type or file after the established name of the structure, such as free list, slab, pool, ring buffer, interval map, bitmap, lookaside list or handle table. Do not build the name from how the code searches or from a generic noun. When no established name fits, keep the type private to the one file that uses it.

## Git Workflow

Files use LF line endings only. On Windows, run `git config core.autocrlf input` and set your editor to LF.

Pull requests target the `development` branch of rexglue/rexglue-sdk and merge into it with a merge commit. `main` only takes release branches, as [RELEASING.md](https://github.com/rexglue/rexglue-sdk/blob/development/docs/RELEASING.md) explains. To submit a change:

1. Open an issue for the change if none exists.
2. Create a branch from `development` in your fork.
3. Bring your branch up to date with the latest upstream `development` before you push, and resolve any conflicts.
4. Open a pull request against `development` and link the issue in the description.

## Changing an Interface

An interface is an abstract class declared with `REX_DECLARE_INTERFACE(Name, version)` that an [SDK module](reference/glossary.md#sdk-module) serves to other modules (see [Declaring an Interface](app/modules.md#declaring-an-interface)). When you change a function of an interface, the order of its functions or a type passed through it, raise the version number in the same commit. Never lower or reuse a number. The SDK serves only the newest version. A program built against the old version stops at startup with a message that gives both versions (see [Finding an Interface](app/modules.md#finding-an-interface)). A reviewer checks the interface headers of every pull request for such a change.

## Adding a Unit Test

The unit tests are the files under `tests/unit` whose names end in `_test.cpp`. The build finds them by name, and a new file needs no entry in a CMake file. Two folders hold tests that need more than the common build:

- `tests/unit/gpu/d3d12` holds the tests that use Direct3D 12. They build only where the Direct3D 12 driver builds.
- `tests/unit/kernel/cross_module` holds the tests of the `cross_module_tests` program, which links the kernel module as a program does. Add a new file to its list in `tests/unit/CMakeLists.txt`.

## Benchmarks

Run tests and benchmarks with a native SDK build on a supported platform. Wine and Proton change behavior and performance. Maintainers decline results taken under either, and compatibility fixes for Wine or Proton are out of scope.

A test case tagged `[benchmark]` is a benchmark. ctest runs each one with one sample and no warm up (`--benchmark-samples 1 --benchmark-warmup-time 0`, set in `tests/unit/CMakeLists.txt`). That run only shows that the case works and gives no figures. Figures come from the `rextest_benchmark_all` target, which builds `unit_tests`, runs every benchmark with 100 samples and writes the results to a CSV file. Use a Release build. Debug figures do not reflect the speed of the SDK. See [Running the Benchmarks](running-benchmarks.md) for the command, the result file and its columns.

Four cache variables change the run. Set them at configure time, for example `-DREXTEST_BENCHMARK_FILTER="[benchmark]" -DREXTEST_BENCHMARK_SAMPLES=50`.

- `REXTEST_BENCHMARK_FILTER` is the Catch2 test spec and defaults to `[benchmark]`. A filter that matches no case fails the target.
- `REXTEST_BENCHMARK_SAMPLES` is the number of samples and defaults to 100.
- `REXTEST_BENCHMARK_WARMUP_MS` is the warm up time of each benchmark in ms and defaults to 100. The warm up lets the CPU clock speed settle before the first sample. Keep it at or below 150. Catch2 fails a benchmark that needs more than 2^29 calls to fill the warm up, and the empty baseline cases, at 0.294 ns per call on an Apple M2, reach that count after 158 ms.
- `REXTEST_BENCHMARK_HIGH_PRIORITY` runs `unit_tests` in the high priority class on Windows and defaults to `ON`, so background programs take less time from the run. Other systems ignore it.

When you write a benchmark:

- Time one operation. Lookups, allocation and thread start stay outside the timed region.
- Give each group a baseline, an empty call through the same path. Read each result next to its baseline.
- A case that needs threads to overlap starts them once and releases them together through `ThreadPool` in `tests/unit/benchmark_pool.h`. `ThreadPool` reports how long the threads ran together.

When you report figures, give the host, the number of runs, the median with the spread, and state if the run was pinned to cores.

A change to a hot path reports before and after figures from a Release build, taken with the same run setup. Take both with the `rextest_benchmark_all` target, and set `REXTEST_BENCHMARK_FILTER` to the cases that the change affects.

A hot path is code that runs per call of a kernel export, per guest call, per wait, per draw, per register write, per frame or per page. In a hot path:

- Allocate nothing on the heap. That includes a `std::string`, `std::vector` or `std::function` built per call, such as an error value with a message string on a path that succeeds.
- Read no string or path setting. Cache the value and update it with `OnChange`.
- Format no text before the log level check. A line that the level hides must cost no formatting.
- Make no system call the work does not need, such as a time, yield or thread times query at the start of every wait.
- Take no global mutex on the path that succeeds. Use a shared lock or an atomic first, and the exclusive lock only on the rare path.
- Walk no list that grows with the title, such as DLL modules, objects or file extents.

A review checks every hot path change against this list.

To compare a change with its base, check out each in its own worktree, run `rextest_benchmark_all` in both, and compare the two CSV files. On a shared host, two runs of the same code can differ by up to 2x. Run the two builds in turn several times, and read each figure next to the baseline case of the same run.

## Xenos GPU

The command processor of the Xenos graphics drivers is complex and costly to maintain, and changes to it are rarely accepted. Discuss a proposed edit or refactor with the maintainers before you start. A submitted change explains what it does, why it is needed and how it affects GPU behavior on every backend and title. You must be able to maintain the affected code over time.

For a rendering optimization for one title, start with the [Xenos Helpers](devices/graphics.md#xenos-helpers) and the [API reference](reference/api.md). Use [function hooks and detours](codegen/hooks.md) to replace the rendering functions of the game with a renderer written for that title. That work stays in the project of the title and needs no change to the command processor.

### Shaders of the Drivers

The build compiles the shaders of the Xenos graphics drivers from their sources in `src/gpu/xenos/shaders` and `src/gpu/xenos/host/shaders`. The compiled headers are in `generated` in the build folder and are not checked in.

- Each shader has one `.hlsl` file. The build compiles it as HLSL for Direct3D 12 and as GLSL for Vulkan. Shaders share code through `.hlsli` files.
- `hlsl_glsl.hlsli` defines macros for the types and functions that the two languages name differently. Put other code for one language inside `#ifdef XESL_LANGUAGE_GLSL`, which is defined for Vulkan only.
- The first lines of a file from another project give the project, the path of the original file and its copyright.
- The name of a file ends with its stage, for example `resolve_downscale.cs.hlsl`. The stages are `vs`, `hs`, `ps` and `cs`.
- To add a shader, add its file and a line to a list in `src/gpu/xenos/CMakeLists.txt`. The lists are `REXGPU_XENOS_SHADERS` for both drivers, `REXGPU_XENOS_D3D12_SHADERS` and `REXGPU_XENOS_VULKAN_SHADERS`. The line gives the file without its extension and the name of the array in the header, for example `shaders/resolve_downscale.cs=kResolveDownscaleCS`.
- After a change to a shader or an `.hlsli` file, the next build compiles the shaders that use it. A shader with an error fails the build and prints the file and the line.

## Pull Request Checks

A maintainer starts the pull request checks by hand, in one of two ways:

- Add the label `run-checks` to the pull request.
- Open the Actions tab, choose the PR checks workflow, press Run workflow and enter the pull request number. The result then appears as the commit statuses `pr-checks/format` and `pr-checks/lint` on the pull request.

The checks build the merge of the pull request with its base and run two jobs:

- `format` checks the C and C++ formatting with clang-format, runs the CMake format and lint check, and runs the script tests.
- `lint` runs clang-tidy 22 on the source files and public headers that the pull request changes. It then builds the SDK with its unit tests and runs them with ctest. A clang-tidy warning or a failing test fails the job.

The checks need no secrets and run for pull requests from forks.

To run the clang-tidy check yourself:

1. Configure the build folder with `-DREXGLUE_VERIFY_HEADERS=ON`. The option creates the targets that compile each public header alone.
2. Build the SDK once. The check needs the headers of the compiled shaders.
3. Run `python tools/lint.py <build dir> --since development` to check the files your branch changes, or `python tools/lint.py <build dir> --all` to check the whole tree.
