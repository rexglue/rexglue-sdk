# Project Manifest

The project manifest is the TOML file that lists the binaries that `rexglue codegen` recompiles, with the settings for each. A binary is the entrypoint XEX, which runs first, or a DLL module, another XEX that the game loads while it runs. `rexglue init` writes the manifest into the project root, named after the project, such as `foobar_manifest.toml` for the project `foobar` from [Getting Started](../getting-started.md).

This page lists every section and key. See [Codegen Pipeline](../codegen/codegen-pipeline.md) for how codegen uses them, and [Finding the Manifest](cli.md#finding-the-manifest) for how codegen finds the file when no path is given.

## Layout

| Section | Meaning |
|---|---|
| `[project]` | Required. Holds the keys for the whole project. |
| `[entrypoint]` | Required in a manifest without variants. Holds the keys of the entrypoint XEX. |
| `[[modules]]` | Optional. Holds the keys of one DLL module per entry. |
| `[variant.<name>]` | Holds the entrypoint of one variant. A manifest with variants has one such table per variant in place of `[entrypoint]`. See [Variants](#variants). |
| `[shaders]` | Optional. Builds compiled shaders into a shader cache. See [`[shaders]`](#shaders). |
| Any other top level key or table | The shared layer. |

The shared layer is every key and table at the top level outside the sections above. It takes the same keys as `[entrypoint]` (see [Binary Tables](#binary-tables)) and applies to every binary. See [Merge Order](#merge-order) for how it combines with the keys of a binary.

An address entry in the shared layer, such as a `[functions]` or `[shim]` entry, goes to the binary whose image contains the address. The image of a binary is its loaded address range. An entry whose address is in no image fails with `Manifest entries are in no binary image`.

Relative paths in `file_path`, `out_directory_path`, `template_dir`, `game_root`, `hook_sources` and the keys of `[shaders]` resolve against the folder of the manifest.

### Example

```toml
# Shared layer. Applies to the entrypoint and to every DLL module.
skip_lr = true

[project]
name = "foobar"
game_root = "assets"
hook_sources = ["src"]

[accuracy]
vmaddfp = "exact"

[entrypoint]
file_path = "assets/default.xex"
out_directory_path = "generated/default"
includes = ["config/functions.toml"]

[entrypoint.functions]
0x82001234 = { size = 0x240, name = "LoadConfig" }

[[modules]]
file_path = "assets/plugins/foo.xex"
guest_path = 'game:\plugins\foo.xex'
out_directory_path = "generated/foo"
```

- A sub table of a binary, such as `[functions]`, is written under the name of the binary, as `[entrypoint.functions]`. After a `[[modules]]` entry it is `[modules.functions]`, which belongs to that entry. Written at the top level, as `[functions]`, it is part of the shared layer.
- A shared key outside a table, such as `skip_lr`, goes above `[project]`. TOML reads a key below a table header as part of that table.

## `[project]`

| Key | Type | Meaning |
|---|---|---|
| `name` | string | Required. Sets the prefix of every generated C++ file. It starts with a letter or `_` and contains only letters, digits and `_`. `rexglue init` accepts only a leading letter. |
| `sdk_version` | string | The SDK version that last ran codegen on the project. Codegen writes it. See [SDK Version Stamp](#sdk-version-stamp). |
| `game_root` | string | The folder that holds the game files, or an STFS or SVOD package file or a GDFX disc image file. The default is the folder of the entrypoint. |
| `hook_sources` | array of strings | Lists the folders that codegen scans for mid function hooks declared in C++. See [Hook Sources](../codegen/hooks.md#hook-sources). |

- With a folder as `game_root`, the entrypoint and every DLL module that codegen processes must be inside it.
- With a package or a disc image as `game_root`, the `file_path` of the entrypoint and of each DLL module is a path inside the image, such as `default.xex`. Codegen reads the binaries from the image, and nothing needs to be extracted.

## Variants

A manifest with `[variant.<name>]` tables builds one generated tree per variant, a release of the title with its own executable. See [Variants](../codegen/variants.md) for how a project uses them.

| Key | Type | Meaning |
|---|---|---|
| `entrypoint` | table | Required. The binary table of the entrypoint of the variant. It takes the [binary table](#binary-tables) keys except `out_directory_path`, `project_name` and `template_dir`. Every variant uses `[project].name` as its file prefix and the top level `template_dir`. |
| `game_root` | string | The folder, package or disc image that holds the files of the variant. The default is `[project].game_root`, or the folder of its entrypoint when that is empty. |

- The name of a variant is an identifier. Codegen refuses these names:
    - the names that compilers or `windows.h` define as macros, `linux`, `unix`, `i386`, `sun`, `sparc`, `mips`, `vax`, `near`, `far`, `small` and `interface`
    - a name that starts with `_`
    - a name that starts with another variant name and `_`, such as `pal_demo` beside `pal`
- A manifest holds at most eight variants.
- Two variant names that differ only in case are refused. On Windows and macOS they name one folder.
- `out_directory_path` is required at the top level. Codegen writes the tree of each variant into a folder with the variant name inside it, and the files that the variants share into the folder itself.
- The top level cannot hold `[entrypoint]`, `[[modules]]` or a key that holds guest addresses, in the manifest or in a file that the top level includes. The keys that hold guest addresses go into the files that a variant includes:
    - `[functions]`, `[shim]`, `[[switch_tables]]`, `[[midasm_hook]]` and `[[invalid_instructions]]`
    - `[mmio]`, `[addresses]` and `analysis.exception_handler_funcs`
    - `setjmp_address`, `longjmp_address` and `function_table_base`
- The other shared keys, such as `skip_lr`, apply to every variant.

```toml
out_directory_path = "generated"

[project]
name = "foobar"

[variant.global.entrypoint]
file_path = "assets/global/default.xex"
includes = ["config/global/functions.toml"]

[variant.asia.entrypoint]
file_path = "assets/asia/default.xex"
includes = ["config/asia/functions.toml"]
```

## `[shaders]`

Builds the compiled Xbox 360 shaders of the project into a [shader cache](cli.md#shader-cache) during `rexglue codegen`. The section is optional, and `rexglue init` does not write it.

```toml
[shaders]
input = "assets"
layout = "config/shader_layout.toml"
include_directories = ["shaders"]
out_directory_path = "generated/shaders"
targets = ["dxil", "spirv"]
dxc_directory = ""
```

| Key | Type | Meaning |
|---|---|---|
| `input` | string | Required. A file that holds compiled shaders, such as an archive of the game or its XEX file, or a folder searched recursively. See [Shader Input](cli.md#shader-input). |
| `out_directory_path` | string | Required. The folder that receives the [shader cache](cli.md#shader-cache) files, the C++ header of the [shared constants](shader-layout.md#shared-constants) and `shader_cache.stamp`. |
| `layout` | string | The [shader binding layout](shader-layout.md) file. Without it the reference layout is used. |
| `include_directories` | array of strings | The folders DXC searches for `#include` files. |
| `targets` | array of strings | `dxil`, `spirv` or both. Without it both are built. |
| `dxc_directory` | string | The folder searched first for the `dxc` executable. See [`shadergen build`](cli.md#shadergen-build). |

An unknown key fails the load, and the error lists the allowed keys.

Codegen builds the shaders before it analyzes the binaries, with the same translation, rule checks and summary as [`shadergen build`](cli.md#shadergen-build). A shader that the translation refuses gives a warning and is not in the cache. A shader that fails to compile fails the run. The build is skipped when nothing changed since the last run. The stamp in `shader_cache.stamp` covers:

- the contents of the input files, the layout and every file DXC included
- the targets and the include folders
- the version of the tool and the format of the cache files
- the revision of the translator, which a new SDK raises when the translated shaders change
- the version of DXC

The run also needs `shader_cache.cpp`, both binary files and `shared_constants.h` to exist. `--ignore-stamp` and `--force` turn off the skip for the shaders too.

Every file the cache depends on is listed in the depfile of codegen, so the build reruns codegen when a shader, the layout or an included file changes, or when a file is added to a shader folder. `rexglue_setup_target` compiles the generated `shader_cache.cpp` into the host target, and the project reads the cache through `REX_SHADER_CACHE()`.

## Binary Tables

`[entrypoint]`, every `[[modules]]` entry and the shared layer take the same keys, the binary table keys below. `project_name` and `guest_path` have no effect in the shared layer.

### Files and Identity

| Key | Type | Meaning |
|---|---|---|
| `file_path` | string | Required. Points to the XEX file. |
| `guest_path` | string | Required for DLL modules. The path that the game passes when it loads the DLL module, such as `game:\plugins\foo.xex`. Two DLL modules cannot have the same path. See the rules below the table. |
| `out_directory_path` | string | Sets the output folder. Each binary that one codegen run processes (see [`--target`](cli.md#targets)) needs its own. |
| `project_name` | string | Sets the file prefix for this binary. The default is `[project].name`. |
| `template_dir` | string | Points to a folder of `.inja` template files that replace the built in templates of the same path, for the files that codegen writes. |
| `includes` | array of strings | Lists TOML files to merge into the table. See [Includes](#includes). |
| `is_dll` | boolean | Marks the binary as a DLL. The default is `false` for the entrypoint and `true` for DLL modules. |

Two `guest_path` values are the same path when they differ only in:

- the device prefix (`game:`) or the game partition it links to (`\Device\Harddisk0\Partition1`)
- a leading `<project name>/assets/`
- letter case or slash direction

### Setjmp and Longjmp

Set both keys for a game that calls `setjmp` and `longjmp`. Codegen then writes every call to the two functions as a call to `ppc_setjmp` or `ppc_longjmp`, which use the `setjmp` and `longjmp` of the host. Find the two functions of the game in a disassembler.

| Key | Type | Meaning |
|---|---|---|
| `longjmp_address` | integer | Gives the address of the guest `longjmp`. Codegen writes calls to it as `ppc_longjmp`, and calls to a function that only branches to it. |
| `setjmp_address` | integer | Gives the address of the guest `setjmp`. Codegen writes calls to it as `ppc_setjmp`, and calls to a function that only branches to it. |

### Function Table

| Key | Type | Meaning |
|---|---|---|
| `function_table_base` | integer | Places the [function table](../codegen/generated-code.md#function-table) of the binary at this guest address, 64 KB aligned, in `0x80000000` to `0x8FFFFFFF`. The default, `0`, places it right after the image, at `image_base + image_size`. Set it when the image of another binary starts before the end of the table there. |

### Address Alignment

Addresses in `longjmp_address`, `setjmp_address`, `[mmio]`, `[shim]` and `[functions]` must be 4 byte aligned.

### Register and Codegen Flags

Each flag is a boolean and defaults to `false`. See [Optimizations](../codegen/codegen-pipeline.md#optimizations) for what each one changes in the generated code.

`ctx` is the `PPCContext`, the guest register state that every recompiled function receives. A flag that keeps a register in a local uses a C++ local variable instead of the field of `ctx`.

| Key | Meaning |
|---|---|
| `skip_lr` | Removes the link register writes and the `mflr` read. See [Link and Machine State Registers](../codegen/codegen-pipeline.md#link-and-machine-state-registers). |
| `skip_msr` | Removes the machine state register read at `mfmsr` and the update at `mtmsrd`. See [Link and Machine State Registers](../codegen/codegen-pipeline.md#link-and-machine-state-registers). |
| `ctr_as_local` | Keeps CTR in a local instead of `ctx.ctr`. |
| `xer_as_local` | Keeps XER in a local instead of `ctx.xer`. |
| `reserved_as_local` | Keeps the reservation register in a local instead of `ctx.reserved`. |
| `cr_as_local` | Keeps the CR fields in locals instead of `ctx.cr0` to `ctx.cr7`. |
| `non_argument_as_local` | Keeps `r0`, `r11`, `r12`, `f0` and `v32` to `v63` in locals. |
| `non_volatile_as_local` | Keeps `r14` to `r31`, `f14` to `f31`, `v14` to `v31` and `v64` to `v127` in locals, except in the functions listed under [Restore Exits](../codegen/codegen-pipeline.md#restore-exits-and-millicode). |
| `forward_stack_stores` | Makes a load through `r1` reuse the value of an earlier write in the same basic block to the same `r1` offset with the same width, instead of reading guest memory. |
| `generate_exception_handlers` | Wraps functions that have SEH scopes in exception handlers. See [Exception Scopes](../codegen/generated-code.md#exception-scopes). |

### `[analysis]`

| Key | Type | Default | Meaning |
|---|---|---|---|
| `exception_handler_funcs` | array of integers | empty | Lists the addresses of exception handler functions. When the scan for code regions meets a zero word that is followed by one of these addresses, it skips that word and the two after it as data. |

### `[functions]`

Declares functions that analysis does not find by itself, or gives their size or name. Each key is a function address in hex, with or without `0x`, and each value is a table.

```toml
[entrypoint.functions]
0x82001234 = { size = 0x240, name = "LoadConfig" }
```

| Key | Type | Meaning |
|---|---|---|
| `name` | string | Sets the function name. The default is `sub_` and the address. |
| `size` | integer | Sets the size in bytes. Cannot be combined with `end`. |
| `end` | integer | Sets the end address, one past the last byte. Cannot be combined with `size`. |
| `parent` | integer | When not zero, makes the entry a chunk of the function at this address. A chunk is a piece of a function that the compiler placed away from the function body. |
| `share_registers` | boolean | Makes the function use the registers of its caller, for an SEH funclet. |

- Codegen logs and skips an entry whose key is not a hex address, whose value is not a table, that has both `size` and `end`, or whose `end` is not above the address.
- Validation fails for an address that is not 4 byte aligned, and for two entries that overlap when neither is a chunk.

### `[[invalid_instructions]]`

Marks a range inside a code section that holds data. Codegen does not translate it.

```toml
[[entrypoint.invalid_instructions]]
data = 0x82105A00
size = 0x40
```

| Key | Type | Meaning |
|---|---|---|
| `data` | integer | The start address of the range. |
| `size` | integer | The size of the range in bytes. |

### `[[switch_tables]]`

Lists the targets of a jump table. An entry replaces automatic detection for that `bctr`.

| Key | Type | Meaning |
|---|---|---|
| `address` | integer | Gives the address of the `bctr` instruction. |
| `register` | integer | Gives the number of the register that holds the index. |
| `labels` | array of integers | Lists the targets in index order. An empty array is an error. |

### `[[midasm_hook]]`

Inserts a call to a host function at an instruction address. See [Manifest Hooks](../codegen/hooks.md#manifest-hooks).

| Key | Type | Meaning |
|---|---|---|
| `address` | integer | Required. Gives the instruction address. |
| `name` | string | Required. The function to call. |
| `registers` | array of strings | Lists the registers to pass, in order. See the list below. |
| `return` | boolean | Returns from the recompiled function right after the call. |
| `return_on_true` | boolean | Returns from the recompiled function when the hook returns true. |
| `return_on_false` | boolean | Returns from the recompiled function when the hook returns false. |
| `jump_address` | integer | Jumps to this address after the call. |
| `jump_address_on_true` | integer | Jumps to this address when the hook returns true. |
| `jump_address_on_false` | integer | Jumps to this address when the hook returns false. |
| `after_instruction` | boolean | Runs the hook after the instruction instead of before it. |

The register tokens are:

- `r0` and `r2` to `r31`, `f0` to `f31` and `v0` to `v127`
- `cr0` to `cr7`, `ctr`, `xer`, `fpscr` and `reserved`
- `ctx`, which passes the whole register state as `PPCContext&`

`r1` and any other token fail validation.

- A repeated address replaces the earlier hook.
- A return and a jump on the same condition fail validation, as does a mix of the direct form (`return`, `jump_address`) and the conditional form.

### `[accuracy]`

Selects fast or exact code for instructions whose host results can differ from the console. Each key takes `"fast"`, the default, or `"exact"`.

- With `"fast"`, rounding, denormal and NaN results differ from the console.
- With `"exact"`, results match the console bit for bit.
- The VMX128 form of an instruction follows the same key.
- `vlogefp` has no key and is always exact.
- Any other value logs a warning and has no effect.
- A `[vector_math]` table logs a warning and has no effect. Its keys belong in `[accuracy]`.

```toml
[accuracy]
vmaddfp = "exact"
fres = "fast"
```

| Key | Instruction |
|---|---|
| `vmaddfp` | Vector multiply add |
| `vnmsubfp` | Vector negative multiply subtract |
| `vmsum3fp128` | Three element dot product |
| `vmsum4fp128` | Four element dot product |
| `vrefp` | Vector reciprocal estimate |
| `vrsqrtefp` | Vector reciprocal square root estimate |
| `vexptefp` | Vector base 2 exponent estimate |
| `fres` | Scalar reciprocal estimate |
| `frsqrte` | Scalar reciprocal square root estimate |
| `lfs` | Load of a 32 bit float, in the forms `lfs`, `lfsx`, `lfsu` and `lfsux` |
| `stfs` | Store of a 32 bit float, in the forms `stfs`, `stfsx`, `stfsu` and `stfsux` |

With `"exact"` for both `lfs` and `stfs`, a copy of 32 bits through a float register keeps every bit. With `"fast"`, the copy can change one bit of a value that reads as a signaling NaN, which some packed colors do. Exact loads and stores take more host instructions.

### `[shim]`

A shim is an SDK host function that replaces the copy of a library routine that is compiled into the XEX. Each key is a routine name and each value is the address of that copy. Codegen makes calls to it call the host function `rexshim_<name>` instead. [`rexglue list shim`](cli.md#list-shim) prints the names, and [Shims](../runtime/shims.md) lists them by group.

```toml
[shim]
CreateFileA = 0x82000400
```

- An unknown name fails, and the error can suggest the closest known name.
- A group of routines that depend on each other, such as the four routines of the heap group, must be listed whole. A partial group fails validation with `group is incomplete`.

### `[addresses]`

Names guest addresses. Each key is an identifier, and each value is a nonzero guest address that fits in 32 bits. Hook sources use the names in `REX_MIDASM_AT` and `REX_GUEST_GLOBAL`, and codegen writes them into `<project>_addresses.h` for host code. See [Named Addresses](../codegen/variants.md#named-addresses).

- In a manifest with variants, `[addresses]` goes into the files that a variant includes, and every variant needs the same names.
- Without variants, the names are compile time constants.
- A `[[modules]]` entry and the files it includes cannot hold `[addresses]`.

### `[mmio]`

Declares memory accesses to the GPU and APU registers that codegen cannot find by itself. See [Memory Accesses](../codegen/codegen-pipeline.md#memory-accesses).

- `[mmio.gpu]` and `[mmio.apu]` each take `read` and `write` arrays of the addresses of the load and store instructions.
- An address can appear only once in all of `[mmio]`.

## Includes

`includes` merges other TOML files into a binary table, into the shared layer or into another included file. This way several binaries, or several projects, can share one set of entries.

- Paths resolve against the folder of the file that holds the key.
- An included file holds binary table keys.

### Merge Order

Each binary table is built in four steps. A later step overrides an earlier one, except that step 4 never overrides an entry that the binary table has for the same address:

1. The scalar keys and flags of the shared layer, without its address entries.
2. The included files, in array order.
3. The keys of the table itself.
4. The address entries of the shared layer that are in the image of the binary.

### Merge Rules

| Value kind | Merge rule |
|---|---|
| Strings and integers | The last value that is not empty or zero. A later layer cannot reset a value to empty or 0. |
| Booleans | The last value present, so `false` can override `true`. |
| `accuracy` keys | The last value present. |
| `[mmio]` | Entries add up. A repeated address in a table or its includes fails the load. An entry in the binary wins over a shared one. |
| Address sections | Entries add up, and the last entry for a repeated key wins. These are `[functions]`, `[shim]`, `[[switch_tables]]`, `[[midasm_hook]]` and `[[invalid_instructions]]`. |
| `analysis.exception_handler_funcs` | Entries add up, without duplicates. |
| `[addresses]` | Entries add up. A name with two different values in one table and its includes fails codegen. An entry in the binary wins over a shared one. |

### Include Limits

- Includes nest to at most 32 levels.
- A file can be included more than once, but an include chain that leads back to a file that is loading fails as a circular include.

## SDK Version Stamp

After a successful run, codegen writes its SDK version into `[project].sdk_version`.

- Codegen rewrites only the `sdk_version` line, so a trailing comment on that line is lost.
- A new SDK version makes the next run regenerate every binary.

## Written by `rexglue init`

`rexglue init` writes a manifest of the form in the [example](#example), with a `[project]` table, an `[entrypoint]` table with an empty `includes` and, with `--scan-dll`, one `[[modules]]` entry per DLL. The output folder of the entrypoint is `generated/` and the XEX file name without its extension, in lower case, such as `generated/default`. See [`init`](cli.md#init) and [`init module`](cli.md#init-module).

## Load Errors

A key that seems to have no effect is often misspelled. Codegen logs a warning for an unknown key, or a key with the wrong TOML type, and ignores it. Run codegen and read the warnings.

- A missing or invalid `[project].name`, an invalid `[project].hook_sources`, or a `[mmio]` entry that is not an integer fails the load.
- In a manifest with variants, more than eight variants, an invalid variant name, a variant without an `entrypoint` table, or a top level key that the [Variants](#variants) rules refuse fails the load.
- A `[shaders]` table with an unknown key, a key of the wrong type, or no `input` or `out_directory_path` fails the load.
- The old `[rexcrt]` table fails the load, and the error prints the matching `[shim]` text.
