# Guest Memory

Guest memory is the memory of the game. The Xbox 360 has a 32 bit address space, and recompiled code keeps the addresses of the original game. The SDK maps this whole address space into your program, so your code can read and write the data of the game.

The CPU of the console is big endian, while the CPU of the host is usually little endian. The SDK provides types and functions that convert the values for you.

## Reading and Writing Memory {#checked-access}

Include `rex/kernel/title_runtime.h` and call `REX_GUEST_MEMORY()` to get the memory of the loaded game. The macro returns null when no game is loaded.

The following function reads a structure of the game and the string that it points to:

```cpp
#include <rex/kernel/title_runtime.h>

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

The fields are `be_` types, which convert between the byte order of the game and the host. See [Byte Order](#byte-order).

Common calls of `rex::kernel::GuestMemory`:

| Function | Purpose |
|---|---|
| `Load<T>`, `Store<T>` | Read or write one value or structure. |
| `ReadString`, `ReadString16` | Read a string that ends with a zero, in 8 bit characters or in UTF-16. |
| `CopyFrom`, `CopyTo` | Copy a range of bytes from or to guest memory. |
| `GetReadOnlySpan`, `GetWritableSpan` | Access a range of guest memory in place. |
| `HostToGuestAddress` | Convert a host pointer into guest memory to a guest address. |

Each call checks the range first. If the game cannot access a page of the range, the call returns an error of the category `kMemory` and changes nothing.

- A range must not cross the end of a region in the [address map](#address-map).
- A span is checked once, when you get it. It is valid until the game unloads.
- `ReadString` and `ReadString16` read at most 4096 characters by default. A longer string is cut off and is not an error.

### Accessing a Single Value {#from-any-thread}

The macros of `rex/kernel/memory_view.h` read or write guest memory in one line. You can use them on any thread:

```cpp
#include <rex/kernel/memory_view.h>

rex::u32 count = REX_GUEST_LOAD(rex::u32, count_address, 0);
bool written = REX_GUEST_STORE(rex::u32, count_address, count + 1);

if (const auto* item = REX_GUEST_PTR(const GuestItem, item_address)) {
  rex::u32 id = item->id;
}
```

| Macro | Returns |
|---|---|
| `REX_GUEST_LOAD(type, address, fallback)` | The number at the address, in the byte order of the host. Returns `fallback` if no game is loaded or the game cannot read the address. |
| `REX_GUEST_STORE(type, address, value)` | True after it wrote the number in the byte order of the game. Returns false if no game is loaded or the game cannot write to the address. |
| `REX_GUEST_PTR(type, address)` | A host pointer to the type at the address. Returns null if no game is loaded, the address is not aligned for the type or the game cannot access it. |

`REX_GUEST_PTR` needs write access as well when the type is not `const`. Put a type that contains a comma in parentheses, such as `REX_GUEST_PTR((std::pair<be_u32, be_u32>), address)`. The pointer is valid until the game unloads.

### Global Variables of the Game

If you know the address of a global variable of the game, give it a name with `REX_GUEST_GLOBAL`. Place the macro outside of functions:

```cpp
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>

REX_GUEST_GLOBAL(be_u32, kFrameCount, 0x82001234);

