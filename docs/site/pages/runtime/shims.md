# Shims

A shim is a function of the SDK that replaces a library routine inside the game. Games contain their own copies of routines such as `memcpy` and `CreateFileA`, because the library code was linked into the XEX. Codegen translates these copies like any other function of the game.

With a shim, the game calls a native version of the routine instead. This makes memory and string routines faster, and it connects the file routines of the game to the [filesystem](../filesystem/filesystem.md) of the SDK. You turn on each shim in the project manifest and do not write any code.

## Adding a Shim

1. Find the address of the routine in the XEX with a disassembler, such as IDA or Ghidra.
2. Check that the SDK provides a shim for it. This command lists all shims, and `--group` limits the list to one group:

    ```
    rexglue list shim --group memory
    ```

3. Add the name and the address to the [`[shim]`](../reference/manifest.md#shim) table of the manifest:

    ```toml
    [shim]
    memcpy = 0x82000400
    memset = 0x82000600
    CreateFileA = 0x82000800
    ```

4. Build the project. All calls to these addresses now run the shims.

You can add most shims one at a time. In four groups, the routines depend on each other:

- Add all four routines of the `heap` group. Codegen reports an error if one is missing.
- Add both routines of the `private_heap` group, together with the `heap` group. Set a routine to 0 when the game does not contain it.
- Add every fiber routine of the `threading` group that the game contains. The `SwitchToFiber` shim cannot switch to a fiber that the original `CreateFiber` made. Codegen does not check this group.
- Add the functions of the `xd3d` group in [sets](#xd3d).

To replace a routine that has no shim, write a [hook](../codegen/hooks.md).

## Groups

| Group | Purpose |
|---|---|
| [`file`](#file) | Opens, reads and writes files through the filesystem of the SDK. |
| [`heap`](#heap) | Allocates memory from a heap of the SDK. |
| [`math`](#math) | Calculates and parses numbers on the host. |
| [`memory`](#memory) | Copies and fills memory on the host. |
| [`private_heap`](#private_heap) | Gives the heaps that the game creates their own memory. |
| [`string`](#string) | Compares, copies and searches strings on the host. |
| [`threading`](#threading) | Switches between the fibers of the game. |
| [`xd3d`](#xd3d) | Connects the Direct3D calls of the game to a renderer. |

## Shim Heap

The routines of the `heap` group allocate memory from the shim heap. The SDK creates this heap when it loads the game, if the manifest contains the group.

You can change the initial size of the heap with the setting [`runtime.shim_heap_segment_mb`](../app/settings.md#runtime). The heap grows when it is full, by at least 64 MiB each time. If no memory is available, the allocation returns 0 to the game.

A game can create more heaps with `RtlCreateHeap` and free all their memory with `RtlDestroyHeap`. Without the `private_heap` group, all heaps of the game share the shim heap, and destroying a heap does not free the allocations in it. With the group, each heap has its own memory, and the SDK frees this memory when the game destroys the heap. Two kinds of heaps always use the shim heap:

- The first heap that the game creates
- A heap for which the game passes a base address

## Troubleshooting

| Message | Solution |
|---|---|
| `shim function '...' is not in the shim registry` | Correct the name. The message suggests a similar name if there is one. |
| `shim function '...' address 0x... is not 4-byte aligned` | Correct the address. It must be the first instruction of the routine. |
| `Manifest entries are in no binary image: ...` | Correct the address. It is outside every XEX of the project. |
| `[shim] set '...' is incomplete ...` | Add the listed functions, with 0 for each function that the game does not contain. |
| `[shim] '...' and '...' have the same address ...` | Set one of the two functions to 0. |
| `[shim] ... reads ..., which the shim does not take` | Check that the address belongs to this function. |
| `[shim] heap group is incomplete ...` | Add the missing routines of the `heap` group. The message lists them. |
| `SwitchToFiber: no valid fiber for 0x..., skipping` in the log | Add the missing fiber routines of the `threading` group, such as `CreateFiber` and `ConvertThreadToFiber`. |

## Shim List

The following sections list the shims of each group.

### `file`

| Name | Purpose |
|---|---|
| `CloseHandle` | Closes a file or search handle. |
| `CompareFileTime` | Compares two file times. |
| `CopyFileA` | Copies a file. |
| `CreateDirectoryA` | Creates a directory. |
| `CreateFileA` | Opens or creates a file. |
| `DeleteFileA` | Deletes a file. |
| `FindClose` | Ends a directory search. |
| `FindFirstFileA` | Begins a directory search. |
| `FindNextFileA` | Returns the next result of a directory search. |
| `FlushFileBuffers` | Writes the buffered data of a file to disk. |
| `GetFileAttributesA` | Returns the attributes of a file. |
| `GetFileAttributesExA` | Returns the attributes, times and size of a file. |
| `GetFileSize` | Returns the low 32 bits of a file size. |
| `GetFileSizeEx` | Returns a file size with 64 bits. |
| `GetFileType` | Returns the type of a file handle. |
| `MoveFileA` | Renames a file or directory. |
| `ReadFile` | Reads from an open file. |
| `RemoveDirectoryA` | Removes an empty directory. |
| `SetEndOfFile` | Truncates a file at the current position. |
| `SetFileAttributesA` | Returns success and does nothing. |
| `SetFilePointer` | Moves the file position by a distance of 32 bits. |
| `SetFilePointerEx` | Moves the file position by a distance of 64 bits. |
| `SetFileTime` | Sets the creation, access and write times of a file. The file on your computer keeps its times. |
| `WriteFile` | Writes to an open file. |

### `heap`

Add all of these routines or none of them.

| Name | Purpose |
|---|---|
| `RtlAllocateHeap` | Allocates memory. |
| `RtlFreeHeap` | Frees an allocation. |
| `RtlReAllocateHeap` | Changes the size of an allocation. |
| `RtlSizeHeap` | Returns the size of an allocation. |

### `math`

| Name | Purpose |
|---|---|
| `atan2` | Returns the arc tangent of y over x. |
| `atof` | Parses a floating point number. The result does not depend on the language settings of the host. |

### `memory`

| Name | Purpose |
|---|---|
| `memchr` | Finds a byte in memory. |
| `memcpy` | Copies memory. |
| `memcpy_s` | Copies memory with a size check. |
| `memmove` | Copies memory between ranges that can overlap. |
| `memmove_s` | Copies memory between ranges that can overlap, with a size check. |
| `memset` | Fills memory with a byte value. |
| `memset_vmx` | Fills memory with a byte value. Replaces a version of `memset` that uses vector instructions. |
| `XMemCpy` | Copies memory. Replaces the copy routine of the Xbox 360 libraries. |
| `XMemSet` | Fills memory with a byte value. Replaces the fill routine of the Xbox 360 libraries. |
| `XMemSet128` | Fills memory with a byte value. Replaces a second fill routine of the Xbox 360 libraries. |

### `private_heap`

Add both routines and the `heap` group. See [Shim Heap](#shim-heap).

| Name | Purpose |
|---|---|
| `RtlCreateHeap` | Creates a heap with its own memory. |
| `RtlDestroyHeap` | Destroys a heap and frees its memory. |

### `string`

| Name | Purpose |
|---|---|
| `_stricmp` | Compares two strings and ignores case. |
| `lstrcatA` | Appends a string. |
| `lstrcmpiA` | Compares two strings and ignores case. |
| `lstrcpyA` | Copies a string. |
| `lstrcpynA` | Copies a string up to a length. |
| `lstrlenA` | Returns the length of a string. |
| `strchr` | Finds a character in a string. |
| `strcpy_s` | Copies a string with a size check. |
| `strncmp` | Compares two strings up to a length. |
| `strncpy` | Copies a string up to a length. |
| `strrchr` | Finds the last occurrence of a character. |
| `strstr` | Finds a string inside another string. |
| `strtok` | Splits a string into tokens. |
| `wcschr` | Finds a character in a UTF-16 string. |
| `wcscmp` | Compares two UTF-16 strings. |
| `wcscoll` | Compares two UTF-16 strings. The language does not affect the result. |
| `wcscpy` | Copies a UTF-16 string. |
| `wcslen` | Returns the length of a UTF-16 string. |
| `wcsncmp` | Compares two UTF-16 strings up to a length. |
| `wcsncpy` | Copies a UTF-16 string up to a length. |
| `wcsncpy_s` | Copies a UTF-16 string with a size check. |
| `wcsrchr` | Finds the last occurrence of a character in a UTF-16 string. |
| `wcsstr` | Finds a UTF-16 string inside another one. |

### `threading`

Add all of these routines that the game contains.

| Name | Purpose |
|---|---|
| `ConvertFiberToThread` | Changes the current fiber back to a thread. |
| `ConvertThreadToFiber` | Changes the current thread to a fiber. |
| `CreateFiber` | Creates a fiber. |
| `DeleteFiber` | Deletes a fiber. |
| `SwitchToFiber` | Switches to another fiber. |

### `xd3d`

These shims pass the Direct3D calls of the game to the device object of the SDK. With a Xenos graphics module, this object calls the original functions of the game. The [XD3D renderer](../devices/xd3d.md) draws the calls itself. To change a function, override it in the device object.

The group is large, so this page does not list it. Run `rexglue list shim --group xd3d` for the names.

The following rules apply only to this group:

- Functions that work together form a set, such as `D3DDevice_SetViewport` and `D3DDevice_GetViewport`. Add every function of a set. Set a function to 0 when the game does not contain it.
- Two names cannot have the same address. Set one of them to 0.
- The functions must be in the executable of the game, not in a DLL module.
- The functions do not need an entry in [`[functions]`](../reference/manifest.md#functions). Codegen starts a function at each address.
