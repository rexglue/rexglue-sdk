# Filesystem

A game opens its files by guest paths such as `game:\data\a.bin`. On the Xbox 360 these paths point to the disc, the hard disk or a content package. The SDK filesystem resolves each guest path to a host file, or to a file inside a container file such as a disc image.

`TitleRuntime::Load` creates the filesystem of the game, a `rex::filesystem::IFileSystem` from the `rexfilesystem` system library, and `TitleRuntime::GetFileSystem` returns it. The kernel file exports, such as `NtCreateFile`, and the XAM content calls use the same object. A failed call returns a `FileSystemError` code from `rex/filesystem/file_system_error.h`. See [Folders and Storage](folders-and-storage.md) for the settings that choose the host folders.

## Links and Mounts

The Xbox 360 kernel identifies each storage device by a device path, such as `\Device\Harddisk0\Partition1` for the game partition. Games rarely use device paths. They use short names such as `game:` and `update:`, which the kernel maps to device paths.

The filesystem resolves a guest path in two steps and keeps one table for each:

- A link maps a short name to a device path. The link `game:` stands for `\Device\Harddisk0\Partition1`.
- A mount maps a device path to a source, the folder, container file or object that holds the files under that path. The source of the game partition is the host folder in `title.game_root`, or the package or disc image file that the setting gives.

So the link turns `game:\data\a.bin` into `\Device\Harddisk0\Partition1\data\a.bin`, and the mount turns that into the host file `data/a.bin` under `title.game_root`.

`IFileSystem::Link` adds a link, and `IFileSystem::Mount` adds a mount from a `MountEntry`. The entry holds the device path, the type of the source (`ProviderType`), the host folder or container file, and the flags. A mount is read only unless its flags hold `MountFlags::kWritable`. `Mount` fails with:

- `kMountExists` when the path is mounted, compared ignoring case.
- `kNotFound` when the source does not exist.
- `kCorrupt` when the source is not the container type the entry gives.

## Mount Types

The `type` of a `MountEntry`, a `ProviderType`, sets where the files of the mount come from:

