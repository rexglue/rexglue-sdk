# Shims

A shim is a host function of the SDK that replaces a library routine compiled into the game, such as `memcpy` or `CreateFileA`.

## What a Shim Does

A kernel export replaces a function that the game imports from the console. The game links the C library, the Win32 style file routines and the `Rtl` heap routines statically, so they are compiled into the XEX as PowerPC code like the rest of the game, and codegen recompiles them like any other function.

A shim replaces one of these routines with a host function. Codegen gives the function at the manifest address the name `rexshim_` plus the routine name, such as `rexshim_memcpy`, and emits no body for it. Every call to the routine then runs the host function of the SDK. A shim is a [function hook](../codegen/hooks.md) that the SDK provides.

The shims are in six groups.

| Group | What the shims do |
|---|---|
| `memory` | Copy and fill guest buffers with the host C library. |
| `string` | Run the C, Win32 and UTF-16 string routines of the host C library on guest buffers. |
| `file` | Open, read and write files through the filesystem. The paths of the game resolve through the [mounts](../filesystem/filesystem.md#links-and-mounts). |
| `heap` | Allocate from the [shim heap](#shim-heap). |
| `math` | Run floating point math and number parsing on the host. `atof` parses with the C locale, whatever the host locale is. |
| `threading` | Run each guest fiber on a host fiber with its own guest stack. |

## Enable a Shim

To replace a routine, add its name and the guest address of its copy in the XEX to the [`[shim]`](../reference/manifest.md#shim) table of the manifest:

```toml
[shim]
memcpy = 0x82000400
memset = 0x82000600
CreateFileA = 0x82000800
```

Find the address of the routine in a disassembler such as IDA or Ghidra, or in a symbol map of the executable when you have one. [`rexglue list shim`](../reference/cli.md#list-shim) prints the shims that the SDK provides. Add `--group` and a group name, such as `file`, to print one group.

## Rules

Codegen checks the `[shim]` table and reports each broken rule.

| Rule | Error text |
|---|---|
| The name is a shim of the SDK. | `shim function 'name' is not in the shim registry`, followed by `did you mean` and the closest name when one is close |
| The address is a multiple of 4. | `shim function 'name' address 0x... is not 4-byte aligned` |
| The address is inside a binary image of the project. | `Manifest entries are in no binary image` |
| The four `heap` routines are listed together, because they share one heap. | `[shim] heap group is incomplete`, followed by the missing routines |

## Shim Heap

The shim heap is a heap in guest memory that the `heap` shims allocate from. It exists only when the `[shim]` table lists the `heap` routines, and the runtime creates it in `TitleRuntime::Load`.

- [`runtime.heap_size_mb`](../reference/cvars.md#runtime) sets the size of the first heap segment in MiB.
- When the heap is full, it adds a segment of at least 64 MiB from guest memory.
- An allocation that fails after the heap grows returns a null address to the game.

## Shims That Do Nothing

`FlushFileBuffers`, `SetFileAttributesA` and `SetFileTime` return success to the game and change nothing.

## Shim List

See [Shim List](../appendix/shim-list.md) for every shim, by group.
