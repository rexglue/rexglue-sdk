# Generated Code

[Code generation](index.md) writes a folder of C++ source files for each XEX of your project. This page explains how to read the generated functions, what each file is for and how the build compiles them. You need this when you debug a game, write [hooks](hooks.md) or build the files in your own way.

The examples use the project `foobar` from [Getting Started](../getting-started.md). Do not edit the generated files, because codegen overwrites them.

## A Generated Function

Each function of the game becomes one C++ function. A comment shows the original instruction above the code that replaces it:

```cpp
DEFINE_REX_FUNC(sub_82010000) {
	REX_FUNC_PROLOGUE();
	// addi r3,r3,1
	ctx.r3.s64 = ctx.r3.s64 + 1;
	// b 0x82010200
	REX_MUSTTAIL return sub_82010200(ctx, base);
}
```

All functions have the same signature, `void name(PPCContext& ctx, u8* base)`:

| Parameter | Contents |
|---|---|
| `ctx` | The PowerPC registers of the calling thread |
| `base` | The host address where the 4 GiB of guest memory begins |

Arguments and results do not appear in the signature. As on the console, the caller passes them in registers, such as `r3` for the first integer argument and for the result.

`DEFINE_REX_FUNC` defines two symbols, `sub_82010000` and `__imp__sub_82010000`. The code of the game calls the first one, which a hook can replace. The second one always runs the original code. See [How Hooks Are Linked](hooks.md#weak-symbols).

To find the file that contains a function, look up its address in `codegen.partition.json` in the output folder. The number in this file is the number in the name of the source file.

### Names

| Function | Name | Example |
|---|---|---|
| Function without a name in the manifest | `sub_` and the address | `sub_82010000` |
| Function with a `name` in the manifest | The name from the manifest | `LoadConfig` |
| Start address of a XEX | `xstart` | `xstart` |
| Import from the console system (`xboxkrnl`, XAM or XBDM) | `__imp__` and the name of the export | `__imp__NtCreateFile` |
| Import from another XEX of the project | `sub_` and the address of the import | `sub_82F00010` |
| Routine in the `[shim]` table | `rexshim_` and the name of the routine | `rexshim_memcpy` |
| Register save or restore helper | The name of the helper | `__savegprlr_14` |

The SDK provides the code for imports from the console system and for [shims](../runtime/shims.md). The generated files only declare these functions.

In a project with [variants](variants.md), the names in each variant start with the name of the variant, such as `asia_LoadConfig` and `__imp__asia_LoadConfig`. Imports from the console system and shims keep their names.

### Registers

`PPCContext` contains the registers of a thread:

- `r0` to `r31`, `f0` to `f31` and `v0` to `v127`
- `cr0` to `cr7`
- `lr`, `ctr`, `xer`, `reserved`, `msr`, `fpscr` and `vscr`

You select how to read an integer or floating point register with a member such as `ctx.r3.u32`, `ctx.r3.s64` or `ctx.f1.f64`. A condition register field has the bits `lt`, `gt`, `eq` and `so`.

Optimization flags in the manifest can move some registers from `ctx` into local variables. See [Registers in Local Variables](index.md#registers-in-locals).

### Memory

Generated code accesses guest memory with macros such as `REX_LOAD_U32` and `REX_STORE_U32`:

```cpp
	// lwz r11,16(r3)
	ctx.r11.u64 = REX_LOAD_U32(ctx.r3.u32 + 16);
```

The macros add the guest address to `base` and swap the bytes, because the console stores values in big endian order. On some hosts, they adjust addresses from `0xE0000000` too. See [Address Translation](../runtime/memory.md#address-translation).

The name of a macro shows the type of access:

| Macros | Access |
|---|---|
| `REX_LOAD_U8` to `REX_LOAD_U64`, `REX_STORE_U8` to `REX_STORE_U64` | Memory |
| `REX_STACK_LOAD_U8` to `REX_STACK_LOAD_U64`, `REX_STACK_STORE_U8` to `REX_STACK_STORE_U64` | The stack, through `r1` |
| `REX_GPU_LOAD32`, `REX_GPU_STORE32` | A register of the GPU |
| `REX_APU_LOAD32`, `REX_APU_STORE32` | A register of the audio decoder |
| `REX_MM_LOAD_U8` to `REX_MM_LOAD_U64`, `REX_MM_STORE_U8` to `REX_MM_STORE_U64` | Memory or a hardware register, decided by a test of the address at run time |

See [MMIO Blocks](../runtime/memory.md#mmio-blocks) for the addresses of the hardware registers.

### Hardware Register Accesses

Codegen writes the file `codegen.mmio.json` into the output folder. It lists the instructions that access hardware registers, or that might access them. Each entry contains the address of the instruction, the function that contains it and whether it reads or writes.

| List | Contents |
|---|---|
| `matched` | Instructions that access a hardware register |
| `declared` | Instructions that you declared in the `[mmio]` table |
| `guarded` | Instructions that might access a hardware register and test the address each time |
| `unserved` | Instructions that access the range `0x7F000000` outside the hardware registers |
| `unsupported` | Instructions that access a hardware register in a way that codegen does not support. Codegen logs an error for each one and writes a normal memory access, which does not reach the register. |

To remove the address test from code that runs often:

1. Find the instruction in the `guarded` list.
2. Check in a disassembler that it only accesses registers of the GPU, or only registers of the audio decoder.
3. Add its address to the manifest. Use `read` for a load and `write` for a store:

    ```toml
    [entrypoint.mmio.gpu]
    write = [0x82105A00]
    ```

4. Run codegen. The instruction moves to the `declared` list.

Codegen reports an error in these cases:

- The address is not a load or store in a known function.
- The address is in the wrong array.
- The instruction accesses the other device.
- The instruction is in the `unsupported` list.

### Calls and Branches

| PowerPC instruction | Generated C++ |
|---|---|
| `bl` to a function | `name(ctx, base);`, after a line that sets `ctx.lr` to the return address |
| `b` or a conditional branch inside the function | `goto` to a label, such as `goto loc_821F0010;` |
| `b` to another function | `REX_MUSTTAIL return name(ctx, base);`, or a call and `return;` (see [Tail Calls](index.md#tail-calls)) |
| Conditional branch to another function | `if` with a call and `return;` |
| `blr` | `return;` |
| `bctrl` or `blrl`, such as a call through a function pointer | `REX_CALL_INDIRECT_FUNC` |
| `bctr` with a jump table | `switch` over the index register |
| `bctr` without a jump table | `REX_TAIL_INDIRECT_FUNC`, or `REX_CALL_INDIRECT_FUNC` and `return;` |

Generated code finds the target of an indirect call in the [function table](#function-table).

### Exception Scopes

Games can use structured exception handling (SEH), the `__try`, `__except` and `__finally` blocks of the Microsoft compiler. By default, codegen ignores these blocks. If a hardware fault occurs inside one, its `__finally` code does not run.

If a game depends on this code, turn it on in the manifest:

```toml
generate_exception_handlers = true
```

After a fault, the function then runs the code of its `__finally` blocks and passes the exception on to its caller. Codegen does not support `__except` blocks, so their code does not run.

The generated files then need compiler options for asynchronous exceptions. `rexglue_project` sets them. If you compile the files in a target of your own, call [`rexglue_apply_recomp_settings`](../reference/cmake.md#rexglue_apply_recomp_settings).

## Output Files

Each XEX of the project has its own output folder, which `out_directory_path` sets in the manifest. For `foobar`, the folder of the entrypoint is `generated/default`. The names of the C++ files start with the project name, unless the manifest sets [`project_name`](../reference/manifest.md#files-and-identity) for the XEX.

Codegen writes these files for each XEX:

| File | Purpose |
|---|---|
| `foobar_recomp.0.cpp` and higher numbers | Contain the functions. The maximum size of a file is about 1 MiB, unless you [change it](../reference/cli.md#limits). |
| `foobar_funcs.0.h` and higher numbers | Declare the functions that the source file with the same number calls. |
| `foobar_funcs.h` | Declares all functions. Include it in your hooks. |
| `foobar_init.h` | Declares `GetRecompiledModule`. Your `src/main.cpp` includes it. |
| `foobar_init.cpp` | Contains the information that the SDK needs to load the generated code. |
| `foobar_register.cpp` | Adds the functions to the function table and connects imports from other XEX files of the project. |
| `foobar_pch.h` | Precompiled header with the macros that the generated code uses and the addresses of the image. |
| `sources.cmake` | Lists the source files for CMake. |
| `codegen.partition.json` | Lists the number of the source file for each function address. |
| `codegen.mmio.json` | Lists the [accesses to hardware registers](#hardware-register-accesses). |
| `codegen.stamp` | Contains the state of the last run. See [Incremental Output](index.md#incremental-output). |

The folder of the entrypoint contains these additional files:

| File | Purpose |
|---|---|
| `foobar_addresses.h` | Defines the names from the [`[addresses]`](../reference/manifest.md#addresses) table. Written only if the manifest has this table. |
| `module_registry.cpp` | Registers the [DLL modules](../reference/glossary.md#dll-module). Written only if the project has any. |
| `dll_targets.cmake` | Defines a CMake target for each DLL module. Written only if the project has any. |
| `rex_variants.h` | Lists the [variants](variants.md) for the hook macros. |
| `shaders.cmake` | Adds the shader cache to the build if the manifest has a [`[shaders]`](../reference/manifest.md#shaders) section. |
| `program_modules.txt` | Contains the names of the modules in the [module list](../reference/cmake.md#module-list) of the program. CMake writes this file. |
| `codegen.build.stamp` | Marks the last codegen run. The build compares it with the inputs to determine whether codegen must run again. |

### Variants

In a project with [variants](variants.md), the output folder contains the files that all variants share. Each variant has a subfolder with its own functions, such as `generated/asia`:

| Location | Contents |
|---|---|
| Output folder | `foobar_init.h` with `GetRecompiledModules`, `foobar_funcs.h` with the functions that all variants name, `foobar_addresses.h` and `sources.cmake` |
| Folder of a variant | The numbered source files, `codegen.partition.json` and `codegen.mmio.json` of the variant |

Include the headers from the output folder in your own code, not the ones from a variant folder.

### Replacing a Template

Codegen creates the headers and the setup files from templates. You can replace a template, for example to add an include to the precompiled header:

1. Set `template_dir` in the manifest to a folder of your project, such as `templates`.
2. Copy the original template from `resources/templates/codegen/` in the source code of the SDK to `templates/codegen/`. Keep the file name.
3. Edit the copy.

| Template | Output file |
|---|---|
| `pch_h.inja` | `foobar_pch.h` |
| `funcs_h.inja` | `foobar_funcs.h` |
| `init_h.inja` | `foobar_init.h` |
| `init_cpp.inja` | `foobar_init.cpp` |
| `register_cpp.inja` | `foobar_register.cpp` |
| `sources_cmake.inja` | `sources.cmake` |

In a project with [variants](variants.md), three files of the output folder have their own templates:

| Template | Output file |
|---|---|
| `funcs_variants_h.inja` | `foobar_funcs.h` |
| `init_variants_h.inja` | `foobar_init.h` |
| `variants_sources_cmake.inja` | `sources.cmake` |

Compare your copy with the original after each SDK update, because the generated code depends on the macros in these files.

## Loading the Generated Code {#the-init-file}

The function `GetRecompiledModule` returns the generated code of the entrypoint as a [module](../modules/index.md). The `src/main.cpp` that `rexglue init` creates passes it to the app class:

```cpp
#include <rex/app/title_app.h>

#include "generated/default/foobar_init.h"

class FoobarApp : public rex::app::TitleApp {
 public:
  FoobarApp() : TitleApp("foobar", GetRecompiledModule()) {}
};

REX_TITLE_APP(FoobarApp)
```

The module contains a digest of the XEX that codegen read. When the program loads a game, it compares this digest with the XEX in the game folder and reports an error if they differ. See [Runtime](../runtime/index.md#load).

### Function Table

The function table maps each code address of the game to its C++ function. Generated code uses it for calls through function pointers and virtual functions.

By default, the table is in guest memory after the image of the XEX. Its size in bytes is two times the size of the code plus 128 KiB. If another XEX of the game loads into this range, move the table with [`function_table_base`](../reference/manifest.md#function-table).

If a call goes to an address that has no function, the program logs this message and ends:

```
Call to invalid or unregistered function at guest address 0x82001234
```

Add the address to the [`[functions]`](../reference/manifest.md#functions) table of the manifest if it is the start of a function.

## Build Integration

Your `CMakeLists.txt` connects the generated files to the program with functions of the SDK:

```mermaid
flowchart LR
    manifest["Manifest"] --> codegen["foobar_codegen"]
    codegen --> recomp["foobar_recompiled"]
    recomp --> exe["foobar"]
    hooks["foobar_common"] --> exe
    codegen --> dll["DLL modules"]
    dll -. loaded by .-> exe
```

| CMake target | Purpose |
|---|---|
| `foobar_codegen` | Runs `rexglue codegen` when an input changes. |
| `foobar_recompiled` | Object library with the generated code of the entrypoint. |
| `foobar_common` | Object library with your hooks and other source files. |
| `foobar` | The program. |
| `foobar_<name>` | Shared library with the generated code of a DLL module. The program loads it when the game loads the module. |

See [CMake](../reference/cmake.md) for the functions that create these targets.
