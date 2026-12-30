# Command Line

`rexglue` is the command line tool of the SDK. It creates projects, recompiles their XEX files to C++, translates shaders and extracts game files.

The SDK installs the tool in its `bin` folder. See [Getting Started](../getting-started.md#build-and-install-the-sdk) to install the SDK and add the folder to your `PATH`. An SDK package for Android has the tool in `host/bin`.

An install of the RelWithDebInfo configuration names the tool `rexgluerd`. An install of the Debug configuration does not include the tool.

```
rexglue [global options] <command> [options]
```

| Command | Purpose |
|---|---|
| [`init`](#init) | Creates a project. |
| [`init module`](#init-module) | Adds a DLL module to a project. |
| [`init achievements`](#init-achievements) | Writes the achievements and icons of a XEX to files. |
| [`codegen`](#codegen) | Recompiles the binaries of a project to C++. The project build runs this command for you. |
| [`list shim`](#list-shim) | Lists the library routines that the SDK can replace. |
| [`shadergen info`](#shadergen-info) | Prints the contents of compiled shaders. |
| [`shadergen disasm`](#shadergen-disasm) | Prints the disassembly of compiled shaders. |
| [`shadergen hlsl`](#shadergen-hlsl) | Translates compiled shaders to HLSL. |
| [`shadergen build`](#shadergen-build) | Translates compiled shaders and builds a shader cache. |
| [`shadergen layout`](#shadergen-layout) | Writes a shader layout file to edit. |
| [`vfs dump`](#vfs-dump) | Extracts a package or disc image to a folder. |

The tool has one more command, `recompile-tests`, for work on the SDK itself. See [Contributing](../contributing/index.md#recompile-tests).

## Global Options

You can write global options before or after the command name.

| Option | Description |
|---|---|
| `--version` | Prints the SDK version and the license of the tool, and exits. |
| `--log-level LEVEL` | Sets the log level to `trace`, `dev`, `debug`, `info`, `warn`, `error`, `critical` or `off`. The default is `info`. See [Logging](../app/logging.md#levels). |
| `--log-file PATH` | Appends the log to this file in addition to the terminal. |
| `-v`, `--verbose` | Sets the log level to `trace` and overrides `--log-level`. |
| `-f`, `--force` | Replaces existing project files with `init`. With `codegen`, generates all code again and writes it even if validation fails. |

By default, the tool shows its own messages at level `info` and messages from the SDK libraries at level `warn`. Pass `--log-level info` to show both at `info`.

### Output and Exit Code

The tool writes its log to standard error. The results of `list shim` and the `shadergen` commands go to standard output. To turn off colors, set the `NO_COLOR` environment variable to any value that is not empty.

The exit code is 0 on success, 64 for an error on the command line and 1 when the command fails. See [Exit Codes](errors.md#exit-codes).

## `init`

Creates a project folder with a manifest, the CMake files and a first source file.

```
rexglue init --project-name NAME [--project-root PATH] [options]
```

| Option | Description |
|---|---|
| `--project-name NAME` | Required. The name of the project. It starts with a letter and contains only letters, digits and `_`. |
| `--project-root PATH` | The folder to create the project in. The default is the current folder. The command creates the folder if it does not exist. |
| `--xex-path PATH` | The main XEX of the game. The file must exist and be inside the game root. Without this option, the manifest uses `default.xex` in the game root, and you can copy the file there later. |
| `--game-root PATH` | An existing folder that contains the game files. The default is the folder of `--xex-path`, or `assets` in the project when you do not pass `--xex-path`. |
| `--scan-dll` | Adds every `.dll` file in the game root and its subfolders to the manifest as a DLL module. The game root must exist. |
| `--library-folder NAME` | Puts the libraries of the program in this folder beside the executable. The command writes [`LIBRARY_FOLDER`](cmake.md#library-folder) to `CMakeLists.txt`. |
| `--template-dir PATH` | A folder of `.inja` templates. Each file replaces the built in template with the same path, such as `init/manifest_module.inja`. This option affects only the files that `init` writes. |

For example, this command creates the project `foobar` in a new folder:

```
rexglue init --project-name foobar --project-root foobar
```

The command writes these files:

| File | Contents |
|---|---|
| `foobar_manifest.toml` | The [project manifest](manifest.md) |
| `CMakeLists.txt` | The build script |
| `CMakePresets.json` | Configure presets for Windows, Linux and macOS, with debug, release and relwithdebinfo build presets for each |
| `src/main.cpp` | The app class and the entry point of the program |
| `src/foobar_hooks.cpp` | The source file for your hooks |

If the manifest or one of the CMake files exists, `init` lists the existing files and writes nothing. Pass `--force` to replace them. The command never replaces a file in `src`.

The manifest stores all paths relative to the project folder. On Windows, the project and the game files must be on the same disk. Otherwise the command fails and writes nothing.

### How the Project Finds the SDK

The project files contain no paths from your machine. The location of the `rexglue` tool that you run determines how the project finds the SDK:

| Location of the tool | Result |
|---|---|
| An installed SDK that is registered with CMake | CMake finds the SDK without any setup. |
| An installed SDK that is not registered | The command prints the `CMAKE_PREFIX_PATH` value to pass when you configure. |
| An SDK source tree inside the project, such as a submodule | The presets set `REXSDK_DIR` to the source tree. The project builds the SDK from source. |
| An SDK source tree outside the project | The command prints the `REXSDK_DIR` value to pass when you configure. |

See [Finding the SDK](cmake.md#sdk-discovery) for details.

## `init module`

Adds a DLL module to the manifest of an existing project. A DLL module is another XEX that the game loads while it runs.

```
rexglue init module --xex-path PATH --guest-path PATH [--project-root PATH]
```

| Option | Description |
|---|---|
| `--xex-path PATH` | Required. The DLL file. A relative path starts at the current folder. |
| `--guest-path PATH` | Required. The path that the game uses to load the module, such as `game:\plugins\foo.dll`. |
| `--project-root PATH` | The folder that contains the manifest. Without this option, the command [searches for the manifest](#manifest-search-in-parent-folders). |

For example:

```
rexglue init module --xex-path assets/plugins/foo.dll --guest-path "game:\plugins\foo.dll"
```

The command appends a `[[modules]]` entry to the manifest. The generated code goes to `generated/` and the file name without its extension, in lowercase, with each `.` and space replaced by `_`. The example writes to `generated/foo`.

If the manifest has an entry with the same file or guest path, the command changes nothing. A manifest with [variants](../codegen/variants.md) cannot have DLL modules, and the command fails.

To use your own template for the entry, pass `--template-dir` to `init` before `module`:

```
rexglue init --template-dir templates module --xex-path assets/plugins/foo.dll --guest-path "game:\plugins\foo.dll"
```

### Manifest Search in Parent Folders

`init module` and `init achievements` can find the manifest without a path. They search the current folder and then each parent folder, and stop at the first folder that contains a manifest.

In each folder, a file whose name ends in `_manifest.toml` is the manifest. If there is none, a `.toml` file with a `[project]` table is the manifest. Two matches in one folder are an error.

## `init achievements`

Reads the achievements from the resources of a XEX and writes them, with their icons, to files that you can use in your project.

```
rexglue init achievements [xex_path] [output_dir] [--output-dir PATH] [--language ID]
```

| Argument | Description |
|---|---|
| `xex_path` | The XEX to read. The default is the main XEX of the project, and the command [searches for the manifest](#manifest-search-in-parent-folders). The path is required if the manifest has [variants](../codegen/variants.md). |
| `output_dir`, `--output-dir PATH` | The output folder. The default is `metadata` in the folder of the manifest, or `metadata` beside the XEX if you pass `xex_path`. |
| `--language ID` | The [language](#achievement-languages) of the text. The default is `1`, English. |

If `game_root` in the manifest is a package or disc image, the command reads the main XEX inside it. You do not need to extract the image.

The output folder receives `achievements.toml` and an `icons` folder with one `<image_id>.png` for each achievement icon and `title.png` for the game icon. Existing files with these names are overwritten. The project build embeds the icons from `metadata/icons` into the program (see [`rexglue_setup_target`](cmake.md#rexglue_setup_target)).

The command fails if the XEX contains no achievement data.

### Achievement File Format

`achievements.toml` contains one `[[achievements]]` table for each achievement.

| Key | Value |
|---|---|
| `id` | Achievement ID |
| `label` | Name |
| `description` | Text for an unlocked achievement |
| `unachieved_description` | Text for a locked achievement |
| `gamerscore` | Points that the achievement awards |
| `image_id` | Icon ID |
| `icon_path` | Path of the icon, `icons/<image_id>.png` |
| `flags` | Flags from the XEX, unchanged |

### Achievement Languages

If the XEX has no text in the language that you select, the command uses the default language of the XEX.

| ID | Language | ID | Language |
|---|---|---|---|
| 1 | English | 9 | Portuguese |
| 2 | Japanese | 11 | Polish |
| 3 | German | 12 | Russian |
| 4 | French | 13 | Swedish |
| 5 | Spanish | 14 | Turkish |
| 6 | Italian | 15 | Norwegian |
| 7 | Korean | 16 | Dutch |
| 8 | Traditional Chinese | 17 | Simplified Chinese |

## `codegen`

Recompiles the binaries that a [project manifest](manifest.md) lists and writes the C++ code. The project build runs this command when an input changes. Run it yourself to see the result of a manifest change without a build. See [Code Generation](../codegen/index.md) for how the recompilation works.

```
rexglue codegen [config] [options]
```

| Argument | Description |
|---|---|
| `config` | The manifest file. Without it, the command [searches the current folder](#finding-the-manifest). |
| `--target NAME` | Processes the main XEX and only this DLL module. Repeat the option for more modules. Without it, all modules are processed. See [Targets](#targets). |
| `--ignore-stamp` | Generates all code again, even if no input changed. |
| `--threads N` | The number of threads that generate code, from 0 to 1024. The default, 0, selects one thread for each hardware thread. The result does not depend on this value. |
| `--depfile PATH` | Writes the input files of the run to this file in make syntax, for use by a build system. |

After a successful run, the command prints a summary:

```
Codegen summary: 12 written, 3 unchanged, 0 deleted, 1 module(s) up to date
```

The first three numbers count generated files. The last one counts the binaries that were skipped because no input changed.

### Finding the Manifest

Without a path, `codegen` looks in the current folder and does not search parent folders. It uses the file whose name ends in `_manifest.toml`. If there is none, it uses the only other `.toml` file. The file must have a `[project]` table.

| Message | Solution |
|---|---|
| `Multiple *_manifest.toml files in` or `Multiple .toml files in` | Pass the path of the manifest. |
| `No manifest .toml found in` | Change to the project folder, or pass the path of the manifest. |

### Targets

The target name of a DLL module is its file name without the extension, with each `.` and space replaced by `_`. Letter case is kept. For `Game.Core.dll`, the target name is `Game_Core`:

```
rexglue codegen --target Game_Core
```

An unknown name fails with `Unknown --target value(s)`.

### Steps

A run has these steps:

1. Reads the modules of the program from `program_modules.txt` in the output folder, which the CMake configure step writes.
2. Builds the shader cache, if the manifest has a [`[shaders]`](manifest.md#shaders) section and an input of the cache changed.
3. Skips each binary whose inputs did not change and whose generated files all exist. See [Incremental Output](../codegen/index.md#incremental-output) for the list of inputs.
4. Analyzes the other binaries. If validation fails or the manifest lacks an entry that the [XD3D renderer](../devices/xd3d.md#setting-up-the-renderer) of the program requires, the command stops and writes no code.
5. Writes the generated files. A file with unchanged content keeps its time stamp, and the compiler does not build it again. Generated files that are no longer needed are removed.
6. Searches `src` for includes of headers that were removed, and lists each file and line.
7. Writes the SDK version to `[project].sdk_version` in the manifest.

`--ignore-stamp` and `--force` turn off the skip in steps 2 and 3. With `--force`, validation errors in step 4 become warnings, and the code is written. A missing entry for the XD3D renderer remains an error. That code can stop the program when it reaches one of the reported places.

The command keeps the state of the last run in two stamp files. `codegen.stamp` is in the output folder of each binary. `codegen.build.stamp` is in the output folder of the main XEX, or in the top level output folder of a manifest with [variants](manifest.md#variants).

### Limits

Limits bound the analysis and the size of the generated files. The defaults work for most games. Raise a limit when the analysis of a large game misses functions, jump tables or exception data. A changed limit generates all code again.

| Option | Default | Range | Description |
|---|---|---|---|
| `--max-discovery-iterations` | 1000 | 1 to 100000 | Passes that search for functions |
| `--max-vtable-iterations` | 100 | 1 to 100000 | Passes that search for functions through vtables |
| `--max-resolve-iterations` | 100 | 1 to 100000 | Passes that resolve pending functions when functions are merged |
| `--backward-scan-limit` | 64 | 1 to 10000 | Instructions to scan backward for the base of a jump table |
| `--max-jump-table-entries` | 512 | 1 to 100000 | Entries to read from a jump table whose index has no range check |
| `--max-file-size-bytes` | 1048576 | 65536 to 67108864 | Size of a generated source file in bytes |
| `--max-eh-states` | 100 | 1 to 100000 | C++ exception states of a function |
| `--max-eh-try-blocks` | 50 | 1 to 100000 | C++ try blocks of a function |
| `--max-eh-ip-map-entries` | 200 | 1 to 100000 | Entries that map instruction addresses to exception states in a function |
| `--max-seh-scope-entries` | 100 | 1 to 100000 | SEH scope table entries of a function |

When a pass limit is reached, the analysis continues with the functions found up to then. When a function exceeds an exception limit, its exception data is ignored. A single function that is larger than `--max-file-size-bytes` is written to a larger file with a warning.

The project build uses the defaults. To change the file size in a build, set the CMake variable [`REXGLUE_RECOMP_MAX_FILE_SIZE`](cmake.md#cache-variables).

## `list shim`

Lists the library routines that you can replace with SDK functions in the [`[shim]`](manifest.md#shim) table of the manifest. See [Shims](../runtime/shims.md) for what each group does.

```
rexglue list shim [--group NAME] [--json]
```

| Option | Description |
|---|---|
| `--group NAME` | Lists only this group. |
| `--json` | Prints a JSON array. Each object has `name`, `group`, `stub`, `requires_heap` and `description`. |

In the JSON output, `stub` is true for a routine that returns success without doing any work. `requires_heap` is true for a routine that needs the heap shims.

## Shader Input

The `shadergen` commands below take a file or a folder and search it for compiled Xbox 360 shaders. A folder is searched with its subfolders. A file can contain one shader or many, such as a game archive or a XEX. The [`[shaders]`](manifest.md#shaders) section of the manifest follows the same rules.

- Shaders must be uncompressed and start at a multiple of 4 bytes in the file. Extract compressed archives first.
- A XEX is recognized by its contents and is decrypted and decompressed before the search. A XEX that cannot be decoded is an error. A XEX patch contains no shaders.
- A file without shaders is skipped in a folder. If you pass the file itself, it is an error.
- Data that looks like a shader but cannot be read gives a warning.

The output identifies a shader by its file name. If a file contains several shaders, or other data before the shader, the name includes the position of the shader, such as `shaders.pkg@0x000000A8`. For a XEX, the position is the guest address, such as `default.xex@0x82001000`.

Every shader has a hash, the 64 bit XXH3 hash of its container. The container is the file format in which the Xbox 360 compiler stores a shader. Layout rules, output files and the shader cache use the hash to identify the shader. In your program, `rex::xenos::GetShaderHash` returns the same value.

A file that cannot be read is reported and the command continues with the next file. The exit code is then 1.

## `shadergen info`

Prints the contents of compiled shaders and the features that their microcode uses.

```
rexglue shadergen info <path>
```

| Argument | Description |
|---|---|
| `path` | The file or folder to search. See [Shader Input](#shader-input). |

For each shader, the command prints the hash, the type (vertex or pixel) and the tables that the compiler stored with it. It then lists what the microcode uses:

- Float constants, as a count and as register ranges, and the number of operands with relative addressing
- Bool and loop constants
- Texture bindings, with the fetch slot, sampler name and dimension
- Vertex bindings, with the fetch slot, stride, and the format and offset of each attribute
- Features such as memory export, kill, depth output, point size output, loops, calls and predication
- Float registers without a value in the constant table, and vertex fetches without a matching vertex element

A vertex fetch often shows `format not set` and a stride of 0. The game sets the format when it binds the shader to a vertex declaration, so the compiled shader does not contain it.

Each literal constant appears with its register, value and 32 bit pattern. Use the register and component, such as `c7.x`, in a [layout rule](shader-layout.md#look-rules) to select the literal.

For several shaders, the command ends with totals. The order of the output is fixed, and you can compare two runs with a diff tool.

## `shadergen disasm`

Prints the microcode of compiled shaders as text.

```
rexglue shadergen disasm <path> [--output PATH]
```

| Argument | Description |
|---|---|
| `path` | The file or folder to search. See [Shader Input](#shader-input). |
| `--output PATH` | The output file, if `path` is a file with one shader. If `path` is a folder or a file with several shaders, this is the folder that receives one `<hash>.txt` for each shader. Without this option, the text goes to standard output. |

## `shadergen hlsl`

Translates compiled shaders to HLSL. Use it to read the translation. To compile the shaders for your program, use [`shadergen build`](#shadergen-build).

```
rexglue shadergen hlsl <path> --output FOLDER [--layout FILE]
```

| Argument | Description |
|---|---|
| `path` | The file or folder to search. See [Shader Input](#shader-input). |
| `--output FOLDER` | Required. The folder that receives the HLSL files. |
| `--layout FILE` | The [shader binding layout](shader-layout.md) file, which sets where a shader finds its inputs. Without it, the command uses the reference layout, which is the default layout of the SDK. |

The output folder receives one `<hash>.hlsl` for each distinct shader, the [header files](shader-layout.md#names-the-header-provides) that they include, and `shared_constants.hlsli` with the [shared constants](shader-layout.md#shared-constants). The same files serve all targets. Apple's Metal compiler reads them as Metal Shading Language. See [Metal](shader-layout.md#metal).

The command ends with a summary of the shaders that were read, repeated, translated and refused. For each rule of the layout, it shows how often the rule applied, and marks a rule that matched nothing as `unused`.

- A shader that uses a feature without a translation is refused. The command prints `warning: refused <hash> <file>: <reason>` and continues. See [Unsupported Features](shader-layout.md#what-the-back-end-does-not-translate).
- A layout rule that fails a [check](shader-layout.md#rule-checks) makes the command fail. The output folder can then contain files of the failed run.
- Two different shaders with the same hash make the command fail. The error names both files.

## `shadergen build`

Translates compiled shaders as [`shadergen hlsl`](#shadergen-hlsl) does, compiles the HLSL and writes a [shader cache](#shader-cache). The DirectX Shader Compiler (DXC) compiles the `dxil` and `spirv` targets, and Apple's Metal compiler the `metal` target. See [Shaders](../shaders/index.md) for a guide.

```
rexglue shadergen build <path> --output FOLDER [options]
```

| Argument | Description |
|---|---|
| `path` | The file or folder to search. See [Shader Input](#shader-input). |
| `--output FOLDER` | Required. The folder that receives the shader cache and `shared_constants.h`. |
| `--layout FILE` | The [shader binding layout](shader-layout.md) file. Its `[compile]` tables set the [profiles and arguments for DXC](shader-layout.md#compile) and the [arguments for the Metal compiler](shader-layout.md#compile-metal). Without it, the command uses the reference layout. |
| `--target TARGET` | `dxil` for Direct3D 12, `spirv` for Vulkan or `metal` for Metal. Repeat the option for several targets. The default is `dxil` and `spirv`. |
| `--include-directory DIR` | A folder that the compilers search for include files. Repeat the option for more folders. A file here replaces the SDK header with the same name. |
| `--dxc-directory DIR` | The folder to search first for `dxc`. |
| `--emit-hlsl FOLDER` | Keeps the translated HLSL and its headers in this folder. |

The SDK does not include DXC. The command searches for `dxc` in these places, in order:

1. The folder from `--dxc-directory`
2. The `Bin` folder of the Vulkan SDK in the `VULKAN_SDK` environment variable (`bin` on Linux and macOS)
3. The folders in `PATH`

The command searches for DXC only if `dxil` or `spirv` is a target.

The command prints the version and path of each compiler that it used, and the number of compiled shaders for each target. If a compiler cannot compile a shader, or runs longer than ten minutes, the command reports the hash, the target and the output of the compiler, and continues with the other shaders to report all errors.

The command writes no shader cache if a shader fails to compile, an input file cannot be read or a layout rule fails a check. The exit code is then 1.

### Metal Target

The `metal` target needs macOS with the Metal compiler of Xcode. On another system, the command fails with a message that says so.

The command finds the tools with `xcrun`. It uses the SDK in the [`sdk`](shader-layout.md#compile-metal) key of the layout, which is `macosx` by default:

| Query | Result |
|---|---|
| `/usr/bin/xcrun -sdk <sdk> --find metal` | The compiler |
| `/usr/bin/xcrun -sdk <sdk> --find metallib` | The tool that creates a Metal library |
| `/usr/bin/xcrun -sdk <sdk> --show-sdk-path` | The folder of the SDK |
| `/usr/bin/xcrun -sdk <sdk> metal --version` | The version of the compiler |

`xcrun` uses the Xcode that `xcode-select` or the `DEVELOPER_DIR` environment variable selects. If a query fails, the error contains the query and the output of `xcrun`. The command has no option for the folder of the compiler.

For each shader, the command runs the compiler and then `metallib`. The result is a Metal library, which has the content of a `.metallib` file. The compiler reads the same HLSL file as DXC, with the arguments in [Arguments of the Metal Compiler](shader-layout.md#compile-metal). The same shaders, layout and compiler give the same libraries in every run.

The command does not create Metal libraries from SPIR-V. If your program draws only with Metal, select `metal` as the only target. The build then does not need DXC.

### Shader Cache

The shader cache holds the compiled shaders that your program loads at runtime. It consists of these files:

| File | Contents |
|---|---|
| `shader_cache.cpp` | The source file to compile into your program |
| `shader_cache_dxil.bin` | The shaders for Direct3D 12 |
| `shader_cache_spirv.bin` | The shaders for Vulkan |
| `shader_cache_metal.bin` | The shaders for Metal |

Always keep the four files of one run together, because `shader_cache.cpp` embeds the other three. If you did not build a target, its file is empty. If the files come from an SDK with a different cache format, the compiler reports an error. Run codegen again to fix it.

The program reads the cache through `REX_SHADER_CACHE()` from `rex/xenos/shader_cache.h`. Use the macro only in a program that contains `shader_cache.cpp`. See [Loading a Shader](../shaders/index.md#loading-a-shader) for an example.

- `LoadDXIL`, `LoadSPIRV` and `LoadMetal` decode all shaders of one target. Call one of them once and keep the result, because the shader data is valid only as long as the result exists. They return an error if the data is damaged.
- `FindEntry` returns null for a shader that is not in the cache, such as one that could not be translated.
- `Get` returns an empty span for a target that was not built.

If the layout sets [`alpha_test_variants`](shader-layout.md#shaders-without-the-alpha-test), a pixel shader with an alpha test is compiled twice, with and without the test. Pass the state of the alpha test to select one:

```cpp
std::span<const rex::u8> spirv = objects->Get(*entry, alpha_test_enabled);
```

For a shader that was compiled once, both values return the same data.

The data of the `metal` target is a Metal library. Create an `MTLLibrary` from it and get the function with the name in the [`entry`](shader-layout.md#metal) key of the layout:

```objc
std::span<const rex::u8> bytes = objects->Get(*entry, alpha_test_enabled);
dispatch_data_t data = dispatch_data_create(bytes.data(), bytes.size(), nullptr,
                                            DISPATCH_DATA_DESTRUCTOR_DEFAULT);
id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
id<MTLFunction> function = [library newFunctionWithName:@"shaderMain"];
```

`DISPATCH_DATA_DESTRUCTOR_DEFAULT` copies the bytes, so the library does not depend on the result of `LoadMetal`. The library of a vertex shader contains a second function for point lists. See [Functions of a Library](shader-layout.md#functions-of-a-library).

## `shadergen layout`

Writes a [shader binding layout](shader-layout.md) file with the reference layout, as a starting point for your own.

```
rexglue shadergen layout --output FILE [--force]
```

| Option | Description |
|---|---|
| `--output FILE` | Required. The file to write. |
| `--force` | Replaces the file if it exists. |

The file contains every key with its default value and a comment that explains it. Tables that are empty by default appear as commented examples. Edit the keys that you want to change and remove the others.

## `vfs dump`

Extracts an STFS or SVOD package or a GDFX disc image to a folder.

```
rexglue vfs dump <source> <destination>
```

| Argument | Description |
|---|---|
| `source` | The package or disc image, or a folder that contains one. |
| `destination` | The folder to extract to. |

Before it extracts the files, the command prints the type of the source, the number of files and folders, and the total size in bytes.

## License

The `rexglue` tool is licensed under the GPL, version 2.0 or later. Programs that you build with the SDK do not link code from the tool. See [Third Party](../appendix/third-party.md#the-rexglue-tool-and-the-gpl).
