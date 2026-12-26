# Guest Memory

Guest memory is the 32 bit address space of the Xbox 360. Recompiled code keeps the guest addresses of the original code, so the runtime maps the whole address space into the host process, where recompiled code and host code read and write it. The PowerPC CPU of the console is big endian, so every value in guest memory is big endian and each access on a little endian host swaps the bytes.

## Host Mapping

The runtime maps the whole guest address space at one host base, the `u8* base` that every recompiled function receives.

- `GuestAddressSpace::GetVirtualMembase` returns it.
- Physical RAM is visible at `base + 0x100000000`.

## Address Translation

A guest address `A` maps to the host address `base + A`. `rex::memory::GuestPtr` and `rex::memory::HostPtrToGuest` translate in both directions.

!!! note "The range from 0xE0000000"
    The range from `0xE0000000` to `0xFFFFFFFF` shows physical memory starting at its second 4 KiB page, so guest address `0xE0000000` is physical address `0x1000`. The SDK maps this range as a view of the physical memory at offset `0x1000`.

    A host can only map a view at a multiple of its MMU page size. Windows, Linux on x86_64 and macOS on x86_64 have 4 KiB pages, so the SDK maps the view at offset `0x1000` and recompiled code adds nothing. On Windows the SDK maps its views through placeholders, which accept an offset aligned to 4 KiB. A plain mapping there needs an offset aligned to 64 KiB.

    A host with larger pages cannot start a view at offset `0x1000`. macOS on arm64 has 16 KiB pages. On those hosts the view starts at offset 0, and recompiled code adds `0x1000` to every address at or above `0xE0000000` through the `REX_PHYS_HOST_OFFSET` macro. Linux on aarch64 depends on the kernel page size, so the CMake option `REX_PHYSICAL_OFFSET_IN_CODE` selects it. The option defaults to `ON` when the page size of the build host is above 4 KiB, and to `OFF` when cross compiling.

    The choice is made when the SDK is built, and `rexbase` passes it to generated code as the compile definition `REX_PHYSICAL_OFFSET_IN_CODE`. When the page size of the host does not match the build, `TitleRuntime::Load` logs the page size and the option to change, and fails.

## Address Map

The runtime divides the address space into heaps. A heap manages one address range in pages of one size. For each page it tracks the state (free, reserved or committed) and the protection. The address of an allocation selects its heap.

| Heap | Start | Size | Page size | Purpose |
|---|---|---|---|---|
| `v00000000` | `0x00000000` | 1 GiB | 4 KiB | Provides virtual memory. |
| `v40000000` | `0x40000000` | 1008 MiB | 64 KiB | Provides virtual memory. |
| None | `0x7F000000` | 16 MiB | None | Contains the MMIO register blocks, the GPU at `0x7FC80000` and the APU at `0x7FEA0000`. |
| `v80000000` | `0x80000000` | 256 MiB | 64 KiB | Contains the image area. |
| `v90000000` | `0x90000000` | 256 MiB | 4 KiB | Mirrors the image area at `0x80000000`. |
| `va0000000` | `0xA0000000` | 512 MiB | 64 KiB | Maps physical RAM. |
| `vc0000000` | `0xC0000000` | 512 MiB | 16 MiB | Maps physical RAM. |
| `ve0000000` | `0xE0000000` | 509 MiB | 4 KiB | Maps physical RAM offset by `0x1000`, up to `0xFFCFFFFF`. |
| `physical` | Host only | 512 MiB | 4 KiB | Provides physical RAM. |

- The heaps at `0xA0000000`, `0xC0000000` and `0xE0000000` are the three physical views. They show the same 512 MiB of RAM, and an allocation in any of them reserves the matching range in `physical`.
- `0x80000000` and `0x90000000` show the same bytes.
- The image of the game loads in `v80000000` or `v90000000`, depending on its base address.
- `NtAllocateEncryptedMemory` allocates from `0x8C000000` to `0x8FFFFFFF`, at most 16 MiB at a time. The SDK does not encrypt this memory.

### System Ranges

The two virtual heaps keep their top range for system allocations, which the system makes on behalf of the game. The game allocates its own memory below that range.

