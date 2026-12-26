# Codegen Pipeline

`rexglue codegen` reads the [project manifest](../reference/manifest.md) and each XEX it lists, finds the functions in the PowerPC code, and writes a C++ function for each one. The project's CMake build runs it before compiling, and again whenever the manifest, an XEX or a hook source changes. [Generated Code](generated-code.md) shows what it writes.

## Binaries

The manifest lists the entrypoint (the XEX that runs first) and any [DLL modules](../reference/glossary.md#dll-module) (other XEX files that the game loads while it runs). Codegen handles each of them as a separate binary, with its own analysis and its own output folder.

- A DLL module is named by the file name of its XEX without the extension, with each `.` and space replaced by `_`.
- `--target` limits a run to the DLL modules you list. Codegen always processes the entrypoint.

Each DLL module is a `[[modules]]` table in the manifest. When the manifest has one or more, codegen writes two additional files into the entrypoint folder (see [Output Files](generated-code.md#output-files)).

## Steps

Codegen loads its inputs once, analyzes each binary whose inputs changed, and then writes the C++ of every binary it analyzed.

```mermaid
flowchart TD
    manifest["Parse manifest"] --> hooks["Scan hook sources"]
    hooks --> images["Load images"]
    images --> stamp{"Inputs changed?"}
    stamp -->|no| more{"More binaries?"}
    stamp -->|yes| register
    subgraph analyze["Analyze"]
        register["Register"] --> scan["Scan"]
        scan --> discover["Discover"]
        discover --> gap["Gap fill"]
        gap --> merge["Merge"]
        merge --> validate{"Validate"}
    end
    validate -->|errors| fail(["Stop"])
    validate -->|ok| more
    more -->|yes| stamp
    more -->|no| write["Write files"]
```

A validation error in any binary stops the run before codegen writes any file. With `--force`, codegen logs the errors as warnings and writes the files anyway. In those files, a call or branch to an address inside no function is a `REXCPU_FATAL` line, which ends the program when the game reaches it. Use `--force` to read the generated code around a failed branch, and fix the errors before you run the program.

### Load

Codegen parses the manifest and the TOML files it includes. Keys at the top level of the manifest form the shared layer, which applies to every binary. See [Includes](../reference/manifest.md#includes) for how the shared layer merges into each binary.

Next, codegen reads the folders in `[project].hook_sources` for mid function hooks declared in C++ (see [Hook Sources](hooks.md#hook-sources)).

Then codegen loads the binaries with the XEX loader of the SDK runtime, the same loader that a built program uses. The loader reads files from the game root, the folder that holds the game files. The game root is `[project].game_root`, or by default the folder of the entrypoint, and the entrypoint and every DLL module must be inside it. The game root can be a folder, a package or a disc image file. For a package or an image, codegen mounts it as a built program does and reads each `file_path` as a path inside it.

### Incremental Output

Codegen skips a binary whose inputs have not changed since the last run.

- The output folder of each binary holds `codegen.stamp`, with a fingerprint of the inputs and the list of files that the last run wrote.
- A binary is skipped when its fingerprint matches and all of those files exist.
- `--ignore-stamp` and `--force` turn off the check.

The fingerprint hashes file content, not modification times. It covers:

- the SDK version, the built in templates, the [limits](../reference/cli.md#limits) and the analysis settings
- the mid function hooks read from the hook sources
- the XEX, the manifest and every included TOML file
- every file under `template_dir`, the manifest key that points to a folder of templates to use in place of the built in ones

## Analysis

Analysis builds the list of functions in a binary, with the start, the end and the code of each. It runs in six phases.

### Register

Analysis starts from the functions that the binary and the manifest list:

- Import thunks. An import thunk is a short stub through which guest code calls a function that the binary imports. A thunk for an xboxkrnl, XAM or XBDM function becomes `__imp__` and the export name, and a thunk for a function of another binary of the game becomes `sub_` and its address.
- Millicode. The compiler that built the XEX saves and restores the non volatile registers through shared helper routines, such as `__savegprlr_14` and `__restgprlr_14`, called millicode. Analysis finds them by their instruction patterns.
- The `[functions]` entries of the manifest.
- The `.pdata` entries. `.pdata` is the section in which the compiler writes the start and length of most functions, for exception unwinding.
- The handlers, filters and unwind actions that the C++ exception tables and the SEH tables of the binary list.

The manifest can give the guest address of the game's `longjmp` function in [`longjmp_address`](../reference/manifest.md#setjmp-and-longjmp). Analysis then treats every call to that address as a call that does not return, and codegen writes it as a call to the SDK function `ppc_longjmp`.

### Scan

Scan splits each executable section into code regions. A code region is a run of instructions between padding, and padding is one or more 32 bit words of value 0. Discover uses the regions as the outer limit of a function whose size is unknown.

### Discover

Discover follows the instructions of each registered function from its start and splits them into basic blocks. It repeats in passes until a pass finds no new function.

- A function sized by `.pdata` or a `[functions]` entry stays inside that size.
- Discover reads any other function up to the end of its code region.

New functions come from three places:

- A `bl` (branch and link, a call) to an address outside the current function makes that address a function.
- A `bctr` (an indirect branch through the count register) with no condition is read as a jump table. Analysis reads the targets from the table, unless a `[[switch_tables]]` entry gives them. The range check on the index before the `bctr` gives the number of entries. Without one, the table ends at the first entry that is not a valid target, that overlaps the code the table points to, or that starts a function. A target past the end of the function extends the function.
- The vtable scan finds the vtables of C++ classes, the tables of virtual function pointers, through the MSVC RTTI complete object locators in `.rdata`, and makes every slot a function.

A `b` (an unconditional jump) to an address outside the current function stays a pending jump until Merge resolves it.

See [Limits](../reference/cli.md#limits) for the limits on passes and jump table entries.

### Gap Fill

After Discover, some code inside a code region belongs to no function, for example a function that the game reaches only through a pointer. Gap fill makes a function of each such run of instructions that reaches a return or a branch. These functions get the default `sub_` name, and an indirect call can reach them at runtime.

### Merge

Merge resolves each pending jump. A target inside the function is a label, and a target at the start of another function or an import is a tail call.

Merge marks the register sharing functions. Such a function continues the work of its caller and reads the register values the caller left. Codegen keeps its non volatile registers in `ctx` (see [Registers in Locals](#registers-in-locals)), and a call to it first writes the locals of the caller back to `ctx`. Two kinds of function are marked:

- the funclets that the exception tables list. A funclet is a small function that the compiler makes from a `__finally` or `__except` block, a C++ `catch` block or an unwind action.
- every `[functions]` entry with `share_registers = true`

### Validate

Validate checks every direct `b` and `bl`. A branch fails in two cases. Its target is outside the current function and inside no function that codegen has found, or its target is inside a block of millicode helpers but is not the start of one of the helpers. Each failure is an analysis error, and any error stops the run unless `--force` is passed. [Getting Started](../getting-started.md#fix-analysis-errors) shows how to fix one.

## Writing the Files

Each function becomes a `DEFINE_REX_FUNC` body, the form shown in [A Generated Function](generated-code.md#a-generated-function). A function with SEH scopes (`__try` blocks) gets exception wrappers only when the manifest sets `generate_exception_handlers = true`. Without the key, a hardware fault inside such a function runs none of its `__finally` handlers. Set it for a game that relies on these handlers (see [Exception Scopes](generated-code.md#exception-scopes)).

### Partitioning

Codegen splits the functions of a binary across numbered source files of about `--max_file_size_bytes` each, 1 MiB by default. A function stays in the same file from one run to the next, to limit how many files a small change recompiles. The placements are in `codegen.partition.json` in the output folder. If you remove that file or change `--max_file_size_bytes`, codegen places every function again.

- Codegen rewrites only the files whose content changed.
- Codegen removes the generated files that this run did not write, including the files named with the earlier file name prefix after a change to `[project].name` (see [Output Files](generated-code.md#output-files)).

## Optimizations

Codegen always applies tail calls and the memory access classes below. The rest are flags in the manifest (see [Register and Codegen Flags](../reference/manifest.md#register-and-codegen-flags)). Each flag defaults to false, and `rexglue init` writes none of them.

| Flag | Effect | Caution |
|---|---|---|
| `ctr_as_local`, `xer_as_local`, `reserved_as_local`, `cr_as_local`, `non_argument_as_local` | Moves registers into C++ locals. See [Registers in Locals](#registers-in-locals). | |
| `non_volatile_as_local` | Moves the non volatile registers into locals and removes the save and restore helper calls. | Some functions read zero. See [Non Volatile Live Ins](#non-volatile-live-ins). |
| `forward_stack_stores` | Reuses a value stored on the stack without a memory read. See [Stack Slot Forwarding](#stack-slot-forwarding). | |
| `skip_lr` | Removes link register reads and writes. | Breaks a game that reads the link register as data. |
| `skip_msr` | Removes machine state register reads and updates. | Breaks a game that reads the interrupt enable bit. |

`[accuracy]` defaults to fast, which differs from the console in rounding. See [Accuracy](#accuracy).

### Tail Calls

A branch to another function is written as `REX_MUSTTAIL return name(ctx, base);`, which Clang compiles to a guaranteed tail call, so a chain of such branches runs in constant host stack. See [Calls and Branches](generated-code.md#calls-and-branches).

Some branches are written as a call followed by `return;` instead, such as a branch that has a [mid function hook](hooks.md#mid-function-hooks) attached `after` it, a branch in an SEH function and a branch to an import.

### Restore Exits and Millicode

A restore exit is a branch to a millicode restore helper at the end of a function, which restores the non volatile registers and returns.

- `non_volatile_as_local` removes every call to a save or restore helper, and a restore exit becomes `return;`.
- The removal skips a function that is millicode itself, a register sharing function, and a function with SEH scopes when `generate_exception_handlers` is true.

### Registers in Locals

A generated function keeps the guest registers in `PPCContext`, the register state of the guest thread. The `*_as_local` flags move them into C++ locals, which Clang can keep in host registers.

| Flag | Registers in locals |
|---|---|
| `ctr_as_local` | `ctr` |
| `xer_as_local` | `xer` |
| `reserved_as_local` | `reserved` |
| `cr_as_local` | `cr0` to `cr7` |
| `non_argument_as_local` | `r0`, `r11`, `r12`, `f0`, `v32` to `v63` |
| `non_volatile_as_local` | `r14` to `r31`, `f14` to `f31`, `v14` to `v31` and `v64` to `v127` |

- `r1` to `r10`, `r13`, `f1` to `f13` and `v0` to `v13` always stay in `ctx`.
- `non_argument_as_local` and `non_volatile_as_local` do not apply inside millicode, and `non_volatile_as_local` skips the functions listed under [Restore Exits](#restore-exits-and-millicode).

### Non Volatile Live Ins

`non_volatile_as_local` gives each function its own copy of the non volatile registers, set to zero. That is correct for a function that follows the calling convention, which never reads a non volatile register before it writes it. Some code from the Xbox 360 compiler breaks the convention. Internal helpers, and functions that the compiler split from a larger one, read non volatile registers that their caller set. With their own copy they read zero.

With `non_volatile_as_local`, codegen looks for these functions after analysis and logs one warning for each, then a summary.

```
0x82345678 reads r30-r31 before it writes them
0x8234ABCD reads r31 before it writes them
2 functions read non volatile registers before they write them. These are values their caller set, but with non_volatile_as_local each function has its own copy, so they read zero. Give them share_registers = true in [functions]
```

Codegen does not change the generated code for them. For each address in a warning, add an entry to `[functions]`:

```toml
[entrypoint.functions]
0x82345678 = { share_registers = true }
0x8234ABCD = { share_registers = true }
```

The function then keeps its registers in `ctx`, and its callers copy their locals to `ctx` around the call.

The check covers `r14` to `r31`, `f14` to `f31`, `v14` to `v31` and `v64` to `v127`. It reports a function that reads one of them on some path before it writes it. A direct call or tail branch reads what its target reads, and the check reports a caller that passes such a register on without writing it. These cases are not reads:

- A store through `r1`, which saves a register in the frame as a prologue does.
- An instruction that clears a register from itself, such as `xor r30,r30,r30` or `vxor128 v96,v96,v96`.
- A call to a register save or restore helper, to `setjmp_address` or to `longjmp_address`. The functions at those addresses are not reported.

The check does not report a register that the function writes itself, other than the reload through `r1` in an epilogue.

### Link and Machine State Registers

`skip_lr` removes the `mflr` read (which copies the link register to a general register) and the writes to the link register, except the write of a `bl` to an import. Use it only for a game that never reads the link register as data.

Guest code turns interrupts off and on by writing the machine state register (MSR) with `mtmsrd`, and reads it with `mfmsr`. Generated code keeps the MSR in `ctx.msr`. The interrupt enable bit is bit `0x8000`, and a `mtmsrd` from `r13` clears it. The macros `REX_CHECK_GLOBAL_LOCK`, `REX_ENTER_GLOBAL_LOCK` and `REX_LEAVE_GLOBAL_LOCK` in the generated code read and write this bit. They take no lock.

`skip_msr` removes the `mfmsr` read and the MSR update at `mtmsrd`. Use it only for a game that does not read the interrupt enable bit.

### Stack Slot Forwarding

With `forward_stack_stores`, a load through `r1` reuses a value written through `r1` at the same offset and width in the same basic block, without reading guest memory. The reuse ends at a store through any other register, at a call and at an instruction that writes `r1`.

```cpp
fwd0.u32 = ctx.r11.u32;
REX_STACK_STORE_U32(ctx.r1.u32 + 80, fwd0.u32);
// ...
ctx.r3.u64 = fwd0.u32;
```

### Memory Accesses

The GPU and APU registers are memory mapped (MMIO). Guest code reads and writes them as memory at fixed guest addresses, in two register blocks. Codegen classifies every load and store by its address.

- When codegen can prove that the address of a 32 bit access is in a register block, the access is a direct call to the recipient of that block. The recipient is the host object that implements the registers (see [Attaching a Recipient](../runtime/memory.md#attaching-a-recipient)).
- An `[mmio.gpu]` or `[mmio.apu]` entry declares an access whose address the analysis cannot prove.
- An access of another width to a block, and any access that might reach a block, tests the address at runtime.
- On some hosts, a generated access to a guest address of `0xE0000000` or above adds `0x1000` to the address (see [Memory](generated-code.md#memory)). An access through `r1` never adds it, because every guest stack is below `0xE0000000`. A Debug build asserts that.

See [Memory](generated-code.md#memory) for the macros and [MMIO Blocks](../runtime/memory.md#mmio-blocks) for the blocks.

### Accuracy

The `[accuracy]` table selects fast or exact code for these instructions:

- the vector multiply add instructions and dot products
- the reciprocal, reciprocal square root and exponent estimates
- the loads and stores of 32 bit floats

The two values are:

- Fast, the default, uses host float operations, whose rounding, denormal and NaN results differ from the console.
- Exact gives results that match the console bit for bit.

See [`[accuracy]`](../reference/manifest.md#accuracy).