| Type | Serves |
|---|---|
| `kHostDirectory` | A host folder. It writes to the folder when the mount is writable. |
| `kSTFS` | An STFS or SVOD package. It never writes. |
| `kDiscImage` | A GDFX disc image. It never writes. |
| `kNull` | Empty files at the paths that the entry lists in `null_paths`. |
| `kMemory` | Files held in host memory. They are gone when the mount is removed. |
| `kProvider` | A file tree that a project supplies from code. See [File System Providers](#file-system-providers). |

### Host Directories

A host directory mount lists the folder when it is mounted, and checks the host folder again when a lookup finds no entry, so it finds files that were added after the mount. Names match ignoring case. A writable mount creates a missing folder, and a read only mount on a missing folder fails with `kNotFound`.

A host directory mount refuses a name that contains a control character or any of `: < > " | ? * \ /`, because Windows cannot store those characters in a file name.

### Containers

A container mount reads three formats:

- STFS, the package format of downloaded content and saves.
- SVOD, the format of a disc installed to the hard disk.
- GDFX, the filesystem of an Xbox 360 disc image.

The `source` of a container mount can be the container file or a folder that holds one.

[`rexglue vfs dump`](../reference/cli.md#vfs-dump) extracts the files of a container to a host folder.

## Standard Mounts

When `title.game_root` is set, `TitleRuntime::Load` calls `IFileSystem::ConfigureStandardMounts` with a `StandardMounts` that holds the game root, the update root and the game flags. The call clears every mount and link and adds these mounts in order:

| Mount | Links | Contents |
|---|---|---|
| `\Device\Harddisk0\Partition1` | `game:` and `d:` | The folder in `title.game_root`, or the package or disc image file that the setting gives. A folder is writable only when `title.game_writable` is true. A package or a disc image never changes and takes writes in a [write folder](#writes-to-a-package-or-disc-image). |
| `\Device\Harddisk0\PartitionUpdate` | `update:` | The folder, package or disc image in `title.update_root`, read only. It is added only when that path exists. |
| `\Device\Harddisk0` | None | A writable memory mount with one file, `\Partition0`, of 0x80000 zero bytes. The file stands for the bytes of the hard disk before its first partition. |
| `\Device\Harddisk0\Cache0` | None | A writable memory mount of 2 GiB, for the first cache partition. A game can open the device path itself and read or write the partition as raw bytes. |
| `\Device\Harddisk0\Cache1` | None | The same, for the second cache partition. |

With an empty `title.game_root`, `Load` logs a warning and adds no mounts. A `title.game_root` that is neither a folder nor a readable package or GDFX disc image fails `Load`.

When the source is a file, the filesystem detects its type from the first bytes. A file with a CON, LIVE or PIRS header mounts as `kSTFS`, which serves SVOD packages too. A GDFX volume mounts as `kDiscImage`. Any other file fails with `kCorrupt` and a message that lists the STFS, SVOD and GDFX formats. A failed update mount logs a warning, and `Load` continues without it.

- `Load` reads `title.game_writable` once. Set it before `Load` runs, in `OnConfigure`, the config file or the command line.
- The files of the three memory mounts are gone when the game exits.
- No link points at `cache:` until the game mounts its cache partition with `XMountUtilityDrive`.
- A read only mount refuses to create files. An open for writing on a read only mount gets read access instead, and the filesystem logs a warning.

### Locking a Mount

`IFileSystem::LockMount` makes the file operations of every other thread on a mount wait, and `IFileSystem::UnlockMount` lets them continue. The lock control of an [STFS device](../appendix/file-exports.md#stfs-devices) takes the same lock.

- `LockMount` returns once the operations that other threads had in progress on the mount have ended.
- The thread that holds the lock can use the mount, and can lock it again. Each `LockMount` needs one `UnlockMount`.
- Removing a locked mount releases the lock. The waiting operations then fail with `kNoMount`. Files that are open keep working.

## VFS Overlays

A VFS overlay is a read only source laid over a mount. It is a host folder, an STFS or SVOD package or a GDFX disc image, detected as for the game root. `MountEntry::vfs_overlays` lists the overlays of one mount, first overlay on top, and `StandardMounts::vfs_overlays` lists those of the game mount.

- A lookup searches the VFS overlays from the top and the game source last. The first source that holds the path provides the file.
- A folder listing holds each name once. When a file and a folder have the same name in two sources, the listing keeps the upper one and the filesystem logs a warning.
- A missing overlay folder fails the mount with `kNotFound`, and a file that is no container fails with `kCorrupt`.
- The mount reads an overlay folder once, when the mount is made. A file added to the folder later is not found. Only the game source is checked again for new files.
- Writes go to the game source. A writable game folder creates new files in the game folder, and the overlay folders never change.
- Deleting a file that an overlay holds hides it until the mount is made again.

`TitleRuntime::SetVFSOverlays` passes a list of overlays to `Load`, and the setting `title.game_vfs_overlay` gives one more folder, package or disc image, which goes above the list. Both apply only to the game mount.

### Changing Overlays While the Game Runs

`IFileSystem::AddVFSOverlay` lays a source over a mount, and `IFileSystem::RemoveVFSOverlay` takes one off. The mount path can be a link such as `game:`.

- An added overlay goes on top and is read when it is added.
- After a removal, each path comes from the next source below. A file that only the removed overlay held is gone from the mount.
- A file that is open keeps reading the source it was opened from.
- To pick up a file that was added to an overlay folder, remove the overlay and add it again.

## File System Providers

A project can supply a file tree from code by implementing `IFileSystemProvider` (`rex/filesystem/file_system_provider.h`). The tree can be the game, a VFS overlay or a mount at any path.

A provider implements three functions. Each path is relative to the root of the tree, with backslash separators and no leading separator, and the root is the empty path.

| Function | Returns |
|---|---|
| `Stat(path)` | The `FileStat` of a file or folder (name, attributes, size and times), or `kNotFound`. |
| `List(path)` | One `FileStat` for each child of a folder, or `kNotFound`. |
| `Open(path)` | An `IFileReader` for a file, or `kNotFound`. |

An `IFileReader` has two functions. `GetSize` returns the length of the file, which the filesystem reads once per open. `Read(buffer, offset)` fills the buffer from the offset and returns the count of bytes read.

- The filesystem can call a provider from any thread.
- Build every error with `rex::filesystem::BuildError`. Any other error reaches the game as `kIO`, and the filesystem logs a warning. A read that returns more bytes than the buffer holds is `kIO` too.
- `TitleApp::CreateGameSource` returns the tree for the game. `LaunchTitle` calls it before `TitleRuntime::Load`, passes the tree to `TitleRuntime::SetGameSource`, and then neither requires nor checks `title.game_root`. A restart calls it again.
- `StandardMounts::provider` and `MountEntry::provider` with `ProviderType::kProvider` mount a tree directly. `MountSource::provider` lays one over a mount as a VFS overlay, and `RemoveVFSOverlay` matches it by pointer.
- The mount lists the whole tree when it is made. `List` and `Open` receive names as `List` returned them. `Stat` can receive a name in any letter case and must match it ignoring case. A file that appears after the mount is found when the game opens it.
- The tree is read only. Writes go to a write folder as for a package or disc image.
- `IFileSystemFactory::ReadImageDigest(source, entry)` returns the section digest of the executable at `entry` in a provider, with its title update applied when the patch file beside it exists. It reads the headers only. An installer compares it with the digests of the releases it supports. `TitleRuntime::Load` checks the same value (see [Load](../runtime/lifecycle.md#load)).

## Writes to a Package or Disc Image

A package, a disc image, a provider tree and a VFS overlay never change. A game source of that kind can take writes through a write folder. `StandardMounts::vfs_write_overlay` and `MountEntry::vfs_write_overlay` set the folder, and the setting `title.game_vfs_write_overlay` sets it for the game.

- With no write folder set, the mount uses `StandardMounts::scratch_root`. `TitleRuntime::Load` sets it to the folder `game_writes` under `app.cache_root`. The mount empties the scratch folder when it is made and again when it is destroyed, so every write is lost at exit.
- With no write folder and no scratch folder, such a source is read only and an open for writing gets read access.
- An open for writing copies nothing. The first write or length change copies the whole file into the write folder, and a handle that was open before the write reads the copy from then on. The copy is made under the name `<name>.rexpart` and takes its final name when it is complete. A copy that fails leaves no file, and the write fails with `kIO`.
- A new file, a set of attributes or times and a truncate copy no bytes. A truncate makes an empty file in the write folder.
- A deleted or renamed path of the source is hidden for as long as the write folder lives. A write folder that is not the scratch folder keeps the hidden paths in `.rexwhiteouts` at its root, one lowercase path on each line, so a deleted file stays gone at the next start.
- A rename of a folder copies every file of the source below it into the write folder first and logs one line with the byte count.
- The free space of the volume is the free space of the host volume of the write folder.
- A folder game source ignores `vfs_write_overlay` and takes its writes in place when its flags hold `kWritable`.

At the start of a mount the files named `*.rexpart` in a write folder are removed, and `List` never returns them or `.rexwhiteouts`.

## Path Resolution

The filesystem resolves a guest path in these steps:

```mermaid
flowchart TD
    A["Guest path"] --> B["Canonicalize"]
    B --> C{"Link matches?"}
    C -- yes --> D{"64 links used?"}
    D -- yes --> X1["kInvalidPath"]
    D -- no --> E["Replace with target"]
    E --> C
    C -- no --> F{"Mount matches?"}
    F -- no --> X2["kNoMount"]
    F -- yes --> G["Source lookup"]
    G --> H{"Found?"}
    H -- no --> X3["kNotFound or kPathNotFound"]
    H -- yes --> I["File"]
```

1. Canonicalizing removes `.` and `..` components. Either slash separates components. A `..` never removes a component that ends in a colon, so `game:\..` stays on `game:`.
2. The link with the longest name that is a prefix of the path is replaced with its target, and the search starts again on the new path. After 64 replacements the path fails with `kInvalidPath`, which ends a loop of links.
3. The mount with the longest path that is a prefix of the path receives the rest of the path.
4. The mount looks up the rest of the path in its source. A missing last component fails with `kNotFound`. A missing folder before it, or a file where a folder belongs, fails with `kPathNotFound`.

Links and mounts match whole components and ignore ASCII case. So `game:` matches `game:\x` and `GAME:\x`, but not `game:x`.

## Opening a File

A game opens a file with the kernel export `NtCreateFile`. The export calls `IFileSystem::Open` and wraps the result in a `FileObject` from `rex/kernel/object/file_object.h`, the kernel object behind the guest file handle. `NtOpenFile` calls `NtCreateFile` to open an existing file.

The object attributes of the call can give an open directory handle as the root. The path is then relative to that directory, and the export calls `IFileSystem::OpenRelative`. Two open handles on the same path share one entry of the filesystem, which holds the size and the times, so a change through one handle shows through the other.

`IFile::View` returns the contents of an open file as a span of memory, without a copy. It works on host files and on container files that are stored in one contiguous extent. For any other file it fails with `kUnsupported`.

### Disposition

The disposition of an open selects what the open does when the path exists and when it is absent.

| Disposition | Path exists | Path absent |
|---|---|---|
| `kSupersede` | Replace | Create |
| `kOpen` | Open | Fail with `kNotFound`, or `kPathNotFound` when a folder is missing |
| `kCreate` | Fail with `kExists` | Create |
| `kOpenIf` | Open | Create |
| `kOverwrite` | Truncate | Fail with `kNotFound`, or `kPathNotFound` when a folder is missing |
| `kOverwriteIf` | Truncate | Create |

The open returns an `OpenAction` that reports what it did. `NtCreateFile` writes the action into the IO status block.

| `OpenAction` | Reported when |
|---|---|
| `kSuperseded` | An entry was replaced |
| `kOpened` | An entry was opened |
| `kCreated` | An entry was created |
| `kOverwritten` | An entry was truncated |
| `kExists` | `NtCreateFile` failed because the entry exists |
| `kDoesNotExist` | `NtCreateFile` failed for any other reason |

Two `OpenOptions` fields select the type of entry:

- `create_directory` creates a directory instead of a file.
- `require_file` fails the open with `kIsDirectory` when the path is a directory.

See [Open Status Codes](../appendix/file-exports.md#open-status-codes) for the status that each failure returns to the game.

### Allocation Size

A file entry reports its `size` and its `allocation_size`, the space it takes on the device. The allocation size is `size` rounded up to the unit of the device:

- 512 bytes (`kBytesPerSector`) for host folders and GDFX images.
- 4 KiB blocks for STFS and SVOD packages.

### Directory Listing

`IFileSystem::List` walks the children of a directory and filters them with a wildcard pattern. Patterns follow the Windows NT rules and ignore case. They accept the DOS wildcards `<`, `>` and `"`, and `*.*` matches every name.

## IO Completion

On the console a read or write can finish after the call returns. The game then gets the result through the IO status block, a guest structure that receives the status and the byte count, through an event that it waits on, or through an APC, a function queued to run on its thread.

The SDK runs every read and write on the calling thread and finishes the work before the export returns. Even so, `NtReadFile`, `NtReadFileScatter` and `NtWriteFile` return `X_STATUS_PENDING` in two cases, both on a handle opened for asynchronous IO. The status block, the event and the APC are then complete when the export returns.

| Device | Returns pending |
|---|---|
| An [STFS device](../appendix/file-exports.md#stfs-devices) | Every request, buffered or not, with any final status (success, `X_STATUS_END_OF_FILE` or an error) |
| Any other device | A request that succeeds on a handle opened with no intermediate buffering |

After a pending return, the status block holds the final status and the byte count. Every other request returns its final status from the call, and so does every request on a synchronous handle.

A bad handle, or a handle opened without the data access that the request needs, fails before the request reaches the file. The call then writes no status block and sets no event.

`NtReadFile` runs these steps:

```mermaid
flowchart TD
    A["NtReadFile"] --> B["Read the file"]
    B --> C["Notify completion ports"]
    C --> D["Set the file event"]
    D --> E{"Error, not pending?"}
    E -- yes --> R["Return the status"]
    E -- no --> F["Write the status block"]
    F --> G["Queue the APC"]
    G --> H["Set the caller event"]
    H --> R
```

After every read, failed or not, the file object notifies the IO completion ports that the file is bound to and sets its own event. When the status is not an error, or the request returns pending, the export then writes the status block, queues the APC and sets the event that the caller passed, each when the caller passed one. End of file is an error status. A read at the end of a file that does not return pending returns `X_STATUS_END_OF_FILE` and leaves the status block unchanged. `NtWriteFile` runs the same steps.

XAM operations that report into an `XOVERLAPPED` block complete through the [dispatcher](../runtime/kernel.md#dispatcher) instead.
