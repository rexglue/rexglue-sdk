# Command Line

`rexglue` is the SDK's command line tool. It creates projects, recompiles their XEX files into C++, and has a few commands for working with game files. The SDK install puts it in the `bin` folder (see [Getting Started](../getting-started.md#build-and-install-the-sdk)), and an Android package has it in `host/bin` (see [Package Layout](../android.md#package-layout)). This page lists every command with its options and defaults.

```
rexglue [global options] <command> [options]
```

| Command | Purpose |
|---|---|
| [`codegen`](#codegen) | Writes the C++ for a project. The project build runs it. |
| [`init`](#init) | Creates a project. |
| [`init module`](#init-module) | Adds a DLL module to a project. |
| [`init achievements`](#init-achievements) | Writes the achievements of a XEX to a TOML file. |
| [`list shim`](#list-shim) | Lists the routines that the `[shim]` table accepts. |
| [`shadergen info`](#shadergen-info) | Prints what compiled shaders hold and what their microcode uses. |
| [`shadergen disasm`](#shadergen-disasm) | Prints the microcode disassembly of compiled shaders. |
| [`shadergen hlsl`](#shadergen-hlsl) | Translates compiled shaders to HLSL. |
| [`shadergen build`](#shadergen-build) | Translates compiled shaders to HLSL and compiles them with DXC. |
| [`shadergen layout`](#shadergen-layout) | Writes a commented shader layout file that holds every key at its reference value. |
| [`vfs dump`](#vfs-dump) | Extracts a container file to a folder. |
| [`recompile-tests`](../contributing.md#recompile-tests) | Writes recompiler tests from PowerPC test programs. Used only to develop the SDK. |

## Global Options

Global options go before or after the command name.

| Option | Meaning |
|---|---|
| `--version` | Prints the SDK version and the license of the tool, and exits. |
| `--log-level LEVEL` | Sets the log level to `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` or `off`, in any letter case. The default is `info`. |
| `--log-file PATH` | Appends the log to this file in addition to the terminal. |
| `-v`, `--verbose` | Sets the level to `trace`. Overrides `--log-level`. |
| `-f`, `--force` | With `init`, replaces an existing `CMakeLists.txt`, `CMakePresets.json` and manifest. With `codegen`, regenerates when nothing changed (see [Steps](#steps)), and writes the output when validation fails. The validation errors are then logged as warnings, and the generated code can end the program at runtime (see [Codegen Pipeline](../codegen/codegen-pipeline.md#steps)). |

With neither `--log-level` nor `--verbose`, the tool shows its own lines at `info` and the lines of the SDK libraries at `warn` and above. `--log-level info` shows both at `info`. An unknown level exits with code 64 before the command runs, unless `--verbose` is passed. See [Logging](../app/logging.md#levels) for the levels.

### Output and Exit Code

- The tool writes its log to standard error, in color when standard error is a terminal and `NO_COLOR` is not set.
- The exit code is 0 on success, 64 for a command line error and 1 for a failed command. See [Exit Codes](errors.md#exit-codes).

## `codegen`

Writes the C++ for the binaries that a [project manifest](manifest.md) lists. See [Codegen Pipeline](../codegen/codegen-pipeline.md) for what it does.

```
rexglue codegen [config] [options]
```

| Argument | Meaning |
|---|---|
| `config` | Points to the manifest file. If it is omitted, codegen searches (see [Finding the manifest](#finding-the-manifest)). |
| `--target NAME` | Processes only the DLL modules that the options list, and the entrypoint. Can be repeated. Without `--target`, every DLL module of the manifest is processed, which is what the project build does. See [Targets](#targets). |
| `--ignore-stamp` | Regenerates even when the inputs match the stamp from the last run. |
| `--depfile PATH` | Writes the inputs of the run to this file in make syntax. Without it no file is written. |
| `--threads N` | Sets how many threads generate the function bodies, from 0 to 1024. With the default, 0, codegen uses the hardware thread count. The generated files are the same for every value, so a change does not regenerate. |

### Finding the Manifest

Without `config`, codegen searches the current folder only, in two passes. It takes the one file whose name ends in `_manifest.toml`. When there is none, it takes the one other `.toml` file.

```mermaid
flowchart TD
    A{"*_manifest.toml files"} -->|one| use["Use it"]
    A -->|several| err["Error"]
    A -->|none| B{"Other .toml files"}
    B -->|one| use
    B -->|several| err
    B -->|none| none["No manifest found"]
```

- With several candidates in a pass, codegen fails with `Multiple *_manifest.toml files` or `Multiple .toml files`. Pass the manifest path.
- With no `.toml` file, codegen fails with `No manifest .toml found`.
- The chosen file must have a `[project]` table.

### Targets

`--target` selects a DLL module by its target name. The target name is the file name of the module without its extension, with each `.` and space replaced by `_`, in its original case. For `Game.Core.dll` the target name is `Game_Core`.

### Limits

The limits bound the analysis passes and the size of the output files.

- A pass that reaches its limit stops with the functions it has found so far.
- For a function over one of the exception limits, codegen does not use the exception data of that function.
- A changed limit makes the next run regenerate every binary.
- The project build passes only `--max_file_size_bytes`, from the CMake variable `REXGLUE_RECOMP_MAX_FILE_SIZE`.

| Option | Default | Range | Meaning |
|---|---|---|---|
| `--max_discovery_iterations` | 1000 | 1 to 100000 | Maximum number of passes that find functions. |
| `--max_vtable_iterations` | 100 | 1 to 100000 | Maximum number of passes that find functions through vtables. |
| `--max_resolve_iterations` | 100 | 1 to 100000 | Maximum number of passes that resolve pending functions in the merge step. |
| `--backward_scan_limit` | 64 | 1 to 10000 | Instructions scanned backward to find a jump table base. |
| `--max_jump_table_entries` | 512 | 1 to 100000 | Largest number of entries read from a jump table with no range check on its index. |
| `--max_file_size_bytes` | 1048576 | 65536 to 67108864 | Largest generated source file in bytes. |
| `--max_eh_states` | 100 | 1 to 100000 | Largest number of C++ exception states of one function. |
| `--max_eh_try_blocks` | 50 | 1 to 100000 | Largest number of C++ try blocks of one function. |
| `--max_eh_ip_map_entries` | 200 | 1 to 100000 | Largest number of entries in the map from instruction address to exception state of one function. |
| `--max_seh_scope_entries` | 100 | 1 to 100000 | Largest number of SEH scope table entries of one function. |

### Steps

1. When the manifest has a [`[shaders]`](manifest.md#shaders) section, builds the shader cache first, as [`shadergen build`](#shadergen-build) does, unless nothing changed since the last run.
2. Skips each binary whose manifest settings, input files, limits and SDK version are unchanged since the last run, and whose generated files all exist. `--ignore-stamp` and `--force` turn off the skip.
3. Analyzes each binary that is not skipped. If validation fails, codegen stops before it writes any generated file, unless `--force` is passed.
4. Writes the files of each analyzed binary. A file whose content is unchanged keeps its time stamp. Codegen removes the generated files that the run no longer writes.
5. Writes the stamp files.
    - `codegen.stamp`, in each output folder, holds the fingerprint of the inputs of that binary and the list of its files. Step 2 reads it.
    - `codegen.build.stamp` holds the fingerprints of all binaries. It is in the entrypoint folder, or in the top level output folder of a manifest with [variants](manifest.md#variants). It is the output file of the build rule.
    - With `--depfile PATH`, the inputs of the run are written to that file in make syntax, as dependencies of `codegen.build.stamp`. The project build passes a file in the build folder.
6. Scans the `src` folder next to the manifest, and lists each file and line that includes a header that this run removed.
7. Writes the SDK version into `[project].sdk_version` and logs a summary, such as:

    ```
    Codegen summary: 12 written, 3 unchanged, 0 deleted, 1 module(s) up to date
    ```

    The last count is the number of binaries that step 1 skipped.

## `init`

Creates a project. The entrypoint XEX can go into the project after `init`, before the first build.

```
rexglue init --project-name NAME [--project-root PATH] [options]
```

| Option | Meaning |
|---|---|
| `--project-name NAME` | Required. Sets `[project].name`. The name starts with a letter and contains only letters, digits and `_`. |
| `--xex-path PATH` | Points to an existing entrypoint XEX inside the game root. Without it, the manifest names `default.xex` in the game root, a file you copy there before the first build. |
| `--game-root PATH` | Points to an existing game assets folder. Without it, the game root is the folder of `--xex-path`, or the `assets` folder of the project when `--xex-path` is not given. |
| `--project-root PATH` | Sets the folder to create the project in. `init` creates the folder when it does not exist. The default is the current directory. |
| `--scan-dll` | Scans the game root and its subfolders for `.dll` files and adds each one as a `[[modules]]` entry. The game root must exist. |
| `--library-folder NAME` | Makes the build put the libraries in this folder beside the executable, by writing [`LIBRARY_FOLDER`](cmake.md#library-folder) to `CMakeLists.txt`. Without it they go next to the executable. |
| `--template-dir PATH` | Points to a folder of `.inja` template files. A file replaces the built in template with the same path, such as `init/manifest_module.inja`, for the files that `init` writes. For codegen, set `template_dir` in the manifest. |

The manifest holds the XEX, the game root and each DLL as paths relative to the project folder. When one of them has no relative path, such as a file on another disk, `init` fails with an error that gives the file and the project folder, and writes nothing.

`init` writes these files, shown for the project name `foobar`:

| File | Content |
|---|---|
| `CMakeLists.txt` | The build script of the project |
| `CMakePresets.json` | The configure and build presets |
| `foobar_manifest.toml` | The [project manifest](manifest.md) |
| `src/main.cpp` | The app class and the entry macro |
| `src/foobar_hooks.cpp` | The file for your hooks, which includes the generated function declarations |

- If any of the first three exists, `init` lists the existing files and writes nothing. With `--force` it replaces them.
- `init` never replaces an existing file under `src`.

- `CMakePresets.json` defines the configure presets `win-amd64`, `win-arm64`, `linux-amd64`, `linux-arm64`, `mac-amd64` and `mac-arm64`.
- Each configure preset has `-debug`, `-release` and `-relwithdebinfo` build presets.

The presets contain no paths from your machine, and the same project builds on any machine. CMake finds an installed SDK through `CMAKE_PREFIX_PATH` and then through the user package registry that the install fills. What `init` does depends on where `rexglue` ran from:

| `rexglue` ran from | What `init` does |
|---|---|
| An installed SDK that the user package registry lists | Nothing. CMake finds the SDK. |
| An installed SDK that the registry does not list | Prints the folder, with the `CMAKE_PREFIX_PATH` environment variable and the `-DCMAKE_PREFIX_PATH=<folder>` argument to use. |
| A build in an SDK source tree inside the project, such as a submodule | Sets `REXSDK_DIR` to `${sourceDir}/<folder>` in the presets. The project then builds the SDK from source on every clone. |
| A build in an SDK source tree outside the project | Leaves `REXSDK_DIR` out of the presets, and prints the folder and the `-DREXSDK_DIR=<folder>` argument to use. |

`init` reads the registry and never writes to it. See [SDK Discovery](cmake.md#sdk-discovery).

## `init module`

Adds a DLL module to an existing manifest.

```
rexglue init module --xex-path PATH --guest-path PATH [--project-root PATH]
```

| Option | Meaning |
|---|---|
| `--project-root PATH` | Points to the project folder that contains the manifest. Without it, the command finds the manifest as [Manifest Search in Parent Folders](#manifest-search-in-parent-folders) explains. |
| `--xex-path PATH` | Required. Points to the DLL file. A relative path starts from the current directory. |
| `--guest-path PATH` | Required. Sets the path that guest code passes when it loads the module. |

The command appends a `[[modules]]` entry with `guest_path`, `file_path`, `out_directory_path` and `includes = []`. The `file_path` of the DLL is relative to the manifest folder. A manifest with [variants](../codegen/variants.md) takes no DLL modules, and the command refuses it.

- The output folder is `generated/` and the module name. The module name is the DLL file name without its extension, in lower case, with each `.` and space replaced by `_`. This lower case name is only the folder name. `--target` takes the [target name](#targets), which keeps the case of the file name.
- The guest path must be unique (see [Files and Identity](manifest.md#files-and-identity)).
- If an entry with the same `file_path` or `guest_path` exists, nothing changes.
- `rexglue init --template-dir PATH module ...` writes the module entry with the templates of that folder.

### Manifest Search in Parent Folders

`init module` without `--project-root` and `init achievements` without a XEX path search the current directory for the manifest, then each parent folder up to the root folder. The search stops at the first folder with a manifest.

- A `.toml` file whose name ends in `_manifest`, such as `foobar_manifest.toml`, is the manifest.
- In a folder without one, a `.toml` file with a `[project]` table is the manifest.
- Two such files in one folder end the command with an error.
- A folder the command cannot read is skipped.

With `--project-root`, `init module` reads only that folder.

## `init achievements`

Reads the achievements that a XEX holds in its resources, and writes them with their icons.

```
rexglue init achievements [xex_path] [output_dir] [--output-dir PATH] [--language ID]
```

| Argument | Meaning |
|---|---|
| `xex_path` | Points to the XEX to read. Without it, the command reads the entrypoint of the project manifest, found as [Manifest Search in Parent Folders](#manifest-search-in-parent-folders) explains. A manifest with [variants](../codegen/variants.md) has no single entrypoint, and the command then asks for the XEX path. |
| `output_dir`, `--output-dir PATH` | Sets the [output folder](#achievement-output). |
| `--language ID` | Selects the language of the strings. The default is `1`. |

When the game root of the manifest is a package or a disc image, the command reads the entrypoint inside the image.

### Achievement Output

The command writes `achievements.toml` and an `icons` folder into the output folder. The icons of the achievements are `icons/<image_id>.png`, and the game icon is `icons/title.png`. Existing files with the same names are overwritten.

- With the XEX from the manifest, the output folder is `metadata` in the manifest folder. The project build embeds the icons from `metadata/icons` (see [`rexglue_setup_target`](cmake.md#rexglue_setup_target)).
- With a XEX path, the output folder is `metadata` beside the XEX.
- `output_dir` or `--output-dir` sets another folder. A relative path starts from the current directory.

### Achievement Languages

For an ID outside the table (10 is unused), or a language without strings in the XEX, the command uses the default language of the XEX.

| ID | Language |
|---|---|
| 1 | English |
| 2 | Japanese |
| 3 | German |
| 4 | French |
| 5 | Spanish |
| 6 | Italian |
| 7 | Korean |
| 8 | Traditional Chinese |
| 9 | Portuguese |
| 11 | Polish |
| 12 | Russian |
| 13 | Swedish |
| 14 | Turkish |
| 15 | Norwegian |
| 16 | Dutch |
| 17 | Simplified Chinese |

### Achievement File Format

The command writes `achievements.toml` with one `[[achievements]]` table per achievement.

| Key | Value |
|---|---|
| `id` | The achievement ID |
| `label` | The name |
| `description` | The description |
| `unachieved_description` | The description shown while the achievement is locked |
| `gamerscore` | The score the achievement awards |
| `image_id` | The icon ID |
| `icon_path` | The icon file path, `icons/<image_id>.png` |
| `flags` | The raw flag value of the achievement entry in the XEX |

## `list shim`

Prints the names of the library routines that the [`[shim]` table](manifest.md#shim) accepts, with their groups. See [Shims](../runtime/shims.md) for what each group does.

```
rexglue list shim [--group NAME] [--json]
```

| Option | Meaning |
|---|---|
| `--group NAME` | Lists one group only. |
| `--json` | Prints an array of objects with `name`, `group`, `stub`, `requires_heap` and `description`. `stub` is true when the shim returns success without doing the work, and `requires_heap` is true when it needs the shim heap initialized. |

## `shadergen info`

Reads compiled Xbox 360 shaders and prints what each one holds. A compiled shader is a container that carries the microcode, a constant table, literal definitions and the vertex and interpolator lists.

```
rexglue shadergen info <path>
```

| Argument | Meaning |
|---|---|
| `path` | Points to a file that holds compiled shaders, or to a folder that is searched recursively. See [Shader Input](#shader-input). |

For each shader the command prints the hash, the type (vertex or pixel) and the container tables. It then prints what the analysis of the microcode found:

- The float constants read, as a count and as ranges of register indexes.
- Whether any operand uses relative addressing, and how many.
- The bool and loop constants used.
- The texture bindings, with the fetch slot, the name of the sampler and the dimension.
- The vertex bindings, with the fetch slot, the stride and the format and offset of each attribute.
- How many vertex fetches are not bound to a declaration. A compiled vertex shader carries no format, offset or stride in its fetch instructions, because the game fills them in when it binds the shader to a vertex declaration, so an unbound fetch prints "format not set" and its binding has stride 0.
- Whether the shader uses mini fetch, memory export, kill, depth write, point size write, call or return, loops, predicated exec, predicated break or dynamic register indexing.
- Two cross checks against the container. They count the float registers the microcode reads that have no constant table entry and no literal, and the vertex fetches whose address has no vertex element.

Each float literal prints its register, its value and its 32 bit pattern in hexadecimal. A [layout rule](shader-layout.md#look-rules) selects a shader by its hash or its [name](shader-layout.md#shader-names), and a literal by its register and component, such as `c7.x`.

The layout of the bool literal list is not verified, so the command prints only its entry count.

The hash is the XXH3 64 hash of the container bytes, from the first byte for the virtual size plus the physical size from the header. A project computes the same hash with [`GetShaderHash`](#shader-cache).

After a folder or a file with several shaders the command prints a summary with the number of shaders, the number that use each feature above, and the totals of the two cross checks. Files are read in path order and the output has a fixed order, so two runs can be compared with a diff.

A file that cannot be read is reported with its path and the error, and the run continues. The exit code is nonzero when any file failed.

### Shader Input

The commands that read shaders, and the [`[shaders]`](manifest.md#shaders) section of the manifest, search every input file for compiled shaders. A file can hold one shader or many, such as a file with a single shader, an archive of the game or a XEX file. All of them follow the same rules.

- The search finds a shader that is stored whole and uncompressed at a multiple of 4 bytes. Extract the shaders of a compressed archive to files first.
- A XEX file is decrypted and unpacked before the search. It is recognized by its content, with any file extension. A XEX file that cannot be decoded is an error. A XEX patch holds no image and no shaders.
- A file that holds no shader is skipped and counted in a folder, and is an error as the `path`.
- A place that starts as a compiled shader does and cannot be read as one gives a warning.

For a file with several shaders the command prints a line with their number:

```
shaders.pkg: 12 shaders
```

In the output, a shader that starts its file and is the only one in it has the name of the file. Any other shader has the name of the file and its position, such as `shaders.pkg@0x000000A8`. The position in a XEX file is the guest address, such as `default.xex@0x82001000`.

## `shadergen disasm`

Prints the microcode disassembly of compiled shaders.

```
rexglue shadergen disasm <path> [--output PATH]
```

| Argument | Meaning |
|---|---|
| `path` | Points to a file that holds compiled shaders, or to a folder that is searched recursively. See [Shader Input](#shader-input). |
| `--output PATH` | For a file with one shader, writes the disassembly to this file. For a file with several shaders or a folder, writes one text file per shader, named by its hash, to this folder. Without it the disassembly goes to the terminal. |

A file that cannot be read is reported as for `shadergen info`.

## `shadergen hlsl`

Translates compiled shaders to HLSL text that DXC builds for Direct3D 12 and for Vulkan.

```
rexglue shadergen hlsl <path> --output FOLDER [--layout FILE]
```

| Argument | Meaning |
|---|---|
| `path` | Points to a file that holds compiled shaders, or to a folder that is searched recursively. See [Shader Input](#shader-input). |
| `--output FOLDER` | Writes the results to this folder. Required. |
| `--layout FILE` | Reads the shader binding layout from this TOML file. Without it the command uses the reference layout. See [Shader Binding Layout](shader-layout.md). |

The command writes one `.hlsl` file per shader, named by its hash, and beside them the [files of the reference header](shader-layout.md#names-the-header-provides) and the [shared constants](shader-layout.md#shared-constants) file `shared_constants.hlsli`. Each `.hlsl` file includes the header that the `header` key of the layout names, or the arithmetic file of the reference header when it needs no more.

A shader that uses a feature the back end does not translate is refused. The command prints a warning with the hash, the place and the feature, and goes on without the shader. See [What the Back End Does Not Translate](shader-layout.md#what-the-back-end-does-not-translate). A run can find the same shader in several places. The command translates and writes a shader once for each hash and skips the repeats. When two shaders have the same hash and a different content, the command names both and fails. After the run the command prints a summary with the number of shaders read, the number of repeated shaders, the number of distinct shaders written, the number refused and a count for each feature. The exit code is nonzero when a file cannot be read or written.

The summary has one line for each rule of the layout with the number of shaders it applied to and the number of rewrites it made. A rule that matched nothing is marked `unused`. A [texture class](shader-layout.md#texture-classes) has a line of the same form, with a line below it for the fetches that have no function for the class and one for the fetches past the limit. A rule that fails a check makes the exit code nonzero. See [Rule Checks](shader-layout.md#rule-checks).

## `shadergen build`

Translates compiled shaders to HLSL as `shadergen hlsl` does, then compiles the HLSL with DXC.

```
rexglue shadergen build <path> --output FOLDER [--layout FILE] [--include-directory DIR]... [--target TARGET]... [--dxc-directory DIR] [--emit-hlsl FOLDER]
```

| Argument | Meaning |
|---|---|
| `path` | Points to a file that holds compiled shaders, or to a folder that is searched recursively. See [Shader Input](#shader-input). |
| `--output FOLDER` | Receives `shader_cache.cpp`, the C++ file of the [shader cache](#shader-cache), its two binary files and `shared_constants.h`, the C++ header of the [shared constants](shader-layout.md#shared-constants). Required. |
| `--layout FILE` | Reads the shader binding layout from this TOML file. Without it the command uses the reference layout. The `[compile]` tables of the layout set the profiles and the DXC arguments. See [Compile](shader-layout.md#compile). |
| `--include-directory DIR` | A folder DXC searches for `#include` files. Repeat the option for more folders. |
| `--target TARGET` | `dxil` or `spirv`. Repeat the option for both. Without it both are built. |
| `--dxc-directory DIR` | The folder searched first for the `dxc` executable. |
| `--emit-hlsl FOLDER` | Keeps the translated HLSL files, named by hash, the files of the reference header and `shared_constants.hlsli` in this folder. |

The command serves each file of the reference header unless an include directory holds a file of that name. See the [`header` key](shader-layout.md#keys).

The command runs the `dxc` executable as a separate process, as many at a time as the machine has hardware threads. The SDK includes no DXC. A project needs a `dxc`, from the Vulkan SDK or of its own. The command looks in the folder given with `--dxc-directory`, then in the `Bin` folder of the Vulkan SDK that `VULKAN_SDK` names (`bin` on Linux and macOS), then in the folders of the path. When none has it, the error lists the places searched.

Each process gets the translated HLSL as a file in a temporary folder inside the output folder, and the command removes the folder at the end. The object comes back through `-Fo`. DXC writes only the list of included files when it is given `-MF`, so the command runs `dxc` twice for each object, first for the object and then for the list. A process that crashes, runs longer than ten minutes or exits with an error fails that shader, and the message names the hash, the target and the exit status or the output of `dxc`.

The command prints the text of `dxc --version`, the path of the `dxc` that ran, the targets, the number of shaders compiled, the number of objects for each target and the hash and stage of each shader. With [`alpha_test_variants`](shader-layout.md#shaders-without-the-alpha-test) in the layout, it prints the number of shaders that have two objects. The cache holds one entry for each hash, and the summary counts the shaders read and the distinct shaders separately. A shader that DXC refuses is reported with its hash, the target and the diagnostics of DXC, and the command goes on with the others. The exit code is nonzero when DXC refuses a shader. The cache has no entry for a shader that the translation refuses.

### Shader Cache

`shader_cache.cpp` defines the shader cache declared in `rex/xenos/shader_cache.h`. It holds one entry for each shader that compiled. An entry holds the hash, the stage, the offset and size of each decoded object, and the vertex inputs the shader [reads from their buffers](shader-layout.md#vertex-buffer-reads). The entries are sorted by hash, and each decoded object starts at a multiple of 4 bytes. A pixel shader with the alpha test has two objects for each target when the layout sets [`alpha_test_variants`](shader-layout.md#shaders-without-the-alpha-test).

The objects themselves are in two binary files beside it, `shader_cache_dxil.bin` and `shader_cache_spirv.bin`. The source pulls them in with `#embed`. Each file is compressed with zstd, and the SPIR-V objects are encoded with smol-v before that (see [Third Party](../appendix/third-party.md)). The build decodes each encoded SPIR-V object, and fails when the result differs from the output of DXC. A target that was not built has an empty file. The compiler lists both files as dependencies of the source, so a build recompiles the cache when they change. One version of `rexglue` gives the same three files for the same shaders, and a project keeps them together. The source checks the cache format of the SDK it compiles against, and a source from a `rexglue` with another format fails to compile with a message to run codegen again.

A project links the file into its executable and reads the cache through `REX_SHADER_CACHE()`:

```cpp
#include <rex/xenos/shader_cache.h>

const rex::xenos::ShaderCache& cache = REX_SHADER_CACHE();
rex::Result<rex::xenos::ShaderObjects> objects = cache.LoadSPIRV();
if (objects) {
  if (const rex::xenos::ShaderCacheEntry* entry = cache.FindEntry(hash)) {
    std::span<const rex::u8> spirv = objects->Get(*entry);
  }
}
```

`LoadSPIRV` and `LoadDXIL` decode every object of one target and return them as a `ShaderObjects`. A load returns an error when the embedded bytes are damaged or do not match the entries. Each call decodes the target again, and the bytes that `Get` returns are valid until the `ShaderObjects` is destroyed. A project loads a target once and keeps the result while it uses the objects.

For a shader with two objects, `Get(entry)` returns the object with the alpha test and `Get(entry, false)` the object without it. For a shader with one object, both return that object. A host calls the second form for the draws that have the alpha test off:

```cpp
std::span<const rex::u8> spirv = objects->Get(*entry, alpha_test_enabled);
```

`rex::xenos::GetShaderHash` returns the hash of a compiled shader file, the value `FindEntry` takes. It reads the size from the file header, so data after the shader in the same buffer does not change the hash. `FindEntry` returns null for a hash the cache lacks. `Get` returns an empty span for an object of a target that was not built. A project that builds no shaders does not link the file, and must not use the macro.

## `shadergen layout`

Writes a shader binding layout file for `shadergen hlsl --layout`.

```
rexglue shadergen layout --output FILE [--force]
```

| Option | Meaning |
|---|---|
| `--output FILE` | The layout file to write. Required. |
| `--force` | Overwrites the file if it exists. Without it an existing file is an error and the command leaves it as it is. |

The file holds every key the layout accepts at its reference value, so it gives the reference layout as it is. Each key has a one line comment above it on what it does and which placeholders its expression takes. The tables that are empty by default (`[shader_names]`, `[[compare_fetch]]`, `[[literal_rule]]`, `[[exact_texture]]`, `[[fetch_constant_texture]]`, `[[texture_class]]` and `[[vertex_input_override]]`) are examples in comments, and so is the reference `[[vertex_input]]` table, because a table in the file is [checked](shader-layout.md#rule-checks) against the shaders of a run. A project edits the file and deletes the keys it does not change. See [Shader Binding Layout](shader-layout.md).

## `vfs dump`

Extracts an STFS, SVOD or GDFX container file to a folder.

```
rexglue vfs dump <source> <destination>
```

| Argument | Meaning |
|---|---|
| `source` | Points to an STFS, SVOD or GDFX container file, or a folder that contains one. |
| `destination` | Points to the folder to extract into. |

Before it extracts, the command prints the container type, the node count and the total size in bytes.

## License

The `rexglue` tool is distributed under GPL 2.0 or later. A game built with the SDK does not link its code. See [The rexglue Tool and the GPL](../appendix/third-party.md#the-rexglue-tool-and-the-gpl) for the reason, the license files of the install and the source.
