# File Export Status Codes

This page lists the status codes that the kernel file exports, such as `NtCreateFile` and `NtQueryDirectoryFile`, return to the game, and the paths that they reject. Use it when a file call of a game fails and the log shows the status. See [Filesystem](../filesystem/filesystem.md) for how the filesystem resolves a path.

## Path Rules

- `NtCreateFile`, `NtQueryFullAttributesFile` and `NtOpenSymbolicLinkObject` accept a path that starts with `\??\` and remove that prefix. `ObCreateSymbolicLink` and `ObDeleteSymbolicLink` do the same for the link name.
- A path returns `X_STATUS_OBJECT_NAME_INVALID` when it holds a control character, a byte outside ASCII, one of `" + , < > |`, or a `*` or `?` outside a search pattern.
- In an `NtQueryDirectoryFile` search pattern, a `*` must end the pattern or come right before a `.`. A bad search pattern returns `X_STATUS_INVALID_PARAMETER`.
- A new name for a rename with `NtSetInformationFile` must not contain `;` or `=`.
- `ObCreateSymbolicLink` returns success for a link name that is in use. The existing link stays as it is.

## STFS Devices

An STFS device is a mount that the console serves through its STFS driver. In the SDK it is a mount whose flags hold `MountFlags::kSTFS`:

- A content package.
- A game or a title update mounted from an STFS package.
- The device that `StfsCreateDevice` creates over a cache partition.

An SVOD package and a disc image are not STFS devices. Asynchronous reads and writes on an STFS device always return `X_STATUS_PENDING`.

`StfsCreateDevice` gives a cache partition a device path.

- It mounts the device path as a memory mount. Each cache partition has one such mount, and its files are separate from the files of the raw partition.
- A later call for the same partition under another path links that path to the existing mount.
- A device path that is a mount returns `X_STATUS_OBJECT_NAME_COLLISION`.
- A descriptor of all zero bytes empties the mount.

`StfsControlDevice` takes a control code.

| Code | Effect |
|---|---|
| 0 | Takes the lock of the device |
| 1 | Releases the lock of the device |
| 3 | Writes a volume descriptor |
| 2, 4, 5 | Nothing |

## Open Status Codes

`NtCreateFile` returns these status codes on failure:

| Cause | `FileSystemError` | Status |
|---|---|---|
| The object attributes are null, or the disposition is above `kOverwriteIf` | None | `X_STATUS_INVALID_PARAMETER` |
| The path breaks the path rules | None | `X_STATUS_OBJECT_NAME_INVALID` |
| The root directory handle is unknown | None | `X_STATUS_INVALID_HANDLE` |
| The last component of the path does not exist | `kNotFound` | `X_STATUS_OBJECT_NAME_NOT_FOUND` |
| A folder before the last component does not exist or is a file, or no mount matches the path | `kPathNotFound`, `kNoMount` | `X_STATUS_OBJECT_PATH_NOT_FOUND` |
| The entry exists | `kExists` | `X_STATUS_OBJECT_NAME_COLLISION` |
| The path is a directory and the open requires a file | `kIsDirectory` | `X_STATUS_FILE_IS_A_DIRECTORY` |
| The path is not a directory | `kNotDirectory` | `X_STATUS_NOT_A_DIRECTORY` |
| Access is denied | `kAccessDenied` | `X_STATUS_ACCESS_DENIED` |
| Another open handle holds the file with sharing that refuses the open | `kSharingViolation` | `X_STATUS_SHARING_VIOLATION` |
| The path is malformed or escapes its root | `kInvalidPath` | `X_STATUS_OBJECT_NAME_INVALID` |
| The source of the mount does not support the open | `kUnsupported` | `X_STATUS_NOT_IMPLEMENTED` |
| Any other failure | Any other code | `X_STATUS_UNSUCCESSFUL` |

## Read, Write and Move Status Codes

These filesystem errors reach the game from exports other than `NtCreateFile`:

| Export | `FileSystemError` | Cause | Status |
|---|---|---|---|
| `NtReadFile`, `NtReadFileScatter` | `kEndOfFile` | The read starts at or past the end of the file | `X_STATUS_END_OF_FILE` |
| `NtWriteFile` | `kDiskFull` | The write needs more space than the volume has left | `X_STATUS_DISK_FULL` |
| `NtWriteFile` | `kAccessDenied` | The mount takes no writes | `X_STATUS_ACCESS_DENIED` |
| `NtSetInformationFile`, rename | `kNotSameDevice` | The new name is on another mount | `X_STATUS_NOT_SAME_DEVICE` |
| `NtSetInformationFile`, rename | `kUnsupported` | The source of the mount cannot rename | `X_STATUS_NOT_SUPPORTED` |
| `NtSetInformationFile`, allocation size or end of file position | `kUnsupported` | The source of the mount cannot change the size, such as a memory partition of fixed size | `X_STATUS_NOT_IMPLEMENTED` |