| Heap | Game allocations | System range |
|---|---|---|
| `v00000000` | Below `0x30000000` | `0x30000000` to `0x3FFFFFFF` |
| `v40000000` | Below `0x70000000` | `0x70000000` to `0x7EFFFFFF` |

`GuestAddressSpace::SystemHeapAlloc` allocates zeroed memory in the system range of `v00000000`, in whole 4 KiB pages.

- With the flag `kSystemHeapPhysical` it allocates from `ve0000000`, which has no system range.
- The pages count against the [title budget](#title-budget) only with the flag `kSystemHeapTitle`.

Guest thread stacks are in `0x70000000` to `0x7F000000`, each with a no access guard page at its low end.

## MMIO Blocks

On the Xbox 360, the `0x7F000000` range holds two register blocks of 64 KiB each. An access to one of them reaches a device, and no other address does.

- `MMIOBlock::kGPU` at `0x7FC80000`, the registers of the Xenos GPU
- `MMIOBlock::kAPU` at `0x7FEA0000`, the registers of the XMA audio decoder

Codegen recognizes a load or store to these blocks and turns it into a call to the recipient of the block. A recipient is the host object that implements the registers of one block. The pages of both blocks have no access, so an access that codegen did not recognize faults, and the [access violation handler](#access-violation-handler) reports an MMIO miss.

### Attaching a Recipient

An `MMIORecipient` from `rex/ppc/mmio.h` is a context pointer with a read function and a write function. `AttachMMIO` routes a block to a recipient and `DetachMMIO` removes the route.

- `TitleRuntime::Launch` attaches the GPU block, and routes it to the graphics system. The XMA decoder attaches the APU block when guest audio starts.
- Attach and detach only while no guest thread runs.
- A recipient must have both a read and a write function.
- `DetachMMIO(kGPU, context)` acts only when the block routes to that context.

### Blocks Without a Recipient and Narrow Writes {#misses}

Two cases are handled without a fault. Neither is an MMIO miss, which is a fault on a register block access that codegen did not recognize (see [Access Violation Handler](#access-violation-handler)).

- A read from a block with no recipient returns 0, and a write to it is discarded. The first access logs a warning.
- A write narrower than 32 bits to a block ends the process.

## Reserved Pages

The first 64 KiB at `0x00000000` allows no access while `runtime.protect_zero` is true, the default. A null pointer dereference in the game then faults. Set it to false only for a game that reads or writes near address 0 on purpose. The range is then readable and writable.

The runtime commits the first 256 KiB of `v80000000` and writes the value `0x2A6E3F38` at `0x8000001C`, because games read a constant at that address.

## Title Budget

`runtime.title_memory_mb` caps the memory that a game can commit, in MiB.

- When 0, there is no cap.
- See [runtime](../reference/cvars.md#runtime) in the Settings Reference for the default and the range.
- Allocations with the flag `kMemoryAllocationTitle` count against it.
- Kernel pool memory counts when it comes from the title descriptor of the pool. That covers pool allocations from a thread of the game and the kernel objects those threads create. Pool memory of system threads does not count. See [Kernel Pool](kernel.md#kernel-pool).
- `GuestMemory::Allocate` counts `GuestHeap::kTitle` and `GuestHeap::kPhysical`, so memory that host code such as a hook allocates for the game counts like memory that the game commits. It does not count `GuestHeap::kSystem`.

## Access Violation Handler

The runtime installs an access violation handler for faults inside the guest mapping:

- A fault in a register block is an MMIO miss, an access to a register block that codegen did not turn into a call. The crash text gives the block, the access and the guest address.
- A fault on a page whose guest protection allows the access means that the host page protection is out of date. The handler applies the guest protection to the host page again and the access resumes.
- A write fault on a watched page of a physical view runs the write listeners, and the access resumes. See [Write Watches](#write-watches).

Any other fault is unhandled, and the crash text gives the guest address. For a write to a page of a physical view that is neither watched nor writable, it also gives the physical address and the protection of the page in the view and in the `physical` heap.

## Checked Access

Host code reads and writes guest memory through `GuestMemory` from `rex/kernel/guest_memory.h`. `TitleRuntime::GetGuestMemory` returns it as a reference. `REX_GUEST_MEMORY()` from `rex/kernel/title_runtime.h` returns it as a pointer, which is null when no game is loaded. Unlike an access through a raw pointer, each call checks the range first. When a page of the range lacks the needed access or the range is outside a heap, the call returns a `kMemory` error and changes nothing.

The example reads a structure of the game and the string that it points to. The fields are `be_` types, which convert to host byte order when read (see [Pointers and Byte Order](#pointers-and-byte-order)).

```cpp
struct GuestItem {
  be_u32 id;
  be_u32 name_address;
};

rex::Result<std::string> ReadItemName(rex::u32 item_address) {
  auto* memory = REX_GUEST_MEMORY();
  if (!memory) {
    return rex::Err<std::string>(rex::ErrorCategory::kRuntime, "no game is loaded");
  }
  REX_TRY(GuestItem item, memory->Load<GuestItem>(item_address));
  return memory->ReadString(item.name_address);
}
```

| Call | Use |
|---|---|
| `Load<T>`, `Store<T>` | Read or write one value or structure. |
| `ReadString`, `ReadString16` | Read a zero terminated string of at most `max_length` characters, 4096 by default. |
| `CopyFrom`, `CopyTo` | Copy a range of bytes out of or into guest memory. |
| `GetReadOnlySpan`, `GetWritableSpan` | Get a host span over a range. |
| `Allocate`, `Free`, `Protect` | Manage guest memory for the game. |
| `HostToGuest` | Get the guest address of a host pointer into guest memory. |

See `GuestMemory` in the API reference for the signatures.

- One call cannot cross from one heap into the next. See [Address Map](#address-map).
- The access of a span is checked when the call returns the span, not when you use it. Spans and views are valid until `TitleRuntime::Unload`.
- At `max_length` without a terminator, `ReadString` and `ReadString16` return the characters read so far.
- A write through `CopyTo`, `Store` or a writable span to a watched page in a physical view calls the write listeners like a write from the game. See [Write Watches](#write-watches).

`GuestMemory::Allocate` takes a size, a power of two alignment, the protection `GuestProtect::kReadOnly` or `GuestProtect::kReadWrite`, and the heap:

| Heap | Purpose |
|---|---|
| `GuestHeap::kTitle` (default) | Allocates virtual memory in 64 KiB pages and counts it against the [title budget](#title-budget). Needs an alignment of at least 4096. |
| `GuestHeap::kSystem` | Allocates zeroed memory from the system range, which the title budget does not count. |
| `GuestHeap::kPhysical` | Allocates physical memory in 64 KiB pages at `0xA0000000` and counts it against the title budget. |

- `Free` needs the first address of an allocation.
- `Protect` needs a non empty range inside one allocation with every page committed. It sets every page from the one that holds the first byte to the one that holds the last byte, in the page size of the heap.
- In a physical view, a release or a decommit first calls the write listeners for the whole range, whether or not any page in it is watched.
- In a physical view, a `Protect` to a writable access (read with write or write-combine) first calls the write listeners of the watched pages in the range. Pages watched while they were read only or no access are armed instead, so the first write after the `Protect` calls the listeners.

### From Any Thread {#from-any-thread}

Two macros from `rex/kernel/memory_view.h` read guest memory in one line from any thread, a host thread such as the UI thread included. Each returns null or the fallback when no game is loaded or the game cannot access the address.

| Macro | Returns |
|---|---|
| `REX_GUEST_PTR(type, address)` | A host pointer to the `type` at `address`, or null. The game must have read access to every page of the value, and write access too when `type` is not const. A type with a comma goes in parentheses, such as `REX_GUEST_PTR((std::pair<u32, u32>), address)`. |
| `REX_GUEST_LOAD(type, address, fallback)` | The number at `address` in host byte order, or `fallback`. |

A pointer from `REX_GUEST_PTR` is valid until the game unloads. The fields of the structure it points to are in guest byte order, as in the `GuestItem` example above.

```cpp
if (const auto* item = REX_GUEST_PTR(const GuestItem, item_address)) {
  rex::u32 id = item->id;
}
rex::u32 count = REX_GUEST_LOAD(rex::u32, count_address, 0);
```

## Heap Calls

Use `GuestMemory` in project code. The heap classes in `rex/kernel/heap.h` and `GuestAddressSpace` are the layer below it, and their calls check less. The facts below are for code that manages memory for the game, such as a replacement for a memory export of the kernel.

- The allocation flags are `kMemoryAllocationReserve`, `kMemoryAllocationCommit` and `kMemoryAllocationTitle`.
- `BaseHeap::AllocFixed` fails a reserve when any page of the range is reserved.
- A commit may cover pages that are reserved or committed.
- `GuestAddressSpace::LookupHeap` returns null for the `0x7F000000` range and for the last 3 MiB of the address space.
- `GuestAddressSpace::TranslateVirtual` does not check the address.
- `GuestAddressSpace::TryTranslateVirtual` returns null for address 0, a misaligned address, an unmapped address or a page without the required access.
- `MemoryView` provides both translations, typed loads and stores, and string reads.

`GuestAllocator::Create` reserves and commits a range through a `GuestMemory` and serves blocks from it. For example, `Create` with `physical` true and a 64 KiB page size makes an allocator over a range of physical memory. The title workspace of XAM is such an allocator. See [Title Workspace](kernel.md#title-workspace).

## Physical Memory

Physical memory is the 512 MiB of RAM of the console. The runtime maps it at host address `base + 0x100000000`. The `physical` heap tracks it in 4 KiB pages, and the three physical views map it into the guest address space:

- In `va0000000`, guest address `A` is physical address `A - 0xA0000000`.
- In `vc0000000`, guest address `A` is physical address `A - 0xC0000000`.
- In `ve0000000`, guest address `A` is physical address `A - 0xE0000000 + 0x1000`. See [Address Translation](#address-translation) for where the `0x1000` is added.
- `GuestAddressSpace::GetPhysicalAddress` returns the physical address of a view address.
- An allocation in a view rounds its size and alignment up to the page size of the view. `Alloc` takes the highest free range of `physical` that the view covers.
- Each view has its own page table, so the same physical page can have a different protection in each view.

Systems and drivers read and write physical memory through `IPhysicalMemory` from `rex/guest.h`, which takes physical addresses from `0` to `0x1FFFFFFF`. Its calls ignore guest allocation and page protection, because they go through the host mapping at `base + 0x100000000`, which is committed read write for all 512 MiB. See [Writing a Driver](../devices/writing-a-driver.md#physical-memory) for the calls.

## Write Watches

A write watch makes the next write to a physical page call the write listeners. Graphics drivers use it to detect when the game changes memory that they copied to the GPU. `IPhysicalWriteWatch` from `rex/guest.h` sets watches. See [Writing a Driver](../devices/writing-a-driver.md#write-watches) for its calls, the listener rules and the writes that call the listeners.

## Pointers and Byte Order

Guest memory is big endian. Two families of types make it safe to use from host code.

The `be_` types from `rex/types.h` hold a value in guest byte order. Reading one returns the host value, and assigning to one stores the swapped bytes. Declare every field of a guest structure with them.

- The types are `be_u16`, `be_u32`, `be_u64`, `be_i16`, `be_i32`, `be_i64`, `be_f32` and `be_f64`.
- `be_u8` is `u8` and `be_i8` is `i8`.

The mapped types from `rex/memory/mapped_ptr.h` hold a host pointer together with the guest address that it maps. A hook that declares a pointer argument as a mapped type can read through it and pass the guest address on to the game.

| Type | Meaning |
|---|---|
| `MappedPtr` | Holds a host pointer and its guest address. Provides `MappedPtr::GetGuestAddress`, `MappedPtr::GetHostPtr`, and `+` and `-` in elements. |
| `MappedU32` | Is a `MappedPtr` of `be_u32`. `MappedU8`, `MappedU16`, `MappedU64`, `MappedF32` and `MappedF64` follow the same pattern. |
| `MappedVoid` | Uses byte offsets. `GetValue` returns the `u32` guest address. |
| `MappedString` | `GetValue` returns a `std::string_view`. |
| `MappedWString` | `GetValue` returns a `std::u16string_view`. |
| `GuestPtrT` | Is an alias of `MappedPtr`. |
