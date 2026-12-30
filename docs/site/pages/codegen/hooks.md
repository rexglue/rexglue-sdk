# Hooks

A hook is a C++ function in your project that changes what the game does. It replaces a function of the game, or it runs at one place inside a function. Use hooks to fix a problem, to skip work that the game does not need on a PC, or to study what a function does.

There are three types of hook:

| Type | What it does |
|---|---|
| [Function hook](#function-hooks) | Replaces a function of the game. |
| [Detour](#detours) | Replaces a function and calls the original from the new code. |
| [Mid function hook](#mid-function-hooks) | Runs before or after one instruction inside a function. |

`rexglue init` creates a source file for your hooks, such as `src/foobar_hooks.cpp` for the project `foobar`. You can add more files to `FOOBAR_HOST_SOURCES` in the `CMakeLists.txt`.

## Replacing a Function {#function-hooks}

To replace a function, write a C++ function with the same parameters and connect the two with `REX_HOOK`:

```cpp
#include <rex/ppc/hook.h>

static u32 AddOne(u32 value) {
  return value + 1;
}

REX_HOOK(sub_82010000, AddOne);
```

Each call to `sub_82010000` in the game now runs `AddOne`. The SDK reads the arguments from the PowerPC registers and writes the result back.

The first argument is the name of the function in the [generated code](generated-code.md#names). You can give the function a readable name in the manifest and use this name in the hook:

```toml
[entrypoint.functions]
0x82010000 = { name = "ExampleFunction" }
```

### Parameters and Results {#argument-translation}

Use these types in the signature of your function:

| Type | Use it for |
|---|---|
| `u8` to `u64`, `i8` to `i64`, `bool` and enums | Integers |
| `f32` and `f64` | Floating point numbers |
| `T*` | A pointer to guest memory. It is null if the game passes 0. |
| `rex::memory::MappedPtr<T>` | A pointer that keeps its guest address, which `GetGuestAddress` returns. `MappedU32`, `MappedString` and similar names are short forms. |
| `PPCVRegister` | A vector of 128 bits |
| `rex::ppc::ByValue<T>` | A structure that the game passes or returns by value |

The values in guest memory are in big endian order. Declare them with the big endian types, such as `be_u32`, which convert the value when you read or write it:

```cpp
static void ResetCounter(be_u32* counter) {
  *counter = 0;
}

REX_HOOK(sub_82010040, ResetCounter);
```

Use the big endian types only for values in memory. A parameter that arrives in a register is an ordinary type such as `u32`.

The parameters must be in the same order as in the original function. If you leave out a parameter in the middle, your function can read the parameters after it from the wrong registers.

### Stubs

A stub replaces a function that the game does not need:

| Macro | What the stub does |
|---|---|
| `REX_STUB(name)` | Does nothing. The result register `r3` keeps its value. |
| `REX_STUB_LOG(name, message)` | Does nothing and adds your message to the log line. |
| `REX_STUB_RETURN(name, value)` | Returns the value. |

Use `REX_STUB_RETURN` if the game reads the result of the function. Each stub logs a warning the first time the game calls it. Later calls appear only at the log level [`dev`](../app/logging.md#levels).

### Register Access

Use `REX_HOOK_RAW` to work with the registers yourself. The body has the parameters `ctx` and `base` of a [generated function](generated-code.md#a-generated-function):

```cpp
REX_EXTERN(__imp__ExampleFunction);

REX_HOOK_RAW(ExampleFunction) {
  ctx.r4.u64 = 0;
  __imp__ExampleFunction(ctx, base);
}
```

`REX_EXTERN` declares the original function, so that the hook can call it.

## Wrapping a Function {#detours}

A detour runs your code before and after the original function. Define it with `REX_DETOUR` and call `original` in the body:

```cpp
#include <rex/ppc/hook.h>

REX_DETOUR(ExampleFunction, u32, (u32 count)) {
  return original(count + 1) + 1;
}
```

The arguments of the macro are the name of the function, the type of the result and the list of parameters.

Follow these rules:

- Call `original` on every path through the body. If you do not need the original, use `REX_HOOK`.
- Declare every argument that the function uses. A Debug build logs a warning if you leave out a register that the function reads.
- Do not use a detour for a function that switches to another fiber with `SwitchToFiber`.
- Do not change the registers `r2` and `r13`.
- Do not return a structure of more than eight bytes by value.

A Debug build stops with an assertion if the body does not call `original` or changes `r2` or `r13`.

### Reading Registers in a Detour

If the first parameter is `PPCContext& ctx`, the body can access all registers. Pass `ctx` on to `original`. This example changes the argument only for one caller:

```cpp
REX_DETOUR(ExampleFunction, u32, (PPCContext& ctx, u32 count)) {
  if (ctx.lr == 0x82001234) {
    count = 0;
  }
  return original(ctx, count);
}
```

The register `lr` contains the return address, which identifies the caller. It is not available if the project uses the [`skip_lr`](index.md#optimizations) flag.

The registers that an optimization flag [keeps in local variables](index.md#registers-in-locals) are not available in `ctx`. In a Debug build, the log shows a warning if the body writes to one of them.

## Calling a Function of the Game {#calling-a-guest-function}

Declare the function with `REX_IMPORT`. You can then call it like a C++ function:

```cpp
#include <rex/ppc/hook.h>

REX_IMPORT(ExampleFunction, example_function, u32(u32, u32));

static u32 AddTwice(u32 value) {
  return example_function(value, value);
}

REX_HOOK(sub_82010000, AddTwice);
```

The arguments of the macro are the name of the function in the generated code, a name for your C++ code and the signature. The types are the same as [in a hook](#argument-translation).

Make the call on a thread of the game, such as from a hook. If the function has a hook, the call runs the hook. To call the original instead, declare the name with the prefix `__imp__`, such as `__imp__ExampleFunction`.

### Passing Data in Memory

A function of the game can access only guest memory, not the memory of your C++ variables. To pass a string or a structure, place it on the guest stack with `rex::ppc::StackFrame`:

```cpp
#include <rex/ppc/hook.h>
#include <rex/ppc/stack.h>

REX_IMPORT(SetLabel, set_label, void(MappedString));

void ShowVersion() {
  rex::ppc::StackFrame frame;
  set_label(frame.PushString("Version 2"));
}
```

| Function | What it places on the stack |
|---|---|
| `Push<T>()` | A `T` that is filled with zeros |
| `Push(value)` | A copy of the value. Numbers and enums are converted to big endian. |
| `PushString`, `PushWideString` | A string with its terminator |
| `PushBytes` | A copy of the bytes |

Each function returns a `MappedPtr` that is valid until the end of the C++ scope. A structure must use big endian types for its fields and cannot contain host pointers. Do not call a function that switches fibers while a `StackFrame` exists.

To access other data of the game, use `REX_GUEST_MEMORY()`. See [Reading and Writing Memory](../runtime/memory.md#checked-access). The macro `REX_RUNTIME()` returns the [runtime](../runtime/kernel.md#reaching-the-runtime), which gives access to the threads, files and other services of the game. Both macros are in `rex/kernel/title_runtime.h` and return null when no game is loaded.

## Hooking an Instruction {#mid-function-hooks}

A mid function hook calls your code before or after one instruction. The rest of the function does not change. Use it to correct a value in the middle of a long function or to skip a part of it.

Define the body with `REX_MIDASM_HOOK` and attach it to an address with `REX_MIDASM_AT`:

```cpp
#include <rex/ppc/midasm.h>

REX_MIDASM_HOOK(BumpCount, (u32 count, PPCRegister& result)) {
  result.u64 = count + 1;
}
REX_MIDASM_AT(BumpCount, 0x82000100, before, r3, r4);
```

`REX_MIDASM_AT` takes the name of the body, the address of the instruction, `before` or `after`, and one register for each parameter. In this example, `count` contains the value of `r3`, and `result` refers to `r4`.

Codegen writes the call into the generated function, so you must build the project again after you add or move a hook.

### Changing the Control Flow

Two other macros define a body that returns a `bool`:

| Macro | Effect when the body returns `true` |
|---|---|
| `REX_MIDASM_BRANCH` | The function continues at another address. |
| `REX_MIDASM_RETURN_IF` | The function returns to its caller. |

For `REX_MIDASM_BRANCH`, add the target address before the registers. The target must be in the same function:

```cpp
REX_MIDASM_BRANCH(SkipEmpty, (u32 size)) {
  return size == 0;
}
REX_MIDASM_AT(SkipEmpty, 0x82000300, before, 0x8200030C, r5);
```

### Parameters

The type of a parameter must fit its register:

| Register | Parameter types |
|---|---|
| `r0` and `r2` to `r31` | `u32`, `u64`, `PPCRegister&`, a pointer or a `MappedPtr` |
| `f0` to `f31` | `f64` or `PPCRegister&` |
| `v0` to `v127` | `PPCVRegister` or `PPCVRegister&` |
| `cr0` to `cr7` | `PPCCRRegister&` |
| `ctr`, `reserved` | `PPCRegister&` |
| `xer` | `PPCXERRegister&` |
| `fpscr` | `PPCFPSCRRegister&` |
| `ctx` | `PPCContext&` |

Use a reference to change the register. A hook can have up to 32 parameters.

If the project uses optimization flags, list each register that you need instead of reading it from `ctx`, because `ctx` does not contain the registers that are [in local variables](index.md#registers-in-locals).

A body can [call functions of the game](#calling-a-guest-function). To make this safe, codegen lowers the stack pointer `r1` during the hook. For this reason, `r1` is not allowed in the register list.

To read a value on the stack of the function, pass `ctx` to the hook and include `rex/ppc/call.h`. The stack pointer of the function is `ctx.r1.u32 + rex::ppc::kRedZone`. Add the offset of the value to this address.

### Hook Sources

Codegen searches your source files for these macros. The `hook_sources` key in the manifest lists the folders to search, and `rexglue init` sets it to `src`:

```toml
[project]
hook_sources = ["src"]
```

The search includes all subfolders and the file types `.cpp`, `.cc`, `.h` and `.hpp`. Codegen reads the text of the files without a preprocessor, so these rules apply:

- Do not put a `REX_MIDASM_` macro inside `#if` or `#ifdef`. An include guard around the whole file is allowed. To turn a hook on and off, test the condition in its body.
- Give each body a name that is unique in the program.
- Attach only one hook to an address.
- Write addresses as numbers or as names from the [`[addresses]`](../reference/manifest.md#addresses) table. A project with [variants](variants.md#named-addresses) must use names.

An error message contains the file and the line of the macro.

### Manifest Hooks

You can declare a mid function hook in the manifest instead of with the macros. Use this form when an included TOML file contains the addresses, or when the hook returns or jumps in a way that the macros do not support:

```toml
[[entrypoint.midasm_hook]]
address = 0x82000100
name = "BumpCount"
registers = ["r3", "r4"]
```

Then define the function in a source file. It takes a reference for each register:

```cpp
#include <rex/ppc/context.h>

void BumpCount(PPCRegister& r3, PPCRegister& r4) {
  r4.u64 = r3.u32 + 1;
}
```

The parameter types are the reference types from the table in [Parameters](#parameters). The function returns `void`, or `bool` if the entry sets a condition such as `return_on_true`. See [`[[midasm_hook]]`](../reference/manifest.md#midasm_hook) for the keys.

The macros are the better choice in most cases, because the compiler checks the types of their parameters.

## Replacing a Kernel Function {#export-macros}

Games call functions of the console system, such as `NtCreateFile` or `XGetLanguage`. The SDK implements them, and you can replace one in your program. This example makes a game run in English:

```cpp
#include <rex/kernel/types/content.h>
#include <rex/ppc/hook.h>

static u32 GetEnglish() {
  return static_cast<u32>(rex::kernel::XLanguage::kEnglish);
}

REX_EXPORT(__imp__XGetLanguage, GetEnglish)
```

The name of the function has the prefix `__imp__`. Use these macros, which work like the macros for functions of the game:

| Macro | Works like |
|---|---|
| `REX_EXPORT(name, function)` | `REX_HOOK` |
| `REX_EXPORT_STUB(name)` | `REX_STUB` |
| `REX_EXPORT_STUB_RETURN(name, value)` | `REX_STUB_RETURN` |

## Logging a printf Style Function

Many games contain a debug print function that does nothing in the released version. You can hook it and write its text to the log. This hook logs the text of a function whose second argument is a format string:

```cpp
#include <rex/kernel/title_debug_output.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/hook.h>

REX_EXTERN(__imp__ExamplePrint);

REX_HOOK_RAW(ExamplePrint) {
  auto& out = rex::kernel::GetCurrentRuntime().GetDebugOutput();
  if (out.IsEnabled()) {
    if (auto text = rex::kernel::PrintfCall::FromVarArgs(ctx, 1).Format()) {
      out.Write(*text, out.GetEncoding());
      out.Flush();
    }
  }
  __imp__ExamplePrint(ctx, base);
}
```

- `PrintfCall::FromVarArgs` takes the position of the format string in the arguments, where 0 is the first argument.
- `PrintfCall::FromVaList` is for a function that receives a `va_list`. It takes the position of the format string and the position of the list.
- `Format` returns up to 4096 bytes of text, or an error if the format string or an argument is not readable. It does not change the registers or the memory of the game.
- `IsEnabled` returns false if the log level hides the text. Test it first to avoid the cost of the formatting.
- `Write` logs each complete line. `Flush` logs the rest of the text.

Use `REX_HOOK_RAW` for these functions, because the parameter list of a detour cannot cover a variable number of arguments. See [Debug Text of the Title](../runtime/kernel.md#debug-text-of-the-title) for the log category and the text encoding.

## How Hooks Are Linked {#weak-symbols}

Codegen defines each function under two names. `__imp__ExampleFunction` is the original code. `ExampleFunction` is a weak symbol that runs the original code. If your program defines `ExampleFunction`, the linker uses your definition instead. This is why a hook applies to all calls, and why the original is always available.

!!! warning "Do not put hooks in a static library"
    The linker ignores a hook in a static library without an error, because the weak symbol from the generated code exists. Build your hooks as an `OBJECT` library, as the `CMakeLists.txt` from `rexglue init` does with `foobar_common`.

## Stopping Threads

When the game ends, the SDK stops the threads of the game. A thread that runs a hook usually stops when the hook returns, so do not wait or loop for a long time in a hook.

If your hook calls functions of the game, the thread can stop during such a call. The SDK then throws an exception of the type `rex::ThreadStop` through your hook. Do not catch it with `catch (...)`, and release resources in destructors.

## Troubleshooting

| Problem | Solution |
|---|---|
| The hook is never called, and the build shows no error. | Check that the source file is part of an object library and that the name is the name in the generated code. |
| `REX_DETOUR ... returned without running its original` | The body has a path that does not call `original`. Add the call, or use `REX_HOOK`. |
| `REX_MIDASM_AT register type does not fit its parameter` | Change the type of the parameter. See [Parameters](#parameters). |
| `... is inside a preprocessor conditional` | Move the `REX_MIDASM_` macro out of the `#if` block. |
| `0x... already has a mid asm hook at ...` | Combine the two hooks into one. |
