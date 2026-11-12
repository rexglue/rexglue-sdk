# Generated Code

`rexglue codegen` writes C++ source files for each binary in the manifest. This page shows what those files contain and how the build compiles them. [Codegen Pipeline](codegen-pipeline.md) lists the steps that produce them. The examples use the project `foobar` from [Getting Started](../getting-started.md).

Do not edit the generated files. Codegen overwrites an edited file on its next run. To change generated behavior, use the [manifest](../reference/manifest.md) and [hooks](hooks.md).

## Output Files

Codegen writes each binary into the folder given by the binary's `out_directory_path`, relative to the manifest. Two binaries cannot share a folder. For `foobar`, `rexglue init` sets the entrypoint folder to `generated/default`. Codegen replaces the files on each run. They need not be committed, because the build writes them again.

Every C++ file name starts with a prefix, which is `[project].name` for every binary, [DLL modules](../reference/glossary.md#dll-module) included. The `project_name` key in a [binary table](../reference/manifest.md#binary-tables) sets another prefix for that binary. For `foobar`, the names start with `foobar_`, such as `foobar_pch.h` and the numbered files `foobar_recomp.0.cpp` and up.

Codegen writes these files into the output folder of each binary:

| File | Purpose |
|---|---|
| `foobar_pch.h` | The precompiled header. Defines the image constants, the configuration defines and the macros that generated code uses. |
| `foobar_funcs.h` | Declares every function and import with `DECLARE_REX_FUNC`. |
| `foobar_init.h` | Includes `foobar_pch.h` and `foobar_funcs.h`. The `src/main.cpp` that `rexglue init` writes includes this header. |
| `foobar_init.cpp` | Defines `kPPCImageConfig`, the function mappings, the call usage table and `GetRecompiledModule`. |
| `foobar_register.cpp` | Defines the function that adds every recompiled function to the function table. It is `foobar_RegisterFunctions` for the entrypoint, and `ReXRegisterModule` with `ReXGetModuleImage` for a DLL module. The file defines a function for each import from another binary of the project too. |
| `foobar_recomp.0.cpp`, `foobar_recomp.1.cpp` and up | Define the function bodies, ordered by address. |
| `foobar_funcs.0.h`, `foobar_funcs.1.h` and up | Each declares the functions that the `.cpp` file of the same number references. |
| `sources.cmake` | Sets `GENERATED_SOURCES` to the `.cpp` files to compile and `GENERATED_PREFIX` to the file prefix. `rexglue_project` includes the file and copies the two values to `REXGLUE_ENTRYPOINT_GENERATED_SOURCES` and `REXGLUE_ENTRYPOINT_PREFIX`. |
| `codegen.stamp` | Holds the input fingerprint and the list of output files. |
| `codegen.partition.json` | Maps each function to the number of the file that holds it. Use it to find the `foobar_recomp.N.cpp` of a function by its address. Codegen reads it to keep a function in the same file between runs. |
| `codegen.mmio.json` | Lists the loads and stores that reach or might reach a GPU or APU register block, grouped by how codegen handles each. Read it when a game stops on a register access (see [Memory Accesses](codegen-pipeline.md#memory-accesses)). |

The entrypoint folder also holds these files:

| File | Purpose |
|---|---|
| `codegen.build.stamp` | The file that the build step for codegen produces. The build compares it against its inputs to determine when to rerun codegen. Holds the fingerprint of each binary. |
| `shaders.cmake` | Sets `REXGLUE_SHADER_CACHE_SOURCE` to the `shader_cache.cpp` of the `[shaders]` manifest section, or to nothing when the manifest has none. |
| `module_registry.cpp` | Registers the DLL modules with the runtime. Written only when the manifest lists `[[modules]]`. |
| `dll_targets.cmake` | Defines a shared library target for each DLL module. Written only when the manifest lists `[[modules]]`. |
| `rex_variants.h` | Lists the variants for the hook macros. A project without variants gets one that lists none. |
| `foobar_addresses.h` | Defines the names of the `[addresses]` tables as constants. Written only when the manifest has such a table. |

### Variants

A manifest with [variant tables](../reference/manifest.md#variants) gets one generated tree per variant, in a folder with the variant name inside the top level `out_directory_path`, such as `generated/asia`. Each tree holds the files of the first table above except `foobar_pch.h`, `foobar_init.h` and `sources.cmake`. A tree adds these files:

- `foobar_image.h`, the image constants of the variant, held by `foobar_pch.h` in a project without variants
- `foobar_slots.h` and `foobar_slots.cpp`, the functions of the variant in the order of the shared slots
- `variant_info.json`, the names and addresses of the variant, read by codegen to write the shared files

The top level folder holds the files that every variant shares:

| File | Purpose |
|---|---|
| `foobar_pch.h` | The precompiled header of every tree, without image constants. |
| `foobar_init.h` | Declares the functions that host code calls by name and `GetRecompiledModules()`. The `src/main.cpp` includes this header. |
| `foobar_funcs.h` | Declares the functions that host code calls by name. |
| `foobar_slots.cpp` | Defines each of those functions as a jump to the function of the selected variant. |
| `foobar_variants.cpp` | Defines `GetRecompiledModules()`. |
| `foobar_addresses.h` | Declares the names of the `[addresses]` tables, set from the selected variant. Written only when the variants have such tables. |
| `rex_variants.h` | Lists the variants for the hook macros. |
| `sources.cmake` | Lists the `.cpp` files of every tree and of the top level folder. |
| `codegen.build.stamp` | Marks the last codegen run of every variant for the build. |

Codegen logs each named function that one variant has and another lacks. See [Variants](variants.md) for how a project uses them.

### Replacing a Template

Codegen writes the headers, the init file, the registration file (`foobar_register.cpp`) and `sources.cmake` from templates. To replace one:

1. Set the manifest key `template_dir` to a folder of your project.
2. Copy the built in template from `resources/templates/codegen/` in the SDK source repository into a `codegen` folder inside that folder, under the same file name, such as `codegen/pch_h.inja`.
3. Edit the copy.

These templates can be replaced:

- `funcs_h.inja`
- `init_cpp.inja`
- `init_h.inja`
- `pch_h.inja`
- `register_cpp.inja`
- `sources_cmake.inja`

The templates for `module_registry.cpp` and `dll_targets.cmake` cannot be replaced.

### The Precompiled Header

`foobar_pch.h` is the precompiled header of the generated sources. It defines:

- the image constants `REX_IMAGE_BASE`, `REX_IMAGE_SIZE`, `REX_CODE_BASE` and `REX_CODE_SIZE`, the guest address and size of the loaded image and of its code, and `REX_FUNCTION_TABLE_BASE`, the guest address of the function table
- a `REX_CONFIG_` define for each register flag that the manifest turns on, such as `REX_CONFIG_SKIP_LR`
- the macros that generated code uses for functions, memory accesses and calls

## A Generated Function

```cpp
DEFINE_REX_FUNC(sub_82010000) {
	REX_FUNC_PROLOGUE();
	// b 0x82010200
	REX_MUSTTAIL return sub_82010200(ctx, base);
}
```

- Every function has the signature `void name(PPCContext& ctx, u8* base)`.
- `ctx` is the register state of the calling guest thread.
- `base` is the host address of the 4 GiB guest memory mapping.
- A comment with the disassembly comes before the code of each guest instruction.
- Labels are `loc_` and the guest address, such as `loc_821F0010`.

`DEFINE_REX_FUNC` defines the body as `__imp__name` and adds a weak symbol `name` that runs it. Guest calls go to `name`, which a hook can replace. See [Weak Symbols](hooks.md#weak-symbols).

Two kinds of function have no body in the numbered files, and `foobar_funcs.h` only declares them.

- An import. The SDK defines the xboxkrnl, XAM and XBDM exports. `foobar_register.cpp` defines an import from another binary of the project as a function that finds the export in that binary by its ordinal and calls it.
- A function listed in `[shim]`. A [shim](../runtime/shims.md) is an SDK replacement for a library routine of the game, and the SDK defines it.

### Names

Codegen names a function that is not an import by the first rule that applies:

| Function | Name |
|---|---|
| Shim in `[shim]` | `rexshim_` and the shim name, defined by the SDK |
| The function at the start address of a binary, DLL modules included | `xstart` |
| A function that the manifest names, or a millicode helper | The manifest name, or the helper name such as `__savegprlr_14` |
| Any other function | `sub_` and the guest address in upper case hex, such as `sub_82010000` |

- An import of an xboxkrnl, XAM or XBDM function is `__imp__` and the export name, such as `__imp__NtCreateFile`.
- An import from another binary of the project is `sub_` and the address of its thunk.
- In a project with variants, every name that a tree defines takes the variant name, such as `asia_LoadConfig` with the body `__imp__asia_LoadConfig`. Kernel exports and shims keep their names.

The prefix `__imp__` therefore appears in two places. It starts the body of every recompiled function, and it starts the function that the SDK defines for each kernel export.

### Registers

`PPCContext` holds the registers of a guest thread:

- `r0` to `r31`, `f0` to `f31` and `v0` to `v127`
- `cr0` to `cr7`, `lr`, `ctr`, `xer`, `reserved`, `msr`, `fpscr` and `vscr`

An integer or float register is a union with views such as `.u32`, `.s64` and `.f64`. A condition register field has the bits `lt`, `gt`, `eq` and `so`.

See [Registers in Locals](codegen-pipeline.md#registers-in-locals) for the registers that codegen can move into locals.

### Memory

Guest memory is big endian, so every load and store swaps the bytes. Generated code reaches guest address `A` at host address `base + A`.

!!! note "Addresses from 0xE0000000"
    On the console, guest address `0xE0000000` is physical address `0x1000`. On a host whose memory page is larger than `0x1000` bytes, a memory view cannot start at physical address `0x1000`. The SDK then starts the view at physical address 0, and every generated access to `0xE0000000` or above adds `0x1000` through `REX_PHYS_HOST_OFFSET`.

    | Host | Generated code adds the offset |
    |---|---|
    | Windows | No |
    | Linux on x86_64, macOS on x86_64 | No |
    | macOS on arm64 | Yes |
    | Linux on aarch64 | Only when the CMake option `REX_PHYSICAL_OFFSET_IN_CODE` is `ON` |

    An access through `r1` never adds the offset, because every guest stack is below `0xE0000000`. `rex::base` exports the definition `REX_PHYSICAL_OFFSET_IN_CODE`, and a target that links `rex::sdk` gets the value the SDK was built with. See [Address Translation](../runtime/memory.md#address-translation).

The GPU and APU registers are memory mapped (MMIO). Guest code reaches them by reading and writing two blocks of guest addresses (see [MMIO Blocks](../runtime/memory.md#mmio-blocks)). Codegen picks a macro for each access by its address and width:

| Access | Load macros | Store macros |
|---|---|---|
| Plain | `REX_LOAD_U8`, `REX_LOAD_U16`, `REX_LOAD_U32`, `REX_LOAD_U64` | `REX_STORE_U8`, `REX_STORE_U16`, `REX_STORE_U32`, `REX_STORE_U64` |
| Plain, with `r1` as the base register | `REX_STACK_LOAD_U8`, `REX_STACK_LOAD_U16`, `REX_STACK_LOAD_U32`, `REX_STACK_LOAD_U64` | `REX_STACK_STORE_U8`, `REX_STACK_STORE_U16`, `REX_STACK_STORE_U32`, `REX_STACK_STORE_U64` |
| GPU register, 32 bit | `REX_GPU_LOAD32` | `REX_GPU_STORE32` |
| APU register, 32 bit | `REX_APU_LOAD32` | `REX_APU_STORE32` |
| Guarded | `REX_MM_LOAD_U8`, `REX_MM_LOAD_U16`, `REX_MM_LOAD_U32`, `REX_MM_LOAD_U64` | `REX_MM_STORE_U8`, `REX_MM_STORE_U16`, `REX_MM_STORE_U32`, `REX_MM_STORE_U64` |

A guarded access is one that might reach a register block, or an access of a width other than 32 bits to a block. It tests the address at runtime. Outside the blocks it takes the plain path. Inside a block, a 64 bit write is made as two 32 bit writes, and a write narrower than 32 bits ends the process (see [Blocks Without a Recipient and Narrow Writes](../runtime/memory.md#misses)). The GPU and APU macros call the recipient of the block, the host object that implements its registers (see [Attaching a Recipient](../runtime/memory.md#attaching-a-recipient)).

`codegen.mmio.json` lists the loads and stores that reach or might reach a register block, and those in the `0x7F000000` range outside both blocks. A site is the guest address of one load or store instruction. Each key of the file holds the sites of one kind.

| Key in `codegen.mmio.json` | Which loads and stores it lists |
|---|---|
| `matched` | The address is in a register block. |
| `declared` | A `[mmio.gpu]` or `[mmio.apu]` entry of the manifest lists the instruction. |
| `guarded` | The address might reach a block. |
| `unserved` | The address is in the `0x7F000000` range, outside both blocks. |
| `unsupported` | The address is in a register block, but codegen has no access macro for that instruction type. The instruction stays a plain access, and codegen logs an error. |

Use the file to remove runtime tests from code that runs often. Each address under `guarded` tests its target address on every access. When you know from a disassembler that the instruction only accesses registers of one block, add its address to the `read` or `write` array of `[mmio.gpu]` or `[mmio.apu]`. The next run lists it under `declared` and writes a direct call to the recipient.

Each `[mmio.gpu]` or `[mmio.apu]` [manifest](../reference/manifest.md#mmio) entry is the address of a load or store instruction inside a function that codegen found. A load goes in the `read` array and a store in `write`. Codegen fails when:

- the address is not a load or store instruction in a function
- a load is listed in `write`, or a store in `read`
- the instruction reaches the other block
- the instruction is one that the file lists under `unsupported`

### Calls and Branches

| Guest instruction | Generated C++ |
|---|---|
| `bl` to a function or an import | `ctx.lr` set to the return address, then `name(ctx, base);`. `skip_lr` removes the first line for a guest function. |
| `b` inside the function | `goto` to the label |
| `b` to another function | `REX_MUSTTAIL return name(ctx, base);`, except in the cases under [Tail Calls](codegen-pipeline.md#tail-calls) |
| Conditional branch inside the function | `if` on the condition bit, then `goto`, such as `if (cr0.eq) goto loc_821F0010;` |
| `bctr` with a jump table | A `switch` over the index register. The default case and a null target are `__builtin_trap()`. |
| `bctr` with no table | `REX_TAIL_INDIRECT_FUNC` where a tail call is allowed (see [Tail Calls](codegen-pipeline.md#tail-calls)), otherwise `REX_CALL_INDIRECT_FUNC` and then `return;` |
| `bctrl`, `blrl` | `REX_CALL_INDIRECT_FUNC` |
| `blr` | `return;` |
| `bl` to an address with no function, in files written with `--force` | `REXCPU_FATAL`, which logs `Unresolved call` with both addresses and ends the program |

An indirect call finds the host function for its guest target in the [function table](#function-table).

### Exception Scopes

When `generate_exception_handlers` is true, codegen wraps a function with SEH scopes (`__try`, `__except` and `__finally`) in one `REX_SEH_TRY` and `REX_SEH_CATCH_ALL` block, and turns each `return;` into `REX_SEH_RETURN;`. On a hardware fault the catch block:

1. Calls the `__finally` handlers of the scopes that have no filter, in reverse order.
2. Calls the register restore helper of the function.
3. Rethrows.

Such a function never keeps non volatile registers in locals. The recompiled sources must be compiled with asynchronous exception handling. The build that `rexglue_project` sets up passes the flag. For a target of your own that compiles generated files, call [`rexglue_apply_recomp_settings`](../reference/cmake.md#rexglue_apply_recomp_settings).

## The Init File

`foobar_init.cpp` connects the generated code to the runtime. It defines:

- `kPPCImageConfig`, a `rex::ppc::PPCImage` that holds the image constants, the register flags and pointers to the tables below. For an entrypoint with DLL modules it also points to the function that registers them. Its `section_digest` holds the section digest of the executable that codegen read. `TitleRuntime::Load` compares it with the game executable (see [Load](../runtime/lifecycle.md#load)).
- `GetRecompiledModule()`, the `rex::kernel::RecompiledModule` of the entrypoint, named after the project and holding `kPPCImageConfig`. A DLL module gets none. In a project with variants, the init file of each tree defines `asia_kPPCImageConfig` and `asia_GetRecompiledModule()` for the variant `asia`, with the module named `foobar-asia`. `GetRecompiledModules()` returns the modules of every variant in manifest order.
- `kPPCFuncMappings`, the guest address and host function of every import and of every function at or above the code base, ending with `{ 0, nullptr }`.
- `kPPCCallUsage`, the argument registers, `r3` to `r10` and `f1` to `f13`, that each function reads at entry.

The `src/main.cpp` that `rexglue init` writes includes `foobar_init.h`, passes `GetRecompiledModule()` to the `TitleApp` constructor, and declares the app with `REX_TITLE_APP`. A project with variants passes `GetRecompiledModules()`. [`TitleRuntime::Load`](../runtime/lifecycle.md#load) reads the mappings into the function table. For a project made with an earlier SDK, see [Updating a Project](../reference/cmake.md#updating-a-project). To run code when a game loads and unloads, derive a module from `RecompiledModule`, override `AttachTitle` and `DetachTitle`, and pass a static instance of it in place of `GetRecompiledModule()`.

### Function Table

The function table maps each guest code address to its host function. Every indirect call, such as a call through a function pointer or a vtable, reads it.

- The table is in guest memory at `REX_FUNCTION_TABLE_BASE`. That is `REX_IMAGE_BASE + REX_IMAGE_SIZE` unless the manifest sets [`function_table_base`](../reference/manifest.md#function-table).
- It holds an 8 byte host pointer for every 4 byte instruction. The slot of a guest address is at `table_base + (address - code_base) * 2`.
- Its size is `(code_size + 0x10000) * 2` bytes. The additional `0x10000` bytes of address range are for thunks after the code.
- Host code writes a slot with `GuestAddressSpace::SetFunction`.

When a call targets an address outside the table or an empty slot, the runtime searches every loaded binary of the game for the function. When none has it, the program logs `Call to invalid or unregistered function` with the address and ends.

## Build Integration

Your `CMakeLists.txt` calls `rexglue_project`, which the SDK package provides. That call reads the generated `sources.cmake` and `dll_targets.cmake`, defines the codegen target and connects the generated files to the program.

```mermaid
flowchart TD
    cmake["rexglue_project"] -- defines --> codegen["Codegen target"]
    manifest["Manifest"] --> codegen
    codegen --> sources["sources.cmake"]
    codegen --> dll["dll_targets.cmake"]
    sources --> recomp["Recompiled objects"]
    hooks["Hooks library"] --> exe["Program"]
    recomp --> exe
    dll --> modules["DLL module libraries"]
    modules -. loaded by .-> exe
```

- The codegen target, `foobar_codegen`, runs `rexglue codegen`. It runs again when the manifest, an included TOML file, a XEX, a hook source file or a file under `template_dir` changes.
- `sources.cmake` lists the generated `.cpp` files of a binary. A change to it, to `dll_targets.cmake` or to the `sources.cmake` of a DLL module makes CMake configure again.
- `rexglue_setup_target` builds the entrypoint sources into the object library `foobar_recompiled`, with the precompiled header, and links it into the program.
- `CMakeLists.txt` builds your hook sources into the object library `foobar_common`, which the program links. See [Weak Symbols](hooks.md#weak-symbols) for why it is an object library.
- `dll_targets.cmake` defines a shared library for each DLL module, built into the folder of the program, which loads it at runtime.
- All of these targets link `rex::sdk`.

See [CMake](../reference/cmake.md) for the functions.
