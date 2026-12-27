# Code Generation

Xbox 360 games contain PowerPC machine code that a PC cannot run. The SDK translates this code to C++ before you build your program. This step is called code generation, or codegen. Your compiler then builds the C++ into a native executable.

The command `rexglue codegen` does the work. It reads the executables (XEX files) that your [project manifest](../reference/manifest.md) lists, finds the functions in them and writes a C++ function for each one. For example, a function that adds one to its argument becomes this code:

```cpp
DEFINE_REX_FUNC(sub_82010000) {
	REX_FUNC_PROLOGUE();
	// addi r3,r3,1
	ctx.r3.s64 = ctx.r3.s64 + 1;
	// blr
	return;
}
```

You do not edit these files, because codegen overwrites them. You change the result with the manifest and with hooks in your own source files.

## Running Codegen

The build of your project runs codegen for you. The `CMakeLists.txt` that `rexglue init` creates contains this call:

```cmake
rexglue_project(foobar OUTPUT_DIR generated/default)
```

The build runs codegen before it compiles your program. It runs it again when the manifest, a file that the manifest includes, a XEX or a hook source changes.

You can run the same step from the project folder, for example to check a change to the manifest without compiling:

```
rexglue codegen foobar_manifest.toml
```

The command ends with a summary:

```
Codegen summary: 12 written, 3 unchanged, 0 deleted, 1 module(s) up to date
```