void ShowFrameCount() {
  if (const auto* count = kFrameCount.TryGetHost()) {
    REXLOG_INFO("frame {}", rex::u32{*count});
  }
}
```

`TryGetHost` returns null when no game is loaded or the game cannot read the address. It can return a pointer while a game loads or unloads. To check that a game is loaded, use `REX_GUEST_MEMORY()`. In code that runs only during a game, such as a hook, you can use `*kFrameCount` without this check. For a number, `kFrameCount.TryLoad(0)` returns the value, or 0 when it cannot be read. `kFrameCount.TryStore(1)` writes the value and returns false when it cannot be written. The address can be a [named address](../codegen/variants.md#named-addresses) of the project manifest.

## Byte Order

Declare every field of a guest structure with a `be_` type from `rex/types.h`. Such a type stores the value in the byte order of the game. When you read or assign it, it converts the value:

| Type | Contents |
|---|---|
| `be_u16`, `be_u32`, `be_u64` | Unsigned integers |
| `be_i16`, `be_i32`, `be_i64` | Signed integers |
| `be_f32`, `be_f64` | Floating point numbers |

A single byte has no byte order, so `be_u8` and `be_i8` are the same as `u8` and `i8`.

### Pointer Arguments in Hooks

A [hook](../codegen/hooks.md) can declare a pointer argument as a mapped type. A mapped type contains a host pointer, which you use to access the data, and the guest address, which you can pass back to the game:

| Type | Points to |
|---|---|
| `MappedU8`, `MappedU16`, `MappedU32`, `MappedU64` | Unsigned integers |
| `MappedF32`, `MappedF64` | Floating point numbers |
| `MappedString` | An 8 bit string. `GetValue` returns it as `std::string_view`. |
| `MappedWString` | A UTF-16 string. `GetValue` returns it as `std::u16string_view`. |
| `MappedVoid` | Data of any type. Offsets are in bytes. |
| `GuestPtrT<T>` | A structure `T` |

Call `GetGuestAddress` for the guest address and `GetHostPtr` for the host pointer. The types are in `rex/memory/mapped_ptr.h`.

## Allocating Memory

Call `GuestMemory::Allocate` to allocate memory that the game can access, for example for a structure that you pass to a function of the game:

```cpp
REX_TRY(rex::u32 address,
        memory->Allocate(sizeof(GuestItem), 4096, rex::kernel::GuestProtect::kReadWrite));
