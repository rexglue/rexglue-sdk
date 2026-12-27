# Contributing

This page is for developers who want to change the SDK. It explains which changes the project accepts, how to build and test a change, and how to submit it.

## Before You Start

### AI Policy

Write contributions yourself and communicate with maintainers in your own words. AI generated code, tests, documentation, media, issue reports, pull requests and discussion replies are out of scope. Commits authored or co-authored by AI agents are not merged.

Be prepared to explain what your change does, how it interacts with the rest of the SDK and how it affects Xbox 360 titles as a whole.

### Accepted Changes

The SDK accepts a change when it applies to every title with the same problem and corrects how the SDK models the console. Support your proposal with evidence of how the console works, because a proposal based on a guess is declined.

A change that helps only one title belongs in the project of that title. [Hooks](../codegen/hooks.md) and [modules](../modules/index.md) let a project change the behavior of the SDK without a change to its source.

Changes to the command processor of the Xenos graphics modules have additional rules. See [Xenos Graphics](#xenos-gpu).

## Submitting a Change

1. Open an issue for the change if none exists.
2. Create a branch from `development` in your fork.
3. Make the change, [format the code](#code-style) and [run the tests](#running-the-tests).
4. Bring your branch up to date with the latest `development` branch of rexglue/rexglue-sdk and resolve any conflicts.
5. Open a pull request against `development` and link the issue in the description.

The `main` branch accepts only release branches. See [RELEASING.md](https://github.com/rexglue/rexglue-sdk/blob/development/docs/RELEASING.md) for the release process.

All files use LF line endings. On Windows, run `git config core.autocrlf input` and set your editor to LF.

## Building the SDK

Follow [Getting Started](../getting-started.md#install-the-tools) to install the tools and build the SDK.

The released Linux packages use version 13 of the GCC C++ library, libstdc++. A build from source uses the newest version on your computer. To match the released packages, install `g++-13` and `libstdc++-13-dev` and configure with the folder of GCC 13:

```
cmake --preset linux-amd64 -DREXGLUE_GCC_INSTALL_DIR=/usr/lib/gcc/x86_64-linux-gnu/13
```

On ARM64, use the `linux-arm64` preset and the folder `/usr/lib/gcc/aarch64-linux-gnu/13`.

## Running the Tests

The default build does not include the tests. Build the target `rextest_check_all` to compile and run all of them:

```
cmake --build out/build/<preset> --config Release --target rextest_check_all
```

Replace `<preset>` with the preset that you configured, such as `win-amd64`. Use `--config Debug` to test a Debug build. The target fails when a test fails, and it prints the output of that test.

To run one test, build the target `rexglue_tests` and call `ctest` in the build folder:

```
cmake --build out/build/<preset> --config Release --target rexglue_tests
cd out/build/<preset>
ctest -C Release -R <name>
```

Run tests on a supported platform without Wine or Proton. Both change the behavior and the performance of the SDK, so maintainers do not accept results from them. Fixes for Wine or Proton are out of scope.

## Adding a Unit Test

Add a file with a name that ends in `_test.cpp` to a folder in `tests/unit`. The build finds it by its name.

Two folders have additional rules:

| Folder | Contents | Rule |
|---|---|---|
| `tests/unit/gpu/d3d12` | Tests that use Direct3D 12 | They build only on Windows. |
| `tests/unit/kernel/cross_module` | Tests that link the kernel library as a program does | Add each new file to `cross_module_tests` in `tests/unit/CMakeLists.txt`. |

## Code Style

The code follows the [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html), with the formatting in `.clang-format` and the naming checks in `.clang-tidy`. Format your changes with the version of clang-format in `tools/requirements-dev.txt` before you commit:

```
python -m pip install -r tools/requirements-dev.txt
clang-format -i <files>
```

| Element | Convention | Example |
|---|---|---|
| Classes and structs | PascalCase | `CommandProcessor` |
| Functions and methods | PascalCase | `GetTitleRuntime()` |
| Local variables and parameters | snake_case | `vertex_count` |
| Member variables | snake_case with a trailing `_` | `chunk_size_` |
| Constants and enumerators | `k` and PascalCase | `kMaxBufferSize` |
| Namespaces | lowercase | `rex::gpu` |
| Macros | UPPER_CASE | `REX_RESTRICT_VAR` |

- Use `#pragma once` in headers.
- Prefer `using` over `typedef`.
- Name a data structure after its established name, such as free list, ring buffer or handle table. If there is no established name, keep the type private to the file that uses it.

## Changing an Interface

[Modules](../modules/index.md) call each other through interfaces, which are declared with `REX_DECLARE_INTERFACE(Name, version)`. Increase the version in the same commit when you add, remove, reorder or change a function, or change a type that a function uses. Never lower or reuse a version.

A program that was built for the old version then stops at startup with a message that gives both versions. Without the new version, it would call the wrong function.

## Performance

### Hot Paths

A hot path is code that runs frequently, such as on each call of a kernel export, guest function or wait, or for each draw, register write, frame or memory page. Reviewers check each change to a hot path against these rules:

- Do not allocate memory. This includes a `std::string`, `std::vector` or `std::function` that is created for each call, such as an error message on a path that succeeds.
- Do not read a string or path setting. Cache the value and update it with `OnChange`.
- Do not format text before the log level check.
- Do not make system calls that the work does not need, such as a time query at the start of each wait.
- Do not lock a global mutex on the path that succeeds. Use a shared lock or an atomic first, and the exclusive lock only in the rare case.
- Do not search a list that grows with the title, such as its modules, objects or files.

### Measuring a Change

A change to a hot path needs figures from before and after the change. [Running the Benchmarks](running-benchmarks.md) explains how to get them:

1. Check out the change and its base in separate folders.
2. Run the benchmarks that the change affects in both folders, in a Release build and with the same options.
3. Repeat the runs in turn several times. On a shared computer, two runs of the same code can differ by a factor of two.
4. Compare each result with the baseline case of the same run.

Report the computer, the number of runs, the median and the spread. State if the runs were pinned to processor cores.

### Writing a Benchmark

A benchmark is a unit test with the tag `[benchmark]`. The normal test run executes it once to check that it works. Follow these rules when you write one:

- Time a single operation. Keep lookups, allocations and thread starts outside the timed code.
- Give each group a baseline, which is an empty call through the same path.
- If threads must overlap, use `ThreadPool` from `tests/unit/benchmark_pool.h`. It starts the threads once, releases them together and reports how long they ran at the same time.

## Xenos Graphics {#xenos-gpu}

The command processor of the Xenos graphics modules is complex and costly to maintain, so changes to it are rarely accepted. Discuss your proposal with the maintainers before you start. In the pull request, explain what the change does, why it is needed and how it affects the GPU behavior on each graphics API and for all titles. You must be able to maintain the code over time.

To optimize the rendering of one title, write a renderer for that title in its own project. Use [hooks](../codegen/hooks.md) to replace the rendering functions of the game, and see [Graphics](../devices/graphics.md) for the parts of the SDK that help you read its textures and draw state.

### Built-in Shaders {#shaders-of-the-drivers}

The Xenos graphics modules contain shaders of their own, in `src/gpu/xenos/shaders` and `src/gpu/xenos/host/shaders`. The build compiles each `.hlsl` file as HLSL for Direct3D 12 and as GLSL for Vulkan.

To add a shader:

1. Create a file whose name ends with the shader stage, such as `resolve_downscale.cs.hlsl`. The stages are `vs`, `hs`, `ps` and `cs`.
2. Add a line to one of these lists in `src/gpu/xenos/CMakeLists.txt`:

    | List | Module |
    |---|---|
    | `REXGPU_XENOS_SHADERS` | Direct3D 12 and Vulkan |
    | `REXGPU_XENOS_D3D12_SHADERS` | Direct3D 12 only |
    | `REXGPU_XENOS_VULKAN_SHADERS` | Vulkan only |

    The line contains the file name without `.hlsl` and the name of the array in the generated header:

    ```
    shaders/resolve_downscale.cs=kResolveDownscaleCS
    ```

3. Build the SDK. A shader with an error fails the build, and the message gives the file and the line.

Shaders share code through `.hlsli` files. The file `hlsl_glsl.hlsli` defines macros for the types and functions that have different names in HLSL and GLSL. Put other code for one language inside `#ifdef XESL_LANGUAGE_GLSL`, which is defined only for Vulkan.

If a file comes from another project, give the name of the project, the path of the original file and its copyright in the first lines.

## Recompiler Tests {#recompile-tests}

The recompiler tests compare recompiled PowerPC instructions with expected results. The tests are in the assembly files in `tests/ppc/asm`, and one file can contain several tests. To build and run them, configure with `-DREXGLUE_BUILD_PPC_TESTS=ON` and [run the tests](#running-the-tests) as usual.

A test is a label that starts with `test_`. Comment lines after the label set the input and the expected output:

```asm
test_add_1:
  #_ REGISTER_IN r5 0x00100000
  #_ REGISTER_IN r25 0x0000FFFF

  add r11, r5, r25

  blr
  #_ REGISTER_OUT r11 0x0010FFFF
```

| Directive | Purpose |
|---|---|
| `REGISTER_IN` | Sets a register before the test. |
| `MEMORY_IN` | Sets memory before the test. |
| `REGISTER_OUT` | Gives the expected value of a register. |
| `MEMORY_OUT` | Gives the expected contents of memory. |

The build assembles the files and calls `rexglue recompile-tests` to generate Catch2 tests from them:

```
rexglue recompile-tests --bin-dir PATH --asm-dir PATH --output PATH [--case-files N]
```

| Option | Purpose |
|---|---|
| `--bin-dir PATH` | Required. The folder of the assembled `.bin` files, each with a `.map` file of the same name |
| `--asm-dir PATH` | Required. The folder of the `.s` source files |
| `--output PATH` | Required. The folder for the generated C++ files |
| `--case-files N` | The number of files to split the test cases into, so that they compile in parallel. The default is 1. |

The tests use the `exact` value for every [accuracy key](../reference/manifest.md#accuracy) and turn on `forward_stack_stores`. The command fails when a `.map` file has no symbols or when a test label has no recompiled function. If a `.bin` file has no source file, the command logs a warning and generates no tests for it.

## Pull Request Checks

A maintainer starts the checks on a pull request, with the label `run-checks` or from the **PR checks** workflow on the Actions tab. They test the result of merging the pull request into its base branch:

| Check | Contents |
|---|---|
| `format` | The format of the C, C++ and CMake files, and the tests of the scripts |
| `lint` | clang-tidy 22 on the changed files, and the unit tests on Linux |

You can run clang-tidy yourself:

1. Configure the SDK with `-DREXGLUE_VERIFY_HEADERS=ON`, which lets the script check public headers.
2. Build the SDK once to create the generated headers.
3. Check the files that your branch changes:

    ```
    python tools/lint.py out/build/<preset> --since development
    ```

To check the CMake files, run `python tools/check_cmake.py`.
