# Hooks

A hook is host C++ code that takes the place of, or runs inside, a recompiled guest function. Hooks are how a project changes the behavior of the generated code without editing it. There are three kinds:

- A function hook replaces a whole function.
- A detour is a function hook that wraps the original function. Its body must call the original on every path.
- A mid function hook runs at one instruction inside a function.

`rexglue init` creates a source file for your hooks, named after the project. For the project `foobar` from [Getting Started](../getting-started.md), it is `src/foobar_hooks.cpp`.

A hook reaches the loaded game through two macros from `rex/kernel/title_runtime.h`. `REX_RUNTIME()` returns the `TitleRuntime` (see [Reaching the Runtime](../runtime/kernel.md#reaching-the-runtime)), and `REX_GUEST_MEMORY()` returns its guest memory (see [Checked Access](../runtime/memory.md#checked-access)). Each returns null when no game is loaded.

## Function Hooks

### Weak Symbols

Every generated function has two symbols. The body is `__imp__name`, and `name` is a weak symbol that runs the body. On Windows and Linux, `name` is a weak alias of `__imp__name`. On macOS, `name` is a separate weak function that tail calls `__imp__name`, because Mach-O has no alias that another definition can replace.

Guest code calls `name`, in direct calls and in indirect calls through the [function table](generated-code.md#function-table). When your code defines `name`, the linker uses your definition in place of the weak one. Every call then reaches your hook, and your hook can call the original as `__imp__name`.

In a project with [variants](variants.md), each tree has its own pair of symbols, and the hook macros define your hook for every variant. See [Hooks and Host Code](variants.md#hooks-and-host-code).

!!! note "Hooks go in an object library"
    A hook built into a static library is never called, and the build gives no error. The linker takes an object file out of a static library only to resolve an undefined symbol, and the weak `name` from the generated code has defined it. Build hook sources as an `OBJECT` library. The `CMakeLists.txt` that `rexglue init` writes builds `src/foobar_hooks.cpp` into the object library `foobar_common`.

### Function Hook Macros

The macros are in `rex/ppc/hook.h`. Each macro except `REX_IMPORT` defines an `extern "C"` function at namespace scope, and takes the symbol name of the function it replaces.

| Macro | Arguments and effect |
|---|---|
| `REX_HOOK` | Takes a symbol name and a host function. Calls the host function with arguments read from the guest registers and writes the result to `r3`, `f1` or `v1`. |
| `REX_HOOK_RAW` | Takes a symbol name. Opens a body with `ctx` and `base` in scope. |
| `REX_DETOUR` | Takes a symbol name, a return type and a parameter list. The body must call the [original](#detours) on every path. |
| `REX_STUB` | Takes a symbol name. Logs a stub message and leaves `r3` unchanged. |
| `REX_STUB_LOG` | Takes a symbol name and a message, and logs the message with the stub message. |
| `REX_STUB_RETURN` | Takes a symbol name and a value. Logs the value and writes it to `r3`. |
| `REX_IMPORT` | Lets host code call a guest function. Takes the symbol of the guest function, a name for the host callable and its signature, and declares that callable with internal linkage. |

```cpp
#include <rex/ppc/hook.h>

static u32 AddOne(u32 value) {
  return value + 1;
}

REX_HOOK(sub_82010000, AddOne);
```

A stub logs a warning on its first call. Later calls log at the `dev` level, which is below `debug` (see [Levels](../app/logging.md#levels)).

When the runtime stops a guest thread, such as at shutdown, it sets a stop request for it. `REX_HOOK` and `REX_DETOUR` check for the request before and after the host function runs, and unwind the guest thread when it is set. `REX_HOOK_RAW` does not check. A hook that waits or loops for a long time delays the stop until it returns.

### Calling a Guest Function

`REX_IMPORT` declares a host callable for a guest function. It takes the symbol, a name for the callable and the signature. Arguments and the result are translated as for `REX_HOOK` (see [Argument Translation](#argument-translation)).

```cpp
#include <rex/ppc/hook.h>

REX_IMPORT(ExampleFunction, example_function, u32(u32, u32));

static u32 AddTwice(u32 value) {
  return example_function(value, value);
}

REX_HOOK(sub_82010000, AddTwice);
```

- To call the original body of a function that you hooked, import its `__imp__` symbol.
- `REX_EXTERN(__imp__name);` declares the raw function for a `REX_HOOK_RAW` body, which calls it as `__imp__name(ctx, base)`.
- The callable saves every register before the call and restores it after, except the floating point mode, which stays as the callee left it.

A guest function that takes a pointer needs memory at a guest address. `rex::ppc::StackFrame` in `rex/ppc/stack.h` pushes space on the guest stack of the calling thread and releases it at the end of the C++ scope.

- `Push<T>()` pushes zeroed storage for a `T`, and `Push(value)` pushes a value. Integers, floats and enums are stored big endian.
- `PushString` and `PushWideString` push a terminated string.
- Each call returns a `MappedPtr` that holds the host pointer and the guest address.
- A pushed type cannot hold a host pointer or a `MappedPtr`.
- Frames close in reverse order, and none may stay open across a guest `SwitchToFiber`.

### Export Macros

The SDK implements each kernel export as a function named `__imp__` plus the export name, such as `__imp__NtCreateFile`. A project replaces an export when the game needs another result than the SDK gives, for example a fixed language. To replace or stub one, define its `__imp__` symbol with one of the export macros.

| Macro | Arguments | Works like |
|---|---|---|
| `REX_EXPORT` | The `__imp__` symbol and the host function to call | `REX_HOOK` |
| `REX_EXPORT_STUB` | The `__imp__` symbol | `REX_STUB` |
| `REX_EXPORT_STUB_RETURN` | The `__imp__` symbol and the value to return in `r3` | `REX_STUB_RETURN` |

This example makes `XGetLanguage` return English to the game:

```cpp
#include <rex/kernel/types/content.h>
#include <rex/ppc/hook.h>

static u32 GetEnglish() {
  return static_cast<u32>(rex::kernel::XLanguage::kEnglish);
}

REX_EXPORT(__imp__XGetLanguage, GetEnglish)
```

### Argument Translation

`REX_HOOK` reads the arguments of the host function from the guest registers by the PowerPC calling convention:

- An integer, a pointer, a `be_` value and a `MappedPtr` take the next of `r3` to `r10`, then 8 byte guest stack slots from `r1 + 0x50`.
- A float goes in the next of `f1` to `f13`, and uses up the next of `r3` to `r10`.
- A `PPCVRegister` goes in the next of `v1` to `v13`, and uses no integer slot.

Three SDK types appear in hook signatures:

- The `be_` aliases, such as `be_u32`, hold a big endian value in guest byte order. Reading the value swaps the bytes to host order.
- `rex::memory::MappedPtr` is a host pointer that keeps the guest address it maps.
- `rex::ppc::ByValue` wraps a structure of `be_` fields passed by value.

| Parameter type | Value |
|---|---|
| `u8` to `u64`, `i8` to `i64`, `bool`, enums | The slot, cast to the type. |
| `f32`, `f64` | The float register, or the stack slot. |
| `T*` | Null for 0, otherwise the host pointer of the guest address. |
| `MappedPtr` | Null for 0, otherwise a host pointer that keeps its guest address. |
| `be_u32` and the other `be_` aliases | The slot is stored as is, so reading the parameter returns the slot value with its bytes swapped. |
| `PPCVRegister` | The vector register. |

| Result type | Result |
|---|---|
| `ByValue` over 8 bytes | Written through the hidden pointer that the guest passes in `r3`. The visible arguments move up by one slot. |
| `ByValue` of 8 bytes or less | Packed into `r3`. |
| Pointer | The guest address, in `r3`. |
| Float | `f1`. |
| Vector | `v1`. |
| Integer | `r3`, sign or zero extended to 64 bits by the signedness of the type. |

## Detours

```cpp
#include <rex/ppc/hook.h>

REX_DETOUR(ExampleFunction, u32, (u32 count)) {
    return original(count + 1) + 1;
}
```

- `original` calls `__imp__ExampleFunction` on the current register state of the thread.
- A detour that returns `void` leaves the registers as the original left them.
- A detour cannot return a structure over 8 bytes by value.
- To replace a function without calling the original, use `REX_HOOK`.
- Do not detour a function that can switch fibers with `SwitchToFiber` before it returns. The SDK tracks the running detours per host thread, and a fiber switch inside one breaks the tracking.

### Context Form

If the parameter list starts with `PPCContext& ctx`, the body can read and write every register, and calls the original as `original(ctx, args...)`. Use it when the hook needs a register that is not an argument, such as `ctx.lr` to find the caller.

```cpp
REX_DETOUR(ExampleFunction, u32, (PPCContext& ctx, u32 count)) {
    if (ctx.lr == 0x82001234) {
        count = 0;
    }
    return original(ctx, count);
}
```

### Debug Checks

In a Debug build, a detour logs an error and asserts when:

- the body returns without calling `original`
- a [`StackFrame`](#calling-a-guest-function) opened in the body has not closed
- `r2` or `r13` changed

It logs one warning when:

- the parameter list leaves out an argument register that the function reads
- the body writes through `ctx` to a register that the generated code keeps in a local (see [Registers in Locals](codegen-pipeline.md#registers-in-locals)). The generated code can miss such a write.

## Logging a printf Style Function

`rex/kernel/title_debug_output.h` declares `PrintfCall`, which formats a printf style call from the registers of a hook, and `ITitleDebugOutput`, which logs text as lines. See [Debug Text of the Title](../runtime/kernel.md#debug-text-of-the-title) for how the lines are logged.

This hook logs a variadic function whose format is its second argument, as one line per call, and then runs the original:

```cpp
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/hook.h>

REX_EXTERN(__imp__ExamplePrint);

REX_HOOK_RAW(ExamplePrint) {
    auto& out = rex::kernel::GetCurrent().GetDebugOutput();
    if (out.IsEnabled()) {
        if (auto text = rex::kernel::PrintfCall::FromVarArgs(ctx, 1).Format()) {
            out.Write(*text, out.GetEncoding());
            out.Flush();
        }
    }
    __imp__ExamplePrint(ctx, base);
}
```

The same with `REX_DETOUR`, which always runs the original and keeps its result:

```cpp
REX_DETOUR(ExamplePrint, u32, (PPCContext& ctx, u32 color, u32 format)) {
    auto& out = rex::kernel::GetCurrent().GetDebugOutput();
    if (out.IsEnabled()) {
        if (auto text = rex::kernel::PrintfCall::FromVarArgs(ctx, 1).Format()) {
            out.Write(*text, rex::kernel::TextEncoding::kShiftJIS);
            out.Flush();
        }
    }
    return original(ctx, color, format);
}
```

`PrintfCall` reads the call:

- `PrintfCall::FromVarArgs(ctx, index)` reads the format pointer from argument `index` and the values after it, first from `r3` to `r10` and then from the stack slots.
- `PrintfCall::FromVaList(ctx, format_index, list_index)` reads the values from the guest `va_list` in argument `list_index`.
- `Format` returns the text in the encoding of the game, cut at `max_length` bytes (4096 by default). It reads guest memory only where the game could read it and writes none, and a `%n` conversion stores no count. It leaves the registers unchanged.

When `Format` fails, the error code is a `PrintfError`.

| `PrintfError` | Cause |
|---|---|
| `kNoMemory` | The context has no guest memory. |
| `kUnreadableFormat` | The format pointer is 0 or not readable. |
| `kUnterminatedFormat` | The format has no terminator in 4096 bytes. |
| `kUnreadableArgument` | A string or stack argument is not readable. |
| `kInvalidFormat` | The formatting engine rejected the format. |

`ITitleDebugOutput` writes the line:

- `Write` adds text to the line of the calling thread and logs each line it completes. `Flush` logs the rest. `Write` followed by `Flush` logs one call as one line.
- Call `IsEnabled` first. It returns false when the level of the output category hides info messages, and the hook then skips the read of guest memory. The category is `kernel` unless `SetCategory` selected another.
- Put a condition of your own, such as a check of `ctx.lr` to skip some callers, before the `IsEnabled` check.
- Use `REX_HOOK_RAW` for a variadic function. A `REX_DETOUR` of one logs a warning in a Debug build, because its parameter list cannot cover the argument registers the function reads (see [Debug Checks](#debug-checks)).

## Mid Function Hooks

A mid function hook calls host code at one guest instruction, before or after it, without replacing the function. Codegen reads the hook declarations and writes the call into the generated function. They come from C++ [hook sources](#hook-sources) or from [manifest entries](#manifest-hooks).

In C++, declare the body with one of three macros and attach it to an address with `REX_MIDASM_AT`. The macros are in `rex/ppc/midasm.h`, which `rex/ppc/hook.h` does not include.

| Macro | Body returns | Effect |
|---|---|---|
| `REX_MIDASM_HOOK` | `void` | The function continues. |
| `REX_MIDASM_BRANCH` | `bool` | Jumps to the target set in `REX_MIDASM_AT` when the body returns true. |
| `REX_MIDASM_RETURN_IF` | `bool` | Returns from the function when the body returns true. |
| `REX_MIDASM_AT` | | Attaches the body to the address. |

- The body macros take the body name and the parameter list in parentheses.
- `REX_MIDASM_AT` takes the body name, the address, `before` or `after`, and one register for each parameter. The address is a literal or a name from an [`[addresses]`](../reference/manifest.md#addresses) table. A project with [variants](variants.md#named-addresses) uses names.
- For a `REX_MIDASM_BRANCH` body, `REX_MIDASM_AT` takes the jump target, a literal or a name, before the registers, as in `REX_MIDASM_AT(Skip, 0x82000100, before, 0x82000210, r3)`.

```cpp
#include <rex/ppc/midasm.h>

REX_MIDASM_HOOK(BumpCount, (u32 count, PPCRegister& result)) {
    result.u64 = count + 1;
}
REX_MIDASM_AT(BumpCount, 0x82000100, before, r3, r4);
```

Registers map to parameters by position. Here `count` receives the low 32 bits of `r3`, and `result` is a reference to `r4`.

### Calling Guest Code

A body can call a guest function through a `REX_IMPORT` callable (see [Calling a Guest Function](#calling-a-guest-function)).

- Codegen lowers `r1` by `rex::ppc::kRedZone` (1344 bytes) around every mid function hook call. The frame of the callee then does not overwrite the red zone of the hooked function.
- Inside the body, `ctx.r1` is the `r1` of the hooked function minus `rex::ppc::kRedZone`. A stack slot at offset N in the frame of the hooked function is at `ctx.r1 + rex::ppc::kRedZone + N`.
- After the hook returns, the generated code makes no assumption about the floating point mode.

### Parameters

A body takes at most 32 parameters. Each is one of:

- `u32`, `u64` or `f64` by value
- `PPCVRegister` by value
- an object pointer, null for 0
- a `MappedPtr`
- a non const reference to a register type or to `PPCContext`

Each register token allows these parameter types:

| Register token | Allowed parameter types |
|---|---|
| `r0` to `r31` except `r1` | `u32`, `u64`, `PPCRegister&`, a pointer, a `MappedPtr` |
| `f0` to `f31` | `f64`, `PPCRegister&` |
| `v0` to `v127` | `PPCVRegister`, `PPCVRegister&` |
| `cr0` to `cr7` | `PPCCRRegister&` |
| `ctr`, `reserved` | `PPCRegister&` |
| `xer` | `PPCXERRegister&` |
| `fpscr` | `PPCFPSCRRegister&` |
| `ctx` | `PPCContext&` |

- Codegen rejects `r1`.
- The address must be a nonzero multiple of 4.
- A parameter type that the register does not allow fails to compile.

## Hook Sources

A source hook is a mid function hook declared in C++ with `REX_MIDASM_AT`. Codegen finds source hooks by reading your source files. `[project].hook_sources` lists the folders to read, relative to the manifest, and `rexglue init` sets it to `["src"]`.

- Codegen reads every `.cpp`, `.cc`, `.h` and `.hpp` file below those folders.
- A body and its `REX_MIDASM_AT` can be in different files.
- Each body name must be unique in the program, because source hooks use C linkage.
- An address takes one source hook. A second one at the same address is an error, even when one is `before` and the other `after`. A source hook and a `[[midasm_hook]]` entry at one address is an error too.
- Every source hook error gives the file and line of the macro.

Codegen reads the text and runs no preprocessor. Do not put a `REX_MIDASM_` macro inside a preprocessor conditional such as `#if` or `#ifdef`. A header guard around the whole file is allowed. To make a hook conditional, put the condition inside the body.

Codegen accepts these forms in the macros:

- address and target literals in hexadecimal, binary, octal or decimal, with digit separators and `u` and `l` suffixes
- parameter types with or without `rex::`, `std::` and a leading `const`
- `uint32_t`, `uint64_t` and `double` for `u32`, `u64` and `f64`
- the mapped aliases, such as `MappedU32` and `GuestPtrT`

## Manifest Hooks

A `[[midasm_hook]]` entry in the manifest declares a mid function hook without a macro. It needs no `hook_sources`, and it can come from an [included TOML file](../reference/manifest.md#includes). A source hook has its address next to its body, and the compiler checks its parameter types against the registers.

The entry gives `address`, `name` and `registers`, and optionally a return or jump key. See [`[[midasm_hook]]`](../reference/manifest.md#midasm_hook) for the keys. Codegen declares the function in the generated header (see [Declaration](#declaration)). Define it in one of your source files, with the same name and one reference parameter per register.

```toml
[[midasm_hook]]
address = 0x82000100
name = "BumpCount"
registers = ["r3", "r4"]
```

```cpp
void BumpCount(PPCRegister& r3, PPCRegister& r4) {
    r4.u64 = r3.u32 + 1;
}
```

Codegen rejects an entry that has:

- a return and a jump on the same condition, such as `return_on_true` with `jump_address_on_true`
- the direct form (`return`, `jump_address`) mixed with the conditional form
- `r1` in `registers`

Of two `[[midasm_hook]]` entries at one address, the later one replaces the earlier one.

### Declaration

Codegen declares the function with C++ linkage and a reference parameter for each entry of `registers`. The function returns `bool` when the entry sets a conditional return or jump key, and `void` otherwise.

| Register | Parameter type |
|---|---|
| `r0` to `r31`, `f0` to `f31`, `ctr`, `reserved` | `PPCRegister&` |
| `v0` to `v127` | `PPCVRegister&` |
| `cr0` to `cr7` | `PPCCRRegister&` |
| `xer` | `PPCXERRegister&` |
| `fpscr` | `PPCFPSCRRegister&` |
| `ctx` | `PPCContext&` |
