# Filesystem

A program built with the SDK works with two sets of files. The program has its own files, such as the config file, the logs and the saved games. The game has its data files, which can be a folder, a package or a disc image. You choose the location of both with settings.

A game opens files with Xbox 360 paths such as `game:\data\a.bin`. The SDK maps these guest paths to files on the host. You can change the map to add files, replace files of the game or load the game from a source of your own.

## Program Folders {#app-folders}

These settings choose where the program keeps its own files:

| Setting | Contents |
|---|---|
| `app.root` | Base folder that contains the other locations by default |
| `app.config_file` | [Config file](../app/settings.md) |
| `app.log_root` | [Log files](../app/logging.md) |
| `app.user_root` | [Saved games, content packages and profile data](#saves-and-content) |
| `app.cache_root` | [Saved shaders and pipelines](#saved-shaders-and-pipelines) and temporary [writes of the game](#writes-to-a-package-or-disc-image) |

For example, the following command keeps the saved games on another disk:

```
mygame --app.user_root=D:\saves
```

Set the folders in `OnConfigure` of your app class, on the command line, in the environment or in the [config file](../app/settings.md#config-file). For `app.config_file`, use only `OnConfigure` or the command line. Use an absolute path for `app.user_root`. If the path is relative and the program changes its working directory, the saved data can end up in two folders. See [Settings](../app/settings.md#app) for the defaults.

To read a folder from code, use the settings objects. `REX_PATHS()` returns the settings `config_file`, `user_root` and `cache_root`:

```cpp
#include <rex/path_settings.h>

const std::filesystem::path saves = REX_PATHS().user_root.Get();
```

`root` and `log_root` are members of your app class.

### App Folder

When you do not set `app.root`, the program keeps its files in the app folder. This is the folder of the executable.

The program uses a separate folder instead if it cannot write to the folder of the executable, or if it runs as a macOS app bundle, a Linux AppImage or an Android app. This folder has the name of the app and is in the following location:

| Platform | Location |
|---|---|
| Windows | `%APPDATA%` |
| macOS | `~/Library/Application Support` |
| Linux | `$XDG_CONFIG_HOME`, or `~/.config` if the variable is not set |
| Android | External files folder of the app, as explained in [Files on the Device](../reference/android.md#files-on-the-device) |

### Single Instance

Two copies of a program that use the same folders can overwrite each other's files. To allow only one running copy, set `app.instance_lock` to a name that is unique to your program:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry&) {
  return instance_lock.Set("com.example.mygame");
}
```

A second copy with the same name does not start. See [Exit Codes](../reference/errors.md#exit-codes) for the code that it returns.

## Game Files {#game-folders}

Set `title.game_root` to the location of the game:

```
mygame --title.game_root=assets
```

The game can be in one of these forms:

- A folder that contains the files of the game
- A disc image in the [GDFX](../reference/glossary.md#gdfx) format, often with the extension `.iso`
- A package in the [STFS](../reference/glossary.md#stfs) format, which is used for downloaded games and content, or in the [SVOD](../reference/glossary.md#svod) format, which is used for discs installed to storage. An SVOD package can consist of a header file and a folder with the same name and the extension `.data`. Select the header file and keep the folder next to it.

The SDK detects the format of a file from its contents, and the file name can have any extension. To extract a disc image or a package to a folder, use [`rexglue vfs dump`](../reference/cli.md#vfs-dump).

These settings control the game files:

| Setting | Purpose |
|---|---|
| `title.game_root` | Selects the game. |
| `title.update_root` | Selects the files that the game reads as `update:`. |
| `title.game_vfs_overlay` | Selects files that replace files of the game. See [VFS Overlays](#vfs-overlays). |
| `title.game_writable` | Lets the game change the files in its folder. |
| `title.game_vfs_write_overlay` | Selects a folder for the changes that the game makes to a package or disc image. |
| `title.metadata_root` | Selects the folder of the [achievement metadata](#metadata). |
| `title.entry` | Selects the executable of the game. |
| `title.imports` | Lists other files of the game that the executable can import from. |

Relative paths start from the working directory. See [Settings](../app/settings.md#title) for the values, the defaults and when a change is possible.

The patch of a title update belongs next to the executable of the game, not in `title.update_root`. See [Runtime](../runtime/index.md#load).

### Writes by the Game {#writes-to-a-package-or-disc-image}

Some games create or change files next to their data. The form of the game determines where these changes go:

| Game files | Setting | Result |
|---|---|---|
| Folder | None | The game cannot write to the folder. |
| Folder | `title.game_writable = true` | The game changes the files in the folder. |
| Package or disc image | None | The changes go to a temporary folder and are lost when the game ends. |
| Package or disc image | `title.game_vfs_write_overlay` | The changes go to the folder that you select and are available at the next start. |

The SDK never changes a package or a disc image. The temporary folder is `game_writes` in `app.cache_root`. If `app.cache_root` is empty, the game cannot write to a package or disc image.

When you select a folder with `title.game_vfs_write_overlay`, these rules apply:

- The setting has no effect when the game files are in a folder.
- The SDK creates the folder if it does not exist. The parent folder must exist.
- The first write to a file copies the whole file to the folder. If the game renames a folder, the SDK copies every file in it.
- The file `.rexwhiteouts` lists the paths that the game deleted or renamed. While the game is closed, you can delete this file to restore them.
- Files with the extension `.rexpart` are incomplete copies. The SDK removes them at the next start.

When a game opens a file for writing in a place that is read only, the SDK opens the file for reading and logs a warning.

### Achievement Metadata {#metadata}

The SDK reads the names, descriptions and icons of achievements from the file `achievements.toml` and the folder `icons` next to it. [`rexglue init achievements`](../reference/cli.md#init-achievements) creates both. The game runs without them.

If `title.metadata_root` is set, the SDK searches only that folder. Otherwise, it uses the first of these locations that contains the file:

1. The folder `metadata` in `title.game_root`
2. The folder `metadata` next to `title.game_root`
3. The folder `title.game_root`

The SDK does not read metadata from a package or a disc image. Put the `metadata` folder next to the file instead.

## Saves and Content

The SDK stores the data that belongs to a user in `app.user_root`. Saved games and downloaded content are both stored as content packages:

| Data | Path in `app.user_root` |
|---|---|
| Content package | `<XUID>/<title ID>/<content type>/<name>` |
| Header of a package | `<XUID>/<title ID>/Headers/<content type>/<name>.header` |
| Information about an installed package | `<XUID>/<title ID>/Headers/<content type>/<name>.package.toml` |
| Enabled and disabled packages | `content_state.toml` |
| Profile settings of a game | `<title ID>/profile/<profile name>/<setting ID>` |
| Unlocked achievements | `achievements/<title ID>.toml` |
| History of the console overlay | `console_history.txt` |

The paths contain these values:

| Value | Meaning |
|---|---|
| `<XUID>` | ID of the profile that the package belongs to, with 16 hexadecimal digits. Downloaded content belongs to no profile and uses `0000000000000000`. |
| `<title ID>` | ID of the game, with eight hexadecimal digits |
| `<content type>` | Type of the package, with eight hexadecimal digits, such as `00000001` for a saved game or `00000002` for downloaded content |
| `<name>` | File name of the package |
| `<profile name>` | Name of the profile, such as `User` |
| `<setting ID>` | ID of the profile setting, with eight hexadecimal digits |

The default profile has the name `User` and the XUID `B13EBABEBABEBABE`. If a game with the title ID `12345678` creates a saved game named `save0`, the files are in this folder:

```
B13EBABEBABEBABE/12345678/00000001/save0
```

A saved game is a normal folder. You can copy it to make a backup. A package can contain an image named `__thumbnail.png`.

To install downloaded content from a package file, call `InstallContent` on the content manager. See [Downloadable Content](../runtime/kernel.md#downloadable-content).

## Saved Shaders and Pipelines

The Xenos graphics modules save the shaders and pipelines of each game in the folder `shaders/shareable` of `app.cache_root`. On the next start, they prepare them while the game loads. If `app.cache_root` is empty, they save nothing. You can delete the files while the game is closed.

## Guest Paths {#links-and-mounts}

A guest path starts with a short name such as `game:`, which the SDK resolves in two steps:

1. A link maps the short name to a device path. For example, `game:` stands for `\Device\Harddisk0\Partition1`.
2. A mount maps the device path to a source of files, such as a host folder or a disc image.

With `title.game_root` set to the folder `assets`, the path `game:\data\a.bin` leads to the host file `assets/data/a.bin`.

Names match regardless of uppercase and lowercase letters, on every platform. If several links or mounts match a path, the longest one applies.

When a game loads, the SDK creates these mounts:

| Link | Device path | Contents |
|---|---|---|
| `game:`, `d:` | `\Device\Harddisk0\Partition1` | Game files from `title.game_root` |
| `update:` | `\Device\Harddisk0\PartitionUpdate` | Files from `title.update_root`, read only. Exists only when the setting contains a valid path. |
| None | `\Device\Harddisk0` | The file `Partition0`, which represents the start of the hard disk |
| None | `\Device\Harddisk0\Cache0` and `\Device\Harddisk0\Cache1` | Cache partitions of 2 GiB each |

The hard disk and cache mounts are in memory, and their contents are lost when the game ends. A game that uses a cache partition creates its own link to it, usually `cache:`.

Each content package that a game opens gets a mount such as `\Device\Content\1` and a link with a name that the game chooses, such as `save:`.

### Opening a File

Your code can open files by their guest paths. Call `GetFileSystem` on the title runtime while a game is loaded:

```cpp
#include <vector>

#include <rex/filesystem/file_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>

rex::Result<void> MyApp::OnTitleLaunch(rex::kernel::TitleRuntime& title) {
  rex::filesystem::IFileSystem& files = title.GetFileSystem();

  REX_TRY(rex::filesystem::OpenResult opened, files.Open("game:\\data\\a.bin", {}));
  std::vector<rex::u8> data(opened.file->GetInfo().size);
  REX_TRY(const size_t count, opened.file->Read(data, 0));
  REXLOG_INFO("read {} bytes", count);
  return rex::Ok();
}
```

The file closes when the `IFile` object is destroyed. Close all files before the game unloads.

A failed call returns an error with a `FileSystemError` code. Call `rex::filesystem::CodeOf` to get the code from the error. [Export Status Codes](../appendix/file-exports.md) lists the status that a game receives for each code.

### Adding a Mount

To give a game or your own code access to more files, add a mount and a link. In this example, `files` is the filesystem from the previous section:

```cpp
rex::filesystem::MountEntry entry;
entry.path = "\\Device\\Extras";
entry.source = "extras";
entry.flags = rex::filesystem::MountFlags::kWritable;

REX_TRY_VOID(files.Mount(entry));
REX_TRY_VOID(files.AddSymbolicLink("extras:", entry.path));
```

A mount is read only unless you set `kWritable`. All mounts and links are removed when the game unloads.

The `type` of the entry selects the source of the files:

| Type | Source |
|---|---|
| `kHostDirectory` | Host folder. This is the default. A writable mount creates the folder if it does not exist. |
| `kSTFS` | STFS or SVOD package, always read only |
| `kDiscImage` | Disc image, always read only |
| `kMemory` | Files in memory, which are lost when the mount is removed |
| `kNull` | Empty files with the names in `null_paths` |
| `kProvider` | [File system provider](#file-system-providers) |

For `kSTFS`, the source can be the package or a folder that contains it.

A file in a host folder cannot have a name that contains a control character or one of the characters `: < > " | ? * \ /`. This rule applies on every platform.

## VFS Overlays

A VFS overlay adds files to a game or replaces them without changing the game files. Use it for modifications, translations and test data. An overlay can be a folder, a package or a disc image with the same folder structure as the game.

To replace `game:\data\a.bin`, create the file `mods/data/a.bin` and select the folder:

```
mygame --title.game_root=assets --title.game_vfs_overlay=mods
```

To use several overlays, pass them to the title runtime before you launch the game. The first one has priority:

```cpp
rex::Result<void> MyApp::OnInit() {
  std::vector<rex::filesystem::MountSource> overlays;
  overlays.push_back({.path = "mods/textures"});
  overlays.push_back({.path = "mods/fixes"});
  return GetTitleRuntime().SetVFSOverlays(std::move(overlays));
}
```

The overlay in `title.game_vfs_overlay` has priority over this list.

The following rules apply:

- A folder listing contains the files of the game and of all overlays, with each name once.
- The SDK reads the file list of an overlay when it adds the overlay. It does not find files that you add to the folder later.
- The game never changes an overlay. Changes to a file go to the [write folder](#writes-to-a-package-or-disc-image) of a package or disc image.
- In a writable game folder, avoid overlays for files that the game changes. The changed file goes to the game folder, and the overlay hides it at the next start. If the game folder contains the same file as the overlay, the game can replace the whole file, but a write to the existing file fails.
- The game does not load if an overlay does not exist or is not a valid package or disc image.

### Changing Overlays While the Game Runs

Call `AddVFSOverlay` and `RemoveVFSOverlay` on the filesystem:

```cpp
const rex::filesystem::MountSource overlay{.path = "mods/fixes"};

REX_TRY_VOID(files.AddVFSOverlay("game:", overlay));
// ...
REX_TRY_VOID(files.RemoveVFSOverlay("game:", overlay));
```

The new overlay has priority over the others. A file that the game has open does not change until the game opens it again.

To make the SDK find new files in an overlay folder, remove the overlay and add it again.

## File System Providers

A file system provider supplies files from your code. Use one to read an archive format that the SDK does not support, or to create files while the program runs. A provider can be a VFS overlay, a mount or the whole game.

Implement `IFileSystemProvider` for the file tree and `IFileReader` for an open file. The following provider contains one file, `options.txt`:

```cpp
#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/string/text.h>

namespace fs = rex::filesystem;

constexpr std::string_view kName = "options.txt";
constexpr std::string_view kText = "difficulty=hard";

class OptionsReader final : public fs::IFileReader {
 public:
  rex::u64 GetSize() const override { return kText.size(); }

  rex::Result<size_t> Read(std::span<rex::u8> buffer, rex::u64 offset) override {
    if (offset >= kText.size()) {
      return size_t{0};
    }
    const size_t start = static_cast<size_t>(offset);
    const size_t count = std::min(buffer.size(), kText.size() - start);
    std::memcpy(buffer.data(), kText.data() + start, count);
    return count;
  }
};

class OptionsProvider final : public fs::IFileSystemProvider {
 public:
  rex::Result<fs::FileInfo> GetFileInfo(std::string_view path) override {
    fs::FileInfo info;
    if (path.empty()) {
      info.attributes = fs::FileAttributes::kDirectory;
      return info;
    }
    if (!rex::string::utf8_equal_ignore_case(path, kName)) {
      return rex::Err<fs::FileInfo>(NotFound());
    }
    info.name = kName;
    info.attributes = fs::FileAttributes::kNormal;
    info.size = kText.size();
    return info;
  }

  rex::Result<std::vector<fs::FileInfo>> List(std::string_view path) override {
    if (!path.empty()) {
      return rex::Err<std::vector<fs::FileInfo>>(NotFound());
    }
    REX_TRY(fs::FileInfo file, GetFileInfo(kName));
    return std::vector<fs::FileInfo>{file};
  }

  rex::Result<std::unique_ptr<fs::IFileReader>> Open(std::string_view path) override {
    if (path != kName) {
      return rex::Err<std::unique_ptr<fs::IFileReader>>(NotFound());
    }
    return std::unique_ptr<fs::IFileReader>(std::make_unique<OptionsReader>());
  }

 private:
  static rex::Error NotFound() {
    return fs::BuildError(fs::FileSystemError::kNotFound, "no such file");
  }
};
```

Follow these rules when you write a provider:

- Paths are relative to the root of the tree and use backslashes. The root is the empty path.
- `GetFileInfo` must ignore the difference between uppercase and lowercase letters. `List` and `Open` receive names as `List` returned them.
- The SDK reads the whole tree through `List` when it adds the provider. If the provider is a mount or the whole game, the SDK finds a file that appears later when the game opens it. If the provider is a VFS overlay, the SDK finds the file only after you remove the overlay and add it again.
- Calls can come from any thread.
- Create every error with `rex::filesystem::BuildError`. The game receives any other error as a general I/O error.

### Using a Provider

You can use a provider in three ways:

| Use | How to set it |
|---|---|
| VFS overlay | Set `provider` in a `MountSource` instead of `path`. |
| Mount | Set `type` to `kProvider` and `provider` in a `MountEntry`. |
| Whole game | Return the provider from `CreateTitleFileSystemProvider` in your app class. |

The provider replaces `title.game_root` when it supplies the whole game:

```cpp
rex::Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> MyApp::CreateTitleFileSystemProvider() {
  return std::make_shared<ArchiveProvider>();
}
```

In this example, `ArchiveProvider` is a provider that you write for the archive format of the game.

A provider is read only. Changes that the game makes go to a write folder, as for a package or disc image.

An installer often needs to know which release of a game the user selected. To find out, call `ReadSectionDigest` on `REX_FILESYSTEM_FACTORY()` from `rex/filesystem/file_system_factory.h`. It returns the section digest of the executable in a provider, which is a hash that identifies the release. If a title update patch is next to the executable, the digest is that of the updated executable. See [Matching the Executable](../runtime/index.md#matching-the-executable).

## Asynchronous Reads and Writes {#io-completion}

A game can request a read or write and continue to run while the console performs the transfer. The game then receives the result through a status block, an event or a callback.

The SDK finishes each read and write before the call returns. Some calls return `X_STATUS_PENDING` as on the console, but the data and the result are available at that time. A hook on one of these calls does not need to wait. See [Pending Requests](../appendix/file-exports.md#pending-requests) for the calls that return this status.

## Troubleshooting

Some messages refer to `title.game_root` and `title.update_root` by their older names, `game_data_root` and `update_data_root`.

| Log message | Solution |
|---|---|
| `... is not an STFS, SVOD or GDFX image` | The file is in a format that the SDK does not support, or it is damaged. Extract the game to a folder and select the folder. |
| `SVOD lists ... data fragments, ...` | Copy the whole `.data` folder next to the header file of the package. |
| `VFS overlay '...' does not exist` | Check the path of the overlay. A relative path starts from the working directory. |
| `the parent of VFS write overlay '...' does not exist` | Create the parent folder of `title.game_vfs_write_overlay`. |
| `update_data_root is not mounted, ...` | The game runs without `update:`. The file in `title.update_root` is damaged, or it is not a package or disc image. |
| `no mount covers '...'` | The game uses a path that has no mount. If the path starts with `update:`, set `title.update_root` to a path that exists. Otherwise, [add a mount](#adding-a-mount). |
| `'...' is read only, opening it for read` | The game tries to write to a read only location. See [Writes by the Game](#writes-to-a-package-or-disc-image). |
| `'...' is a file in one layer and a folder in another, the first one wins` | An overlay and the game use the same name for a file and a folder. Rename the entry in the overlay. |