See [Command Line](../reference/cli.md#codegen) for the options.

## Output

Codegen writes the C++ files into the output folder that the manifest sets, such as `generated/default`. The numbered files, such as `foobar_recomp.0.cpp`, contain the functions of the game. The build writes the folder again when it is missing, so you can exclude it from version control.

[Generated Code](generated-code.md) explains the files and shows how to read the functions.

## Working on a Project

After codegen runs for the first time, most of the work on a project consists of these tasks:

| Task | Where to make the change |
|---|---|
| Fix a function that codegen did not find | The [`[functions]`](../reference/manifest.md#functions) table of the manifest |
| Change or replace a function of the game | A [hook](hooks.md) in your source files |
| Replace a library routine of the game, such as `memcpy` | A [shim](../runtime/shims.md) in the manifest |
| Support several releases of the game | One [variant](variants.md) for each release |
| Make the generated code faster | The [optimization](#optimizations) flags in the manifest |

### Analysis Errors

Before codegen writes the code of a binary, it checks that the target of every direct call and jump is inside a known function. If codegen finds a target outside every function, it lists the error and stops:

```
UnresolvedCall (1):
  0x82001234 from 0x82000F00: bl 0x82001234 from 0x82000F00 has a target in no function
```

This error is common in a new project. To fix it, add the start address of the missing function to the manifest:

```toml
[entrypoint.functions]
0x82001234 = {}
```

[Getting Started](../getting-started.md#fix-analysis-errors) shows the steps to find the address.

You can pass `--force` to write the files despite the errors, for example to read the code around a failed call. Each unresolved call then becomes a line that ends the program when the game reaches it. Fix the errors before you run the program.

## How Codegen Works {#steps}

Codegen processes each binary of the project in the same way. A binary is the entrypoint, which is the main XEX of the game, or a [DLL module](../reference/glossary.md#dll-module), which is another XEX that the game loads while it runs. Each binary has its own output folder.

```mermaid
flowchart LR
    manifest["Manifest"] --> load["Load"]
    xex["XEX files"] --> load
    hooks["Hook sources"] --> load
    load --> analyze["Analyze"]
    analyze --> validate{"Validate"}
    validate -->|errors| stop(["Stop"])
    validate -->|no errors| write["Write C++"]
```

An analysis error in the entrypoint or in a DLL module stops the run before codegen writes any files. In a project with [variants](variants.md), codegen analyzes and writes one variant after the other. If a variant has an error, the files of the variants before it are written.

The entrypoint and all DLL modules must be inside the game root, which is the folder that contains the game files. By default, this is the folder of the entrypoint. You can set [`game_root`](../reference/manifest.md#project) to another folder, or to a package or disc image that contains the files.

### Analysis

The analysis builds a list of all functions in a binary. These are its phases:

| Phase | Purpose |
|---|---|
| Register | Collects the functions that are known from the start. They come from the `[functions]` table, from the imports, and from the tables that the compiler of the game wrote into the XEX. |
| Scan | Divides the code sections into regions, which are separated by zero words. |
| Discover | Follows the instructions of each function and adds the targets of calls. It finds the targets of jump tables, and the virtual functions of C++ classes that have type information (RTTI). |
| Gap fill | Creates functions from code that no other function covers, such as a function that is called only through a pointer. |
| Merge | Resolves each jump that leaves a function, either as a jump inside the same function or as a call to another function. |
| Validate | Checks the target of every direct call and jump. |

You can correct the result of the analysis in the manifest:

- [`[functions]`](../reference/manifest.md#functions) adds a function or sets its size or name.
- [`[[switch_tables]]`](../reference/manifest.md#switch_tables) lists the targets of a jump table.
- [`[[invalid_instructions]]`](../reference/manifest.md#invalid_instructions) marks data inside a code section.
- [`setjmp_address` and `longjmp_address`](../reference/manifest.md#setjmp-and-longjmp) identify these two functions in a game that uses them.

### Incremental Output

Codegen skips a binary when nothing that affects its output changed since the last run. It compares the content of these inputs, not their dates:

- The XEX, the manifest and the files that the manifest includes
- The hooks in your source files
- Your own templates, if the manifest sets `template_dir`
- The SDK version and the [limits](../reference/cli.md#limits) on the command line

The file `codegen.stamp` in the output folder contains the result of the last run. Pass `--ignore-stamp` to generate all files again.

When codegen does run, it writes only the files whose content changed and keeps each function in the same file as before. A small change to the manifest therefore recompiles few files.

!!! warning "Do not put your own files in the output folder"
    Codegen removes files from earlier runs that it no longer writes. This includes every `.cpp`, `.h` and `.cmake` file whose name starts with the project name and an underscore.

## Optimizations

By default, codegen writes code that follows the PowerPC code closely. You can turn on flags that produce faster code. Add them to the manifest above the `[project]` section:

```toml
ctr_as_local = true
xer_as_local = true
cr_as_local = true
```

| Flag | Effect | Safe to use |
|---|---|---|
| `ctr_as_local`, `xer_as_local`, `reserved_as_local`, `cr_as_local`, `non_argument_as_local` | Keeps registers in local variables. | If the functions of the game do not pass values to each other in these registers |
| `non_volatile_as_local` | Keeps the registers that functions preserve in local variables. | After you fix the [warnings](#non-volatile-registers) |
| `forward_stack_stores` | Reuses a value that was written to the stack without reading it back. | If no other thread writes to the stack of a running function |
| `skip_lr` | Removes the code that updates and reads the link register. | If the game does not read the link register as data |
| `skip_msr` | Removes the code that updates and reads the machine state register. | If the game does not read the interrupt state |

Turn the flags on after the game runs, and test the game after each change. See [Code Generation Flags](../reference/manifest.md#register-and-codegen-flags) for the registers that each flag affects.

### Registers in Local Variables {#registers-in-locals}

Generated code keeps the PowerPC registers in the structure `PPCContext`, which every function receives as `ctx`. Each access to a register is then an access to memory. The flags whose names end in `_as_local` move registers into C++ local variables, which the compiler can keep in registers of the host CPU.

The registers that pass arguments and results, the stack pointer `r1` and the registers `r2` and `r13` always stay in `ctx`.

### Non-Volatile Registers {#non-volatile-registers}

By convention, a PowerPC function must preserve the non-volatile registers, which are `r14` to `r31`, `f14` to `f31`, `v14` to `v31` and `v64` to `v127`. With `non_volatile_as_local`, each function has its own copy of them, which starts at zero.

Some functions of a game break the convention and read a value that their caller left in one of these registers. With the flag, they read zero. Codegen logs a warning for each such function:

```
0x82345678 reads r30-r31 before it writes them
```

To fix the warning, add the function to the manifest with `share_registers`:

```toml
[entrypoint.functions]
0x82345678 = { share_registers = true }
```

The function then uses the registers of its caller. The compiler of the game creates separate functions for exception handlers. These functions share the registers automatically and need no entry.

### Register Save and Restore Helpers {#restore-exits-and-millicode}

Xbox 360 compilers save and restore the non-volatile registers with shared helper functions, such as `__savegprlr_14` and `__restgprlr_14`. These helpers are called millicode. Codegen finds them by their instructions. A `[functions]` entry at the address of a helper is an error. A call or jump into the middle of a helper is an analysis error, and its message contains `is inside a millicode run`.

With `non_volatile_as_local`, codegen removes the calls to the helpers, because each function has its own copy of the registers. It keeps the calls and leaves the non-volatile registers in `ctx` in these functions:

- The helpers themselves
- Functions with `share_registers`
- Functions with [exception scopes](generated-code.md#exception-scopes), if `generate_exception_handlers` is on

### Link and Machine State Registers

The link register (LR) contains the address to which a function returns. Generated functions return like C++ functions and do not need it. With `skip_lr`, a hook can no longer read the address of its caller from `ctx.lr`.

The machine state register (MSR) contains the bit that enables interrupts. Games clear and set this bit around short critical sections. Generated code only stores the bit for the game to read, so `skip_msr` does not change how threads run.

### Tail Calls

A function that ends with a jump to another function becomes a guaranteed tail call. A long chain of such jumps does not use more of the host stack. This optimization is always on.

Codegen writes a normal call and a `return` instead in a few cases, such as a conditional jump, a jump to an import, or a jump that has a [mid function hook](hooks.md#mid-function-hooks) after it.

## Hardware Registers {#memory-accesses}

A game controls the GPU and the audio decoder through hardware registers, which it reads and writes like memory. Codegen finds these accesses and turns them into calls to the SDK.

If codegen cannot determine whether an instruction accesses a hardware register, the generated code tests the address each time the instruction runs. The result is correct, but it is slower in code that runs often. You can declare such an instruction in the [`[mmio]`](../reference/manifest.md#mmio) table of the manifest to remove the test. [Hardware Register Accesses](generated-code.md#hardware-register-accesses) shows how to find the instructions.

## Accuracy

Some floating point instructions of the console give slightly different results from the instructions of a host CPU. By default, codegen uses fast host instructions for them. If a game depends on the exact result, set the instruction to `exact` in the manifest:

```toml
[accuracy]
vmaddfp = "exact"
```

See [`[accuracy]`](../reference/manifest.md#accuracy) for the instructions that you can set.

## Troubleshooting

| Message | Solution |
|---|---|
| `... has a target in no function` | Add the missing function to the manifest. See [Analysis Errors](#analysis-errors). |
| `Entrypoint XEX not found: ...` | Copy the game files into the project, or correct `file_path` in the manifest. |
| `Entrypoint XEX '...' resolves outside game root '...'` | Set `game_root` in the `[project]` section to a folder that contains all XEX files of the project. |
| `Manifest entries are in no binary image: ...` | The addresses in the message belong to no XEX of the project. Correct or remove these entries. |
| `out_directory_path '...' is shared by ...` | Give each binary its own output folder. |
| `Unresolved call from 0x... to 0x...` when the program runs | The code was generated with `--force`. Fix the analysis errors and build again. |