```

To use a different heap, pass it as the fourth argument:

| Heap | Memory | Counts toward the title budget |
|---|---|---|
| `GuestHeap::kTitle` (default) | Virtual memory in pages of 64 KiB | Yes |
| `GuestHeap::kSystem` | Virtual memory in pages of 4 KiB, filled with zeros | No |
| `GuestHeap::kPhysical` | [Physical memory](#physical-memory) in pages of 64 KiB | Yes |

- The alignment must be a power of two. For `kTitle`, it must be at least 4096.
- To free the memory, pass the address from `Allocate` to `Free`.
- To make memory read only or writable, call `Protect`. The range must be inside one allocation. The change applies to whole pages.

Every allocation uses at least one page. If you need many small blocks, create a `rex::kernel::GuestAllocator` from `rex/kernel/guest_allocator.h`. It allocates one range of guest memory and divides it into blocks. `GuestAllocator::Allocate` returns a host pointer, which `GuestMemory::HostToGuestAddress` converts to a guest address.

### Title Budget

The title budget is the limit on the memory that the game can use. You set it with `runtime.title_memory_mb`. The budget includes:

- The executable and the DLLs of the game
- The allocations of the game and the stacks of its threads
- The kernel objects that the game creates
- The [title workspace](kernel.md#title-workspace)
- The memory that you allocate from the heaps `kTitle` and `kPhysical`

When the budget is used up, further allocations fail as they do on a console that has no free memory. If you add features that need guest memory, such as larger textures, raise the limit. See [Settings](../app/settings.md#runtime).

## Address Map

The guest address space has the following regions:

| Address range | Page size | Contents |
|---|---|---|
| `0x00000000` to `0x3FFFFFFF` | 4 KiB | Virtual memory |
| `0x40000000` to `0x7EFFFFFF` | 64 KiB | Virtual memory. The stacks of the game threads start at `0x70000000`. |
| `0x7F000000` to `0x7FFFFFFF` | None | [Hardware registers](#mmio-blocks) |
| `0x80000000` to `0x8FFFFFFF` | 64 KiB | Executables and DLLs of the game |
| `0x90000000` to `0x9FFFFFFF` | 4 KiB | The same memory as `0x80000000` |
| `0xA0000000` to `0xBFFFFFFF` | 64 KiB | Physical memory |
| `0xC0000000` to `0xDFFFFFFF` | 16 MiB | The same physical memory |
| `0xE0000000` to `0xFFCFFFFF` | 4 KiB | The same physical memory, starting at physical address `0x1000` |

The SDK keeps the ranges `0x30000000` to `0x3FFFFFFF` and `0x70000000` to `0x7EFFFFFF` for its own allocations, such as kernel objects and thread stacks. The game allocates its virtual memory below them.

Any access to the first 64 KiB stops the program, because it usually comes from a null pointer. Some games access this range on purpose. For such a game, set `runtime.protect_null_page` to `false`.

### Address Translation

The SDK maps the guest address space at one base address of the host. Every recompiled function and every hook that receives the register context gets this address as `base`. The host address of a guest address `A` is `base + A`.

On a host with memory pages larger than 4 KiB, addresses from `0xE0000000` need an extra offset of `0x1000`. macOS on arm64 is such a host, and Linux on aarch64 can be one. `rex::memory::GuestToHostPointer`, `rex::memory::HostToGuestAddress` and the calls on this page add the offset for you, so prefer them to your own calculation.

On Linux on aarch64, the CMake option [`REX_PHYSICAL_OFFSET_IN_CODE`](../reference/cmake.md) selects this behavior when the SDK is built. If the build does not match the page size of the host, `TitleRuntime::Load` fails and the log contains the value to use.

## MMIO Blocks

On the Xbox 360, a program controls the GPU and the audio decoder through registers. The registers are at fixed memory addresses, which is called memory mapped I/O (MMIO). There are two blocks of 64 KiB each:

| Block | Address | Registers |
|---|---|---|
| `MMIOBlock::kGPU` | `0x7FC80000` | Xenos GPU |
| `MMIOBlock::kAPU` | `0x7FEA0000` | XMA audio decoder |

Codegen turns each access to these blocks into a function call. If it does not recognize an access, the program stops with a message such as `GPU register read 0x7FC80714`. To fix this, declare the access in the manifest and run codegen again. See [Hardware Registers](../codegen/index.md#memory-accesses).

### Attaching an MMIO Handler

The object that receives the register accesses of a block is its MMIO handler. At launch, the SDK connects the GPU block to the graphics system and the APU block to the audio decoder.

To handle a block yourself, fill an `MMIOHandler` from `rex/ppc/mmio.h` with a context pointer, a read function and a write function. The functions receive one 32 bit register at a time, and a 64 bit access of the game becomes two calls, the lower address first. Pass the object to `AttachMMIO`, and call `DetachMMIO` with the same context pointer when you finish.

Attach and detach only while no thread of the game runs, such as in the `OnTitleLaunch` and `OnTitleUnload` functions of a [module](../modules/module-lifecycle.md#game-events).

### Blocks Without an MMIO Handler and Narrow Writes {#misses}

If a block has no MMIO handler, a read returns 0 and a write has no effect. The log contains a warning for the first such access.

A write of fewer than 32 bits to a register ends the program.

## Physical Memory

The console has 512 MiB of memory. A game sees it at three virtual addresses, but the GPU uses physical addresses from `0x00000000` to `0x1FFFFFFF`. To convert a virtual address to a physical address, subtract the start of its region:

| Virtual address `A` | Physical address |
|---|---|
| From `0xA0000000` | `A - 0xA0000000` |
| From `0xC0000000` | `A - 0xC0000000` |
| From `0xE0000000` | `A - 0xE0000000 + 0x1000` |

A graphics module reads and writes this memory through `rex::IPhysicalMemory` from `rex/guest.h`, which it receives in [`IGraphicsDriver::AttachTitle`](index.md#interfaces-for-the-systems):

| Function | Purpose |
|---|---|
| `CopyFromPhysical` | Copies physical memory to a buffer. |
| `CopyToPhysical` | Copies a buffer to physical memory and calls the [write listeners](#write-watches). |
| `GetReadOnlyPhysicalSpan`, `GetWritablePhysicalSpan` | Give access to a range in place, until the game detaches. |
| `StoreRelease32`, `LoadAcquire32` | Write or read a fence. |

These functions do not check whether the game allocated the memory or can access it. A range outside the 512 MiB returns an error of the category `kMemory`.

### Fences

The game and the GPU use fences to wait for each other. A fence is a 32 bit value in memory that one side writes and the other side waits for. Write a fence with `StoreRelease32` and read it with `LoadAcquire32`. The address must be a multiple of four.

Write the results of the GPU to memory first and the fence last. A thread that reads the new value with `LoadAcquire32` then sees everything that you wrote before the fence.

## Write Watches

A graphics module usually keeps copies of game data on the host GPU, such as textures and vertex buffers. When the game changes the data, the copy is out of date. A write watch tells you when this happens.

Derive a class from `rex::IPhysicalWriteListener` and add it to the `rex::IPhysicalWriteWatch` that `AttachTitle` receives:

```cpp
#include <atomic>

