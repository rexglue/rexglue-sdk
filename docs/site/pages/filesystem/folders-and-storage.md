# Folders and Storage

A program keeps its files in host folders, and a setting chooses each folder. The `app.*` settings hold the folders of the program itself, and the `title.*` settings hold the folders of the game files. The [filesystem](filesystem.md) then mounts the game folders under guest paths such as `game:`.

## App Folders

The `app.*` settings choose the folders of the program. They are [`kInitOnly`](../app/settings.md#traits), which fixes them once the systems start. The [Settings Reference](../reference/cvars.md#app) gives the type and default of each.

- `app.root` is the base folder of the program, by default the [app folder](#app-folder).
- `app.config_file` is the config file.
- `app.log_root` is the folder of the log files.
- `app.user_root` is the folder of the saves, content packages and profile data. See [Saves and Content](#saves-and-content).
- `app.cache_root` is the folder of the shader and pipeline caches and of `game_writes`, which takes the writes to a package or disc image game until exit. See [Shader Cache](#shader-cache) and [Writes to a Package or Disc Image](filesystem.md#writes-to-a-package-or-disc-image).

The defaults of the other four start from `app.root`, and a change of `app.root` moves all four. The default config file is named after `app.name`, the name that the program passes to the `App` constructor.

From code, `app.root` and `app.log_root` are members of your `App`. `app.config_file`, `app.user_root` and `app.cache_root` are members of `REX_PATHS()`. For example, `REX_PATHS().user_root.Get()` returns the user folder.

### App Folder

The app folder is the folder of the executable. In two cases the app uses a folder named after the app in the user config folder of the system:

- The app cannot write to the folder of the executable.
- The app runs as a packaged app, which is an app bundle on macOS, an AppImage on Linux and an app on Android.

| Platform | User config folder |
|---|---|
| Windows | `%APPDATA%` |
| macOS | `~/Library/Application Support` |
| Linux | `$XDG_CONFIG_HOME`, or `~/.config` when that is unset |
| Android | The external files folder of the app. See [Files on the Device](../android.md#files-on-the-device). |

When the system has no user config folder, such as with no home folder, the app folder stays the folder of the executable.

### Single Instance

`app.single_instance` holds the name of a lock that only one running copy of the program can hold. When the setting is empty, the default, the app takes no lock. A second copy with the same name fails in `App::Init` and exits with code 75 (see [Exit Codes](../reference/errors.md#exit-codes)). Set the name in `OnConfigure`, in the config file, in the environment (`REX_APP_SINGLE_INSTANCE`) or on the command line.

## Game Folders

The `title.*` settings choose the files of the game. They are [`kLockedInGame`](../app/settings.md#traits), which fixes them from launch until the game unloads. The [Settings Reference](../reference/cvars.md#title) gives the type and default of each, and the older [command line options](../reference/cvars.md#command-line-options) such as `--game_data_root`.

- `title.game_root` is the game, mounted as `game:`. It is a folder, an STFS or SVOD package file, or a GDFX disc image (ISO) file.
- `title.game_vfs_overlay` is a folder, package or disc image whose files replace those of the game. See [VFS Overlays](filesystem.md#vfs-overlays).
- `title.game_vfs_write_overlay` is the folder that keeps what the game writes when the game is a package or a disc image. See [Writes to a Package or Disc Image](filesystem.md#writes-to-a-package-or-disc-image).
- `title.game_writable` lets a game folder take writes in place.
- `title.update_root` is mounted as `update:`. It is a folder, a package file or a disc image file. The title update patch of the executable is not read from it (see [Load](../runtime/lifecycle.md#load)).
- `title.metadata_root` is the folder of the achievement metadata. See [Metadata](#metadata).
- `title.entry` is the executable under `game:` that `TitleRuntime::Load` loads.
- `title.imports` lists other files under `game:` that the executable can import from, separated by `|`.

`TitleApp::LaunchTitle` fails when `title.game_root` is empty or does not exist, and the title fails to load when it is neither a folder nor a readable package or disc image. A relative `title.game_root` or `title.update_root` is relative to the working directory.

### Metadata

The runtime reads the names, descriptions and icons of the achievements from a file named `achievements.toml` and an `icons` folder next to it. [`rexglue init achievements`](../reference/cli.md#init-achievements) writes both from the XEX. The game runs without the file. When `title.metadata_root` is not empty, the runtime looks for the file only in that folder. While the setting is empty, the runtime tries three places in order:

1. The `metadata` folder in `title.game_root`.
2. A `metadata` folder next to `title.game_root`.
3. `title.game_root` itself.

The runtime does not read metadata from inside a package or a disc image. With one of those as `title.game_root`, only the second place can match.

## Saves and Content

XAM stores the saves, the downloaded content and the profile data of the game under `app.user_root`. A content package is a save or a piece of downloaded content.

| Item | Path under `app.user_root` |
|---|---|
| Content package | `<XUID>/<TitleID>/<ContentType>/<Name>` |
| Package header | `<XUID>/<TitleID>/Headers/<ContentType>/<Name>.header` |
| Package thumbnail | `__thumbnail.png` inside a package folder |
| Saved game | `<XUID>/<TitleID>/00000001/<Name>` |
| Marketplace content | `0000000000000000/<TitleID>/00000002/<Name>` |
| Profile setting | `<TitleID>/profile/<ProfileName>/<SettingID>` |
| Achievement state | `achievements/<TitleID>.toml` |
| Console overlay history | `console_history.txt` |

The parts in angle brackets are filled in for each item:

- `<XUID>` is the ID of the profile that the item belongs to, as 16 uppercase hexadecimal digits.
- `<TitleID>` is the title ID of the game, as 8 uppercase hexadecimal digits.
- `<ContentType>` is the content type, as 8 uppercase hexadecimal digits, such as `00000001` for a saved game.
- `<Name>` is the file name of the content package.
- `<ProfileName>` is the name of the profile.
- `<SettingID>` is the ID of the profile setting, as 8 uppercase hexadecimal digits.

The default profile has the name `User` and the XUID `B13EBABEBABEBABE`. A saved game named `save0` of that profile, for a game with the title ID `12345678`, is at `B13EBABEBABEBABE/12345678/00000001/save0` under `app.user_root`.

- A content package that the game creates is a folder on the host. The files that the game writes into the package are plain files in that folder.
- Marketplace content (DLC) belongs to no profile, and its XUID folder is `0000000000000000`.
- Folder names under `app.user_root` match without regard to case. When a folder exists whose name differs from a content package or achievement path only in case, the SDK uses that folder.

Use an absolute `app.user_root`. With a relative one, content packages and profile data resolve it once, against the working directory when the game loads, and achievement state and the console overlay history resolve it at each file open. A program that changes its working directory then splits its files across two folders.

### Content Mounts

When the game opens a content package, XAM mounts it in the filesystem and links the root name that the game chose, such as `save:`, to the mount. The first package opened is mounted at `\Device\Content\1`, the second at `\Device\Content\2`, and the number counts up with each open.

- A package stored as a folder is a writable host directory mount.
- A package stored as a file is a read only STFS mount.

## Shader Cache

The Xenos graphics drivers store the guest shaders and the pipeline descriptions that a game used under `app.cache_root`, one set of files per title ID. At the next start the driver translates them again from these files. The first start after a change of `gpu.xenos.vertex_math` or `gpu.xenos.texture_fetch` (see [Settings Reference](../reference/cvars.md#gpuxenos)) removes the stored pipeline descriptions of a game, and the driver stores new ones. With an empty `app.cache_root`, or with `gpu.xenos.store_shaders` off, nothing is stored.

| Item | Path under `app.cache_root` |
|---|---|
| Direct3D 12 pipeline descriptions | `shaders/shareable/<TitleID>.<method>.d3d12.xpso` |
| Vulkan pipeline descriptions | `shaders/shareable/<TitleID>.<method>.vk.xpso` |
| Guest shaders | `shaders/shareable/<TitleID>.xsh` |

The method is the one that the driver uses to emulate the render targets of the console. Each method keeps its own pipeline file.

| Driver | Methods | Setting that chooses one | With the setting empty |
|---|---|---|---|
| Direct3D 12 | `rov` (rasterizer ordered views), `rtv` (render target views) | `gpu.d3d12.render_target_path` | `rov` on an Intel adapter that supports it, `rtv` otherwise |
| Vulkan | `fsi` (fragment shader interlock), `fbo` (framebuffer objects) | `gpu.vulkan.render_target_path` | `fbo` |

A method that the device cannot run falls back to `rtv` or `fbo`.

`gpu.xenos.dump_shaders` sets a separate folder where the driver writes the shaders it translates, for debugging.
