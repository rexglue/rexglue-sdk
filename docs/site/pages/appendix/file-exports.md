# Export Status Codes

A game calls the operating system of the console through exports, which are functions such as `NtCreateFile` and `XamInputGetState`. The SDK implements these exports, and they return the status codes of the console.

Use this page when a file or input call of a game fails and you want to know the cause, or when you write a hook that calls or replaces an export. It covers the file exports of the kernel and the input exports of XAM.

## File Exports

The file exports use the [filesystem](../filesystem/filesystem.md) of the SDK. When the filesystem returns an error, the export translates its `FileSystemError` code to a status code for the game.

### Open Status Codes

`NtCreateFile` and `NtOpenFile` return these status codes when they fail:

| Status | Cause | `FileSystemError` |
|---|---|---|
| `X_STATUS_INVALID_PARAMETER` | The object attributes are null, or the create disposition is not valid. | None |
| `X_STATUS_INVALID_HANDLE` | The root directory handle is not valid. | None |
| `X_STATUS_OBJECT_NAME_INVALID` | The path contains a character that is [not allowed](#path-rules), or its links form a loop. | `kInvalidPath` for a loop |
| `X_STATUS_OBJECT_NAME_NOT_FOUND` | The file does not exist, but its folder does. | `kNotFound` |
| `X_STATUS_OBJECT_PATH_NOT_FOUND` | A folder in the path does not exist, or the path has no mount. | `kPathNotFound`, `kNoMount` |
| `X_STATUS_OBJECT_NAME_COLLISION` | The game wants to create a new file, but the file exists. | `kExists` |
| `X_STATUS_FILE_IS_A_DIRECTORY` | The game wants to open or replace a file, but the path is a folder. | `kIsDirectory` |
| `X_STATUS_NOT_A_DIRECTORY` | The game wants to open a folder, but the path is a file. | `kNotDirectory` |
| `X_STATUS_ACCESS_DENIED` | The file cannot be created or replaced, for example because the mount is read only, or the host denies access. | `kAccessDenied` |
| `X_STATUS_SHARING_VIOLATION` | The [share access](#share-access) of an open handle or of the new handle does not allow the open, or another program on the host has locked the file. | `kSharingViolation` |
| `0xC0000056` | The game marked the folder, or the folder that contains the file, for removal, and a handle of the folder is open. | None |
| `X_STATUS_UNSUCCESSFUL` | Another error occurred, such as an I/O error of the host. | Any other code |

Opening an existing file for writing on a read only mount does not fail. The game receives a handle that can only read.

A [file system provider](../filesystem/filesystem.md#file-system-providers) can return one more code, `kUnsupported`. The game receives it as `X_STATUS_NOT_IMPLEMENTED`.

### Share Access

When a game opens a file, it passes a share access. The share access selects whether other handles can read, write or delete the file while the handle is open. An open fails with `X_STATUS_SHARING_VIOLATION` in these cases:

- An open handle does not share an access that the new handle requests.
- The new handle does not share an access that an open handle has.

The SDK does not check the share access in these cases:

- The file belongs to the game or its update, or is on another read only mount.
- The game opens a cache partition as raw bytes.
- The new handle cannot read, write, execute or delete the file, for example because the game only queries its attributes.

### Read, Write, Move and Delete Status Codes

| Export | Status | Cause |
|---|---|---|
| `NtReadFile`, `NtReadFileScatter` | `X_STATUS_END_OF_FILE` | The read starts at or after the end of the file. |
| `NtReadFile`, `NtReadFileScatter` | `X_STATUS_ACCESS_DENIED` | The handle has no read access. |
| `NtReadFile`, `NtReadFileScatter`, `NtWriteFile` | `X_STATUS_INVALID_PARAMETER` | The offset is negative and is not a [special offset](#special-offsets) that the call accepts. |
| `NtWriteFile` | `X_STATUS_ACCESS_DENIED` | The handle has no write access, or the file is read only. |
| `NtWriteFile` | `X_STATUS_DISK_FULL` | A mount in memory, such as a cache partition, has no space left. |
| `NtReadFile`, `NtReadFileScatter`, `NtWriteFile` | `X_STATUS_ACCESS_VIOLATION` | The buffer is not in the memory of the game, or the game has no access to it. |
| `NtSetInformationFile`, rename | `X_STATUS_OBJECT_NAME_COLLISION` | A file with the new name exists, and the game does not want to replace it. |
| `NtSetInformationFile`, rename | `X_STATUS_OBJECT_NAME_NOT_FOUND` | The folder of the new name does not exist. |
| `NtSetInformationFile`, rename | `X_STATUS_NOT_SAME_DEVICE` | The new name is on another mount. |
| `NtSetInformationFile`, rename | `0xC0000056` | The game marked the folder of the new name for removal. |
| `NtSetInformationFile`, size | `X_STATUS_NOT_IMPLEMENTED` | The size of the file is fixed, such as that of a cache partition that the game opens as raw bytes. |
| `NtSetInformationFile`, delete | `X_STATUS_DIRECTORY_NOT_EMPTY` | The folder contains a file or a folder. |
| `NtSetInformationFile`, delete | `X_STATUS_ACCESS_DENIED` | The handle has no delete access, the mount is read only, or the path is the root of a mount. |
| `NtSetInformationFile`, position | `X_STATUS_INVALID_PARAMETER` | The position is negative. |
| `NtSetInformationFile`, I/O priority | `X_STATUS_INVALID_PARAMETER` | The priority is above 5. |
| `NtSetInformationFile`, link, mode or mount partitions | `X_STATUS_INVALID_PARAMETER` | The console does not accept these requests. |
| `NtDeleteFile` | `X_STATUS_DIRECTORY_NOT_EMPTY` | The folder contains a file or a folder. |
| `NtDeleteFile` | `X_STATUS_SHARING_VIOLATION` | An open handle of the file does not [share](#share-access) delete access. |
| `NtDeleteFile` | `X_STATUS_ACCESS_DENIED` | The file is open, the mount is read only, or the path is the root of a mount. |
| `NtQueryDirectoryFile` | `X_STATUS_NO_SUCH_FILE` | No file matches the search pattern, or the folder is empty. |
| `NtQueryDirectoryFile` | `X_STATUS_NO_MORE_FILES` | The listing has reached its end. |
| `NtQueryDirectoryFile` | `X_STATUS_INVALID_PARAMETER` | The search pattern is [not valid](#path-rules). |

### Special Offsets

A game passes a pointer to the offset of a read or write. Without a pointer, the call uses the current position of the handle. Two negative offsets have a special meaning:

| Offset | Meaning | Accepted by |
|---|---|---|
| -1 | The end of the file | `NtWriteFile` |
| -2 | The current position | All three calls, on a handle for synchronous I/O |

A handle with append access but no write access writes at the end of the file for every offset.

### Pending Requests

The SDK finishes every read and write before the call returns. As on the console, some requests on a handle for asynchronous I/O return `X_STATUS_PENDING`:

| File is on | Requests that return `X_STATUS_PENDING` |
|---|---|
| An [STFS device](#stfs-devices) | All requests that reach the file, including those that fail there, for example at the end of the file |
| Any other device | Successful requests on a handle that was opened without intermediate buffering |

A request with an invalid file handle, event handle or offset, or on a handle without the required access, returns its error immediately on every device.

When a call returns `X_STATUS_PENDING`, the status block contains the final status and the number of bytes. The event of the caller is set, and the callback (APC) is in the queue of the thread.

When `NtReadFile`, `NtReadFileScatter` or `NtWriteFile` returns an error, it does not change the status block, set the event of the caller or queue the callback. This includes `X_STATUS_END_OF_FILE`.

### Path Rules

The following rules apply when a game opens, queries, lists, renames or deletes a file:

- A path can start with `\??\`. The SDK removes this prefix. The new name in a rename cannot have it.
- A path cannot contain control characters, characters outside ASCII or any of `" + , < > |`.
- `*` and `?` are allowed only in the search pattern of `NtQueryDirectoryFile`. A `*` must be the last character or come before a period.
- The new name in a rename cannot contain `;` or `=`.

A path that breaks a rule returns `X_STATUS_OBJECT_NAME_INVALID`. A search pattern returns `X_STATUS_INVALID_PARAMETER` instead.

`ObCreateSymbolicLink` returns success when a link with the same name exists, and it does not change the existing link.

### STFS Devices

STFS is the package format of the console. A game can see differences between a file in an STFS package and a file on the disc, such as the [pending requests](#pending-requests). The SDK treats these mounts as STFS devices:

- Saved games and other content packages, including those stored as folders
- A game or update that is in an STFS package
- A device that the game creates with `StfsCreateDevice`

An SVOD package and a disc image are not STFS devices.

#### StfsCreateDevice

`StfsCreateDevice` creates an STFS device for a cache partition. The files of the device are in memory and are separate from the raw bytes of the partition. When the game creates a second device for the same partition, both paths lead to the same files.

The volume descriptor that the game passes determines the contents. A descriptor of zeros removes all files from the device. A descriptor from `StfsControlDevice` keeps them.

| Status | Cause |
|---|---|
| `X_STATUS_INVALID_PARAMETER` | The parameter block is not valid, or the backing file is not a cache partition. |
| `X_STATUS_INVALID_HANDLE` | The handle of the backing file is not valid. |
| `X_STATUS_OBJECT_NAME_COLLISION` | The device path belongs to another mount. |
| `X_STATUS_UNSUCCESSFUL` | The descriptor does not belong to the current contents of the device. |

#### StfsControlDevice

`StfsControlDevice` accepts these control codes:

| Code | Effect |
|---|---|
| 0 | Locks the device. File calls of other threads on the device wait until it is unlocked. |
| 1 | Unlocks the device. |
| 2, 4, 5 | None. The call returns success. |
| 3 | Writes the volume descriptor to the buffer of the caller. |

A code above 5 returns `X_STATUS_INVALID_DEVICE_REQUEST`. An address that is not an STFS device returns `X_STATUS_INVALID_PARAMETER`.

## XAM Input Exports

A game reads its controllers through the input exports of XAM. These exports use the [input system](../devices/input.md) of the SDK, which assigns the devices of the host to four users.

### Input Status Codes

| Status | Cause |
|---|---|
| `X_ERROR_SUCCESS` | The call succeeded. |
| `X_ERROR_DEVICE_NOT_CONNECTED` | The user has no device, the user index is above 3, or the flags do not select a device of the user. |
| `X_ERROR_BAD_ARGUMENTS` | A required pointer is null. |
| `X_ERROR_EMPTY` | The user is connected, but no keystroke is available. |
| `X_ERROR_FUNCTION_FAILED` | Another error occurred in the input system. |

### Exports

| Export | Purpose | Behavior |
|---|---|---|
| `XamInputGetState` | Reads the buttons, triggers and sticks. | A null pointer checks only whether the user is connected. This check does not use up a [short press](../devices/input.md#short-presses). |
| `XamInputGetCapabilities`, `XamInputGetCapabilitiesEx` | Read the type and features of the device. | `XamInputGetCapabilitiesEx` has one more parameter, which the SDK ignores. |
| `XamInputSetState` | Sets the vibration. | Has no flags to select a device or user. |
| `XamInputGetKeystroke` | Takes the next [keystroke](#keystrokes) of a user. | The game passes the user index by value. |
| `XamInputGetKeystrokeEx` | Takes the next keystroke of a user. | The game passes a pointer to the user index. When the flags select any user, the export writes the user of the keystroke to it. |
| `XamUserGetDeviceContext` | Reads the device context of a user. | Always writes 0. Returns success for user 0 and the index `0xFF`, and `X_E_DEVICE_NOT_CONNECTED` for the other users. |

User 0 is always connected, because the SDK provides an [idle pad](../devices/input.md#idle-pad) when there is no other device. While [UI blocks the input](../devices/input.md#blocking-game-input-while-ui-is-open), the state of a connected user is neutral, with no button pressed.

### User and Device Selection

A game selects a user with an index from 0 to 3. The index `0xFF` selects user 0.

The exports that read input take flags that select the devices and users:

| Flag | Value | Effect |
|---|---|---|
| `kXInputFlagGamepad` | `0x00000001` | Selects gamepads. |
| `kXInputFlagKeyboard` | `0x00000002` | Selects the keyboard, for keystrokes only. |
| `kXInputFlagAnyUser` | `0x40000000` | Selects a keystroke from any user. For the state and capabilities exports, selects user 0. |

The state and capabilities exports accept a call without device flags. If the call has device flags but not the gamepad flag, it returns `X_ERROR_DEVICE_NOT_CONNECTED`. The keystroke exports need the gamepad flag, the keyboard flag or both, and return `X_ERROR_DEVICE_NOT_CONNECTED` without them. A call with only the keyboard flag returns the same status while `hid.keystroke_passthrough` is off.

### Keystrokes

A game can read input as a series of keystrokes, which is common in menus and for text input.

- A gamepad creates a keystroke for each press and release of a button, a trigger or a stick direction. The last key pressed repeats while the user holds it. A press that ends before the game reads the keystroke is lost, even with `hid.keep_short_presses`.
- The keyboard creates keystrokes only when the setting `hid.keystroke_passthrough` is on. See [Settings](../app/settings.md).

When no keystroke is available, the exports fill the keystroke structure with zeros.