#include <rex/guest.h>

class WatchedBuffer final : public rex::IPhysicalWriteListener {
 public:
  WatchedBuffer(rex::IPhysicalWriteWatch& watch, rex::PhysicalRange buffer)
      : watch_(watch), buffer_(buffer), guard_(watch.AddWriteListener(*this)) {}

  void Update(rex::IPhysicalMemory& memory) {
    if (!outdated_.exchange(false)) {
      return;
    }
    watch_.WatchPhysicalWrites(buffer_);
    // Read the buffer from memory and upload it to the GPU.
  }

  rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool exact) override {
    if (range.address < buffer_.address + buffer_.length &&
        buffer_.address < range.address + range.length) {
      outdated_ = true;
    }
    return range;
  }

 private:
  rex::IPhysicalWriteWatch& watch_;
  rex::PhysicalRange buffer_;
  std::atomic<bool> outdated_ = true;
  rex::ScopeGuard guard_;
};
```

`WatchPhysicalWrites` starts a watch. The next write to the range calls `OnPhysicalWrite` and ends the watch, so call `WatchPhysicalWrites` again each time you update your copy. Start the watch before you read the memory. A write during the read then marks the copy as out of date.

`AddWriteListener` returns a `ScopeGuard`. Destroy the guard before the listener and at the latest in `IGraphicsDriver::DetachTitle`.

### The Write Listener

Every listener receives every reported write, so compare the range with your own data. The range is in physical addresses and covers whole memory pages. It can contain more than the bytes that changed.

The value of `exact` determines what the return value means:

| `exact` | Return value |
|---|---|
| `false` | The largest range around `range` that you no longer need to watch. A larger range avoids further calls when the game fills a whole buffer. Return `{0, 0xFFFFFFFF}` if you do not need to watch any memory. |
| `true` | Ignored. The SDK ends the watch only for `range`. |

It is always safe to return `range`.

### Reported Writes

| Operation | Calls the listeners |
|---|---|
| The game or `GuestMemory` writes to a watched page | Yes, before the write |
| `CopyToPhysical` writes to a watched page | Yes, once after the copy |
| Physical memory is allocated or freed | Yes, even if the range is not watched |
| `GuestMemory::Protect` or the game makes a watched page writable | Yes, unless the page was read only when you started the watch |
| You write through `GetWritablePhysicalSpan` or `StoreRelease32` | No |

You can watch a page that the game cannot write. The watch then starts when the page becomes writable.

A watch covers all three virtual addresses of the memory. A write through one of them ends the watch only for that address range, so a later write through another one can call the listener again.

### Locking

`OnPhysicalWrite` runs on the thread that writes, which is often a thread of the game, while the SDK holds a lock. Keep the function short. It must not:

- Call `AddWriteListener`, `WatchPhysicalWrites`, `LockWriteWatches` or `CopyToPhysical`.
- Destroy the guard of a listener.
- Lock a `rex::platform::RankedMutex`.

To change data that your listener reads, call `LockWriteWatches`. No listener runs until you destroy the guard that it returns. The same three rules apply while you hold this guard.

## Troubleshooting

If the game accesses memory that it cannot use, the program stops and the [crash report](../reference/errors.md#fatal-stops-and-crashes) contains the guest address:

| Message | Cause |
|---|---|
| `GPU register ...` or `APU register ...` | Codegen did not recognize an access to a hardware register. See [MMIO Blocks](#mmio-blocks). |
| `A ... byte store to the register at ... is narrower than the register` | The game wrote fewer than 32 bits to a hardware register. |
| `unhandled title read of ...` or `unhandled title write of ...` | The game or a hook used an address outside [physical memory](#physical-memory) that is not allocated or not accessible. An address below `0x00010000` usually means a null pointer. |
| `unhandled guest physical write of ...` | The game or a hook wrote to [physical memory](#physical-memory) that is not allocated or is read only. The message contains the protection of the page. |
| `guest address ...` without one of the other messages | The game or a hook read [physical memory](#physical-memory) that is not allocated or not accessible. |
