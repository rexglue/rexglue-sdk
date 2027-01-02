# Project Manifest

The project manifest is a TOML file that lists the binaries to recompile and the settings for each one. A binary is the main XEX of the game, called the entrypoint, or a [DLL module](glossary.md#dll-module) that the game loads while it runs.

[`rexglue init`](cli.md#init) creates the manifest in the project folder and names it after the project, such as `foobar_manifest.toml`. Edit it to add functions that the analysis missed, replace library routines, add hooks or change how code is generated. The next build generates the code again.

## Example

```toml
# Shared settings. They apply to every binary.
skip_lr = true

[project]
name = "foobar"
game_root = "assets"
hook_sources = ["src"]

[accuracy]
vmaddfp = "exact"

# The main XEX.
[entrypoint]
file_path = "assets/default.xex"
out_directory_path = "generated/default"
includes = ["config/functions.toml"]

[entrypoint.functions]
0x82001234 = { size = 0x240, name = "LoadConfig" }

# A DLL module.
[[modules]]
file_path = "assets/plugins/foo.dll"
guest_path = 'game:\plugins\foo.dll'
out_directory_path = "generated/foo"

[modules.functions]
0x88001000 = { name = "FooInit" }
```

## Layout

| Section | Purpose |
|---|---|
| [`[project]`](#project) | Required. Settings of the whole project. |
| `[entrypoint]` | Settings of the main XEX. Required unless the manifest has variants. |
| `[[modules]]` | Settings of a DLL module. Add one entry for each module. |
| [`[variant.<name>]`](#variants) | Settings of one release of the game, in a project that supports several. |
| [`[shaders]`](#shaders) | Settings of the shader cache. |
| Any other key or table | Shared settings that apply to every binary. |

`[entrypoint]`, `[[modules]]` and the shared settings accept the same keys, which [Binary Settings](#binary-tables) lists.

- Write a table of one binary below the name of the binary, such as `[entrypoint.functions]`. `[modules.functions]` belongs to the `[[modules]]` entry above it. A table without a prefix, such as `[functions]`, is a shared setting.
- Write shared keys such as `skip_lr` at the top of the file, above `[project]`. TOML assigns a key below a table header to that table.
- Relative paths start at the folder of the manifest. Paths in `includes` start at the folder of the file that contains them.

If a shared table contains an address, such as a `[functions]` entry, the entry applies to the binary that contains the address. An address that is in no binary is an error.

## `[project]`

| Key | Type | Description |
|---|---|---|
| `name` | string | Required. The prefix of the generated C++ files. It starts with a letter or `_` and contains only letters, digits and `_`. |
| `game_root` | string | The folder that contains the game files, or an STFS or SVOD package or GDFX disc image. The default is the folder of the entrypoint. |
| `hook_sources` | array of strings | The folders to search for hooks declared in C++. See [Hook Sources](../codegen/hooks.md#hook-sources). |
| `sdk_version` | string | The SDK version that last generated the code. Codegen writes this key after each successful run. |

If `game_root` is a folder, all binaries must be inside it. If it is a package or disc image, `file_path` is a path inside the image, such as `default.xex`. You do not need to extract the image.

## Binary Settings {#binary-tables}

The keys in this section are valid in `[entrypoint]`, in `[[modules]]` and as shared settings.

### Files and Identity

| Key | Type | Description |
|---|---|---|
| `file_path` | string | Required. The XEX file. |
| `guest_path` | string | Required for a DLL module. The path that the game uses to load the module, such as `game:\plugins\foo.dll`. |
| `out_directory_path` | string | The folder for the generated code. Each binary needs its own folder. |
| `includes` | array of strings | TOML files to merge into this table. See [Includes](#includes). |
| `project_name` | string | The file prefix for this binary. The default is `[project].name`. |
| `template_dir` | string | A folder of `.inja` templates. Each file replaces the built in codegen template with the same path. |
| `is_dll` | boolean | True if the binary is a DLL. The default is `true` for modules and `false` for the entrypoint. |

`project_name` and `guest_path` have no effect as shared settings.

Two modules cannot have the same guest path. The comparison ignores letter case, the direction of slashes, a leading `<project name>/assets/`, and the device prefix (`game:` or `\Device\Harddisk0\Partition1`).

### Code Generation Flags {#register-and-codegen-flags}

These flags make the generated code shorter or faster. Each one is a boolean with the default `false`. See [Optimizations](../codegen/index.md#optimizations) for the effect of each flag and when it is safe.

Generated functions normally keep the guest registers in a `PPCContext` object named `ctx`. The `_as_local` flags keep a group of registers in local C++ variables instead.

| Key | Effect |
|---|---|
| `skip_lr` | Does not update the link register. See [Link and Machine State Registers](../codegen/index.md#link-and-machine-state-registers). |
| `skip_msr` | Does not read or update the machine state register. |
| `ctr_as_local` | Keeps the count register (CTR) in a local variable. |
| `xer_as_local` | Keeps the fixed point exception register (XER) in a local variable. |
| `reserved_as_local` | Keeps the reservation of `lwarx` and `stwcx` in a local variable. |
| `cr_as_local` | Keeps the condition register fields `cr0` to `cr7` in local variables. |
| `non_argument_as_local` | Keeps `r0`, `r11`, `r12`, `f0` and `v32` to `v63` in local variables. |
| `non_volatile_as_local` | Keeps `r14` to `r31`, `f14` to `f31`, `v14` to `v31` and `v64` to `v127` in local variables. Some functions are [excluded](../codegen/index.md#restore-exits-and-millicode). |
| `forward_stack_stores` | Uses the stored value again when code loads from a stack slot that it wrote earlier in the same basic block. |
| `generate_exception_handlers` | Generates host exception handlers for functions with structured exception handling (SEH). See [Exception Scopes](../codegen/generated-code.md#exception-scopes). |

### Setjmp and Longjmp

Set both keys if the game calls `setjmp` and `longjmp`. The generated code then uses the functions of the host. Find the addresses in a disassembler.

| Key | Type | Description |
|---|---|---|
| `setjmp_address` | integer | The address of `setjmp` in the game |
| `longjmp_address` | integer | The address of `longjmp` in the game |

Calls through a function that only branches to one of these addresses are replaced too.

### Function Table

| Key | Type | Description |
|---|---|---|
| `function_table_base` | integer | The guest address of the [function table](../codegen/generated-code.md#function-table) of the binary. The default, `0`, places the table after the image. |

Set this key when the table overlaps the image of another binary. The address must be a multiple of 64 KB in the range `0x80000000` to `0x8FFFFFFF`.

### `[functions]`

Declares functions that the analysis does not find, and sets their size or name. Each key is the address of a function in hexadecimal.

```toml
[entrypoint.functions]
0x82001234 = { size = 0x240, name = "LoadConfig" }
0x82004320 = {}
```

An empty table is enough to declare a function. The analysis then finds its end.

| Key | Type | Description |
|---|---|---|
| `name` | string | The name of the function. The default is `sub_` and the address. |
| `size` | integer | The size in bytes. |
| `end` | integer | The address after the last byte. Use either `end` or `size`. |
| `parent` | integer | The address of the function that this code belongs to. Use it for a chunk, a part that the compiler placed away from the rest of the function. |
| `share_registers` | boolean | True if the function uses the registers of its caller, as an SEH handler function does. For this function, `non_volatile_as_local` has no effect, and `non_argument_as_local` does not affect `r0`, `r11` and `r12`. |

Addresses must be a multiple of 4. Two functions cannot overlap unless one of them is a chunk. An entry that is malformed, or that has both `size` and `end`, is logged and skipped.

### `[shim]`

Replaces library routines that are compiled into the game with functions of the SDK, called shims. Each key is the name of a routine, and each value is its address in the game.

```toml
[shim]
CreateFileA = 0x82000400
```

Set a routine to 0 when the game does not contain it.

Run [`rexglue list shim`](cli.md#list-shim) to list the names, or see [Shims](../runtime/shims.md) for the groups. An unknown name is an error.

The routines of the `heap` group depend on each other. If one of them is missing, validation fails with `group is incomplete`. Both routines of the `private_heap` group need an entry, with 0 for a routine that the game does not contain. The fiber routines of the `threading` group depend on each other too, but codegen does not check this group. The `xd3d` group has [rules of its own](../runtime/shims.md#xd3d).

### `[[midasm_hook]]`

Calls your own C++ function at an instruction in the game. See [Manifest Hooks](../codegen/hooks.md#manifest-hooks) for how to write the function. To declare a hook in C++ without a manifest entry, see [Hook Sources](../codegen/hooks.md#hook-sources).

```toml
[[midasm_hook]]
address = 0x82000100
name = "BumpCount"
registers = ["r3", "r4"]
```

| Key | Type | Description |
|---|---|---|
| `address` | integer | Required. The address of the instruction. |
| `name` | string | Required. The function to call. |
| `registers` | array of strings | The registers to pass to the function, in order. |
| `after_instruction` | boolean | Calls the function after the instruction. The default is before it. |
| `return` | boolean | Returns from the game function after the call. |
| `return_on_true` | boolean | Returns from the game function if the hook returns true. |
| `return_on_false` | boolean | Returns from the game function if the hook returns false. |
| `jump_address` | integer | Continues at this address after the call. |
| `jump_address_on_true` | integer | Continues at this address if the hook returns true. |
| `jump_address_on_false` | integer | Continues at this address if the hook returns false. |

`registers` accepts these names:

- `r0` and `r2` to `r31`, `f0` to `f31`, and `v0` to `v127`
- `cr0` to `cr7`, `ctr`, `xer`, `fpscr` and `reserved`
- `ctx` for all registers

`r1`, the stack pointer, is not allowed. Validation fails if an entry has a return and a jump for the same condition, or combines `return` or `jump_address` with a key that ends in `_on_true` or `_on_false`.

Of two entries with the same address, the last one is used. An entry without an address or a name is logged and skipped.

### `[[switch_tables]]`

Declares the targets of a jump table that the analysis reads incorrectly or does not find. The entry replaces the automatic detection for that instruction.

```toml
[[entrypoint.switch_tables]]
address = 0x82003000
register = 11
labels = [0x82003010, 0x82003024, 0x82003040]
```

| Key | Type | Description |
|---|---|---|
| `address` | integer | The address of the `bctr` instruction |
| `register` | integer | The number of the register that contains the index |
| `labels` | array of integers | The target addresses in index order |

An entry without labels is logged and skipped.

### `[[invalid_instructions]]`

Marks data inside a code section. Codegen does not translate the range.

```toml
[[entrypoint.invalid_instructions]]
data = 0x82105A00
size = 0x40
```

| Key | Type | Description |
|---|---|---|
| `data` | integer | The start address of the range |
| `size` | integer | The size of the range in bytes |

### `[analysis]`

| Key | Type | Description |
|---|---|---|
| `exception_handler_funcs` | array of integers | The addresses of exception handler functions. The compiler stores exception data in front of some functions. With these addresses, the analysis recognizes it as data. |

### `[accuracy]`

Selects fast or exact code for instructions whose results on a PC can differ from the console. Set a key to `"exact"` if a game depends on the exact result.

- `"fast"`, the default, uses the instructions of the host. Rounding, denormal values and NaN values can differ from the console.
- `"exact"` matches the console bit for bit and takes more host instructions.

```toml
[accuracy]
vmaddfp = "exact"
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
| `lfs` | Load of a 32 bit float (`lfs`, `lfsx`, `lfsu` and `lfsux`) |
| `stfs` | Store of a 32 bit float (`stfs`, `stfsx`, `stfsu` and `stfsux`) |

A key for a vector instruction applies to both its standard form and its VMX128 form. `vlogefp` is always exact and has no key.

Set both `lfs` and `stfs` to `"exact"` if the game copies data other than floats through float registers, such as packed colors. The fast code can change one bit of a value that looks like a signaling NaN.

### `[addresses]`

Gives names to guest addresses for use in your C++ code. Codegen writes the names to `<project>_addresses.h`, and hooks can use them in `REX_MIDASM_AT` and `REX_GUEST_GLOBAL`. See [Named Addresses](../codegen/variants.md#named-addresses).

```toml
[entrypoint.addresses]
PlayerCount = 0x82500010
```

Each name must be a valid C++ identifier, and an address cannot be 0. A `[[modules]]` entry cannot contain this table.

### `[mmio]`

Declares instructions that access the registers of the GPU or the audio hardware, for accesses that the analysis does not find. See [Hardware Registers](../codegen/index.md#memory-accesses).

```toml
[entrypoint.mmio.gpu]
read = [0x82010000]
write = [0x82010020, 0x82010040]
```

`[mmio.gpu]` and `[mmio.apu]` each accept `read` and `write`, which are arrays of instruction addresses. An address can appear only once in the whole table.

### `[xd3d]`

Sets the offsets of data in the XD3D device structure of the game. The [XD3D renderer](../devices/xd3d.md) reads this data. Codegen selects the offsets from the version of the Direct3D library in the XEX, so set a key only when codegen reports that it does not know the version.

```toml
[xd3d]
constants_offset = 0x480
registers_offset = 0x2880
dirty_masks_offset = 0x0
ring_buffer_offset = 0x30
```

| Key | Data at the offset |
|---|---|
| `constants_offset` | The shader constants |
| `registers_offset` | The copies of the GPU registers |
| `dirty_masks_offset` | The five masks of changed state, with 64 bits each |
| `ring_buffer_offset` | The write position of the command buffer, its limit and its guaranteed end |

Each value must be a multiple of 4.

### Address Alignment

Addresses in `[functions]`, `[shim]`, `[mmio]`, `setjmp_address` and `longjmp_address` must be a multiple of 4.

## Variants

A variant is one release of a game, such as a regional version with its own XEX. A project with variants supports several releases in one program. See [Variants](../codegen/variants.md) for how to set up such a project.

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

Each `[variant.<name>]` table accepts these keys:

| Key | Type | Description |
|---|---|---|
| `entrypoint` | table | Required. The [binary settings](#binary-tables) of the main XEX. `out_directory_path`, `project_name` and `template_dir` are not allowed here. |
| `game_root` | string | The folder, package or disc image with the files of this variant. The default is `[project].game_root`, or the folder of the XEX if that is not set. |

A manifest with variants follows these rules:

- `out_directory_path` is required at the top of the file. Each variant writes to a folder with its name inside it.
- `[entrypoint]` and `[[modules]]` are not allowed.
- Settings with guest addresses cannot be shared, because the addresses differ in each release. Put them in the files that each variant includes. This applies to `[functions]`, `[shim]`, `[[switch_tables]]`, `[[midasm_hook]]`, `[[invalid_instructions]]`, `[mmio]`, `[addresses]`, `[analysis]`, `setjmp_address`, `longjmp_address` and `function_table_base`.
- `[addresses]` must define the same names in every variant.
- A manifest can have up to eight variants.

The name of a variant must be a valid C++ identifier. These names are not allowed:

- A name that starts with `_`
- A name that starts with the name of another variant and `_`, such as `pal_demo` together with `pal`
- Two names that differ only in letter case
- `linux`, `unix`, `i386`, `sun`, `sparc`, `mips`, `vax`, `near`, `far`, `small` and `interface`, which some compilers and Windows headers define as macros

## `[shaders]`

Builds a [shader cache](cli.md#shader-cache) from the compiled shaders of the game during code generation. `rexglue_setup_target` compiles the cache into your program. See [Shaders](../shaders/index.md) for a guide.

```toml
[shaders]
input = "assets"
out_directory_path = "generated/shaders"
layout = "config/shader_layout.toml"
```

| Key | Type | Description |
|---|---|---|
| `input` | string | Required. The file or folder to search for shaders. See [Shader Input](cli.md#shader-input). |
| `out_directory_path` | string | Required. The folder for the shader cache and `shared_constants.h`. |
| `layout` | string | The [shader binding layout](shader-layout.md) file. See its key [`base`](shader-layout.md#keys) for the default layout. |
| `targets` | array of strings | Any of `dxil` for Direct3D 12, `spirv` for Vulkan and `metal` for Metal. The default is `dxil` and `spirv`. The [`metal` target](cli.md#metal-target) needs macOS. On other systems, codegen skips it. An unknown name is an error. |
| `include_directories` | array of strings | Folders that the compilers search for include files. |
| `dxc_directory` | string | The folder to search first for `dxc`. |

The compilers of the targets must be installed for every codegen run, even if the cache is up to date. This is DXC for `dxil` and `spirv`, and the Metal compiler for `metal`. A project with `metal` as its only target does not need DXC.

On Windows and Linux, codegen skips the `metal` target without a message and writes an empty `shader_cache_metal.bin`, so one manifest works on every system. There, the stamp does not contain the target. [`shadergen build --target metal`](cli.md#shadergen-build) fails on these systems. See [`shadergen build`](cli.md#shadergen-build) for where codegen searches for the compilers.

Codegen builds the cache again when a shader, the layout, an included file, a key of this section, a compiler or the SDK changes. It also builds the cache when `shader_cache.cpp`, one of the three `.bin` files or `shared_constants.h` is missing. Codegen stores the state of these inputs in `shader_cache.stamp` in the output folder. For each compiler of a target, the stamp contains the version, the path, the file size and the modification time. For the Metal compiler, it also contains the float arguments that `shadergen` always passes.

The project build runs codegen when a shader, the layout, an included file or the manifest changes, or when you add a file to a shader folder. It does not detect a new version of a compiler, so run `rexglue codegen` yourself after you update DXC or Xcode.

A shader that cannot be translated gives a warning and is not in the cache. A shader that a compiler cannot compile makes the run fail.

## Includes

`includes` merges other TOML files into a table. Use it to keep long lists of functions or hooks in their own files, or to share them between binaries and projects. An included file contains [binary settings](#binary-tables) without a prefix:

```toml
# config/functions.toml
[functions]
0x82001234 = { name = "LoadConfig" }
0x82004320 = { size = 0x240 }
```

An included file can include other files, up to 32 levels deep. A missing file or a file that includes itself is an error.

### Merge Order

The settings of a binary are merged in this order. A later value replaces an earlier one:

1. Shared settings
2. Included files, in the order of the array
3. Settings of the binary itself

This order applies to entries for an address too. An entry of the binary, in the manifest or in an included file, always replaces a shared entry for the same address.

### Merge Rules

| Setting | Rule |
|---|---|
| Strings and integers | The last value is used. An empty string or 0 does not replace an earlier value. |
| Booleans and `[accuracy]` keys | The last value is used. `false` can replace `true`. |
| `[functions]`, `[shim]`, `[[switch_tables]]`, `[[midasm_hook]]`, `[[invalid_instructions]]` | All entries are combined. For a repeated address or name, the last entry is used. |
| `[addresses]` | All entries are combined. A name with two different values in a binary and its included files is an error. |
| `[mmio]` | All entries are combined. A repeated address in a binary and its included files is an error. |
| `exception_handler_funcs` | All entries are combined. |

## Troubleshooting

If a setting has no effect, run `rexglue codegen` and read the warnings. An unknown key, a value of the wrong type, or an `[accuracy]` value other than `"fast"` or `"exact"` gives a warning and is ignored.

Some mistakes are errors instead. An unknown key is an error in `[shaders]` and `[variant.<name>]`. A value of the wrong type is an error in `[shaders]`. In `[project]`, a missing or invalid `name` and an invalid `hook_sources` are errors.

| Problem | Solution |
|---|---|
| `Manifest entries are in no binary image` | A shared address is outside every binary. Correct the address, or move the entry to the binary that it belongs to. |
| `group is incomplete` | Add the missing routines of the group to `[shim]`. |
| `set ... is incomplete` | Add the listed functions to `[shim]`, with 0 for each function that the game does not contain. |
| An error names `[rexcrt]` | The table was renamed to `[shim]`. The error prints the converted text. |
| A warning names `[vector_math]` | Move the keys to `[accuracy]`. |
| A shared key has no effect | Check that the key is above the first table header of the file. |
