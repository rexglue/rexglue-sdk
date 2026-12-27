# Android

You can build a project as an Android app and run it on a phone or tablet. In this guide, you build the SDK for Android, add an app package (APK) to your project, and install and start the app.

Start with a project that builds and runs on your computer. See [Getting Started](../getting-started.md) to create one. The examples use its project `foobar`.

## Requirements

The device needs an ARM64 processor, Vulkan and Android 14 (API level 34) or newer.

Build on a computer that runs Linux or macOS, with these tools:

| Tool | Requirement |
|---|---|
| Tools for the SDK | The tools from [Getting Started](../getting-started.md#install-the-tools). The build uses them to compile `rexglue` for your computer. |
| Android NDK | A version with Clang 20 or newer |
| Android SDK | The packages `platforms;android-34`, `build-tools;34.0.0` or newer, and `platform-tools` |
| JDK | Version 17 or newer |

The command line tools of the Android SDK can install its packages:

```
sdkmanager "platforms;android-34" "build-tools;34.0.0" "platform-tools"
```

## Build and Install the SDK

1. Set two environment variables to the folders of the NDK and the Android SDK:

    ```
    export ANDROID_NDK_HOME=<NDK folder>
    export ANDROID_HOME=<Android SDK folder>
    ```

2. Configure, build and install the SDK from its source folder:

    ```
    cmake --preset android-arm64
    cmake --build out/build/android-arm64 --target install
    ```

The SDK for Android is now in `out/install/android-arm64`.

### Package Layout

The installed package differs from the package for a computer in these folders:

| Folder | Contents |
|---|---|
| `host/bin` | The `rexglue` tool, built for your computer |
| `lib` | The SDK libraries and modules for Android |
| `lib/cmake/rexglue` | The CMake functions, including the one that builds an APK |
| `share/java/SDL3` | The Java classes of SDL3, which every APK includes |

A project build runs the tool in `host/bin`. For this reason, the package works only on computers with the same operating system and processor as the one that built it.

## Add an APK to Your Project

1. Android loads the program as a shared library. In `CMakeLists.txt`, replace the `add_executable` lines with these:

    ```cmake
    if (ANDROID)
      add_library(foobar SHARED src/main.cpp)
    elseif (WIN32)
      add_executable(foobar WIN32 src/main.cpp)
    else ()
      add_executable(foobar src/main.cpp)
    endif ()
    ```

    You do not need to change `src/main.cpp`.

2. Add the APK after the line `rexglue_setup_target(foobar)`:

    ```cmake
    if (ANDROID)
      rexglue_add_android_apk(
        foobar_android
        TARGET foobar
        PACKAGE com.example.foobar
        LABEL "Foobar"
      )
    endif ()
    ```

    `PACKAGE` is the package name of the app, and `LABEL` is the name that the device shows. See [CMake](cmake.md#rexglue_add_android_apk) for the other arguments.

3. Configure the project from its folder. The project has no preset for Android, so pass the options on the command line:

    ```
    cmake -S . -B out/build/android-arm64 -G "Ninja Multi-Config" \
      -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
      -Drexglue_DIR=<SDK folder>/out/install/android-arm64/lib/cmake/rexglue
    ```

4. Build the APK:

    ```
    cmake --build out/build/android-arm64 --config Debug --target foobar_android
    ```

    The result is `out/build/android-arm64/foobar_android/Debug/foobar_android.apk`.

### Signing

The build signs the APK with the debug key of the Android SDK, `~/.android/debug.keystore`. If this file does not exist, the build creates a key in its own folder. There is no option for a release key.

Every APK is debuggable. You can read the private files of the app with `adb shell run-as <package>` and load GPU debug layers, such as the Vulkan validation layer.

## Install and Start the App

Turn on USB debugging on the device and connect it to your computer.

1. Install the APK:

    ```
    adb install -r out/build/android-arm64/foobar_android/Debug/foobar_android.apk
    ```

2. Copy the game files to the folder of the app and make them readable for it:

    ```
    adb push <game folder> /storage/emulated/0/Android/data/com.example.foobar/files/game
    adb shell chmod -R 777 /storage/emulated/0/Android/data/com.example.foobar/files/game
    ```

3. Start the app with the path of the game files:

    ```
    adb shell am start -n com.example.foobar/dev.rexglue.app.ReXActivity \
      --esa args --title.game_root=/storage/emulated/0/Android/data/com.example.foobar/files/game
    ```

The app opens in full screen and landscape.

### Command Line Options

The value `args` in the start command holds the command line of the program. Separate several options with commas:

```
--esa args --title.game_root=<folder>,--gpu.vsync=false
```

The app reads `args` only when it starts. Close a running app with `adb shell am force-stop com.example.foobar` before you start it with other options.

An app that the user opens from the launcher has no command line options. For this case, set `title.game_root` in the config file or in the `OnConfigure` function of your app class.

## Files on the Device

The app stores its files in `/storage/emulated/0/Android/data/<package>/files`. This folder contains a folder with the name of the app, such as `foobar`, for the config file, the log files and the saved data. See [Filesystem](../filesystem/filesystem.md) for the settings that change these locations.

The log of the SDK is only in the log file and does not appear in `logcat`. The Android activity of the app writes its own errors to `logcat` with the tag `ReXGlue`, such as a document that it cannot open. After a crash, the SDK and Android each write a crash report.

## Open Files with the File Picker

`IUISystem::ShowFileDialog` opens the file picker of Android. The app can open only the files that the user selects there, and it keeps this access after a restart. The picker cannot select folders.

The result is a content URI, such as `content://com.android.externalstorage.documents/document/primary%3ADownload%2Fgame.iso`. You can use a content URI in these places:

- The game root, the update root and a [VFS overlay](../filesystem/filesystem.md#vfs-overlays), for a package or a disc image
- `rex::platform::GetHostFileInfo`, `ReadHostFile` and `WriteHostFile`
- `rex::memory::MappedMemory::Open`
- `OpenContainer` and `ReadPackageHeader` of `rex::filesystem::IFileSystemFactory`

You cannot open a content URI with `std::filesystem` or a file stream. Do not take the file name from the URI, because many URIs do not contain it. Call `GetHostFileInfo` to get the name and the size of the file. To check for a content URI, call `rex::platform::IsContentURI`.

Some files must be copied to the device storage first:

- A file of a cloud provider that does not support reading from any position
- A package that keeps its data in a separate `.data` folder, such as a Games on Demand package. Copy the package and the folder to the files folder of the app, and use the path of the package.

## Troubleshooting

| Message | Solution |
|---|---|
| `Could not find a package configuration file provided by "rexglue"` | Set `-Drexglue_DIR` to the folder `lib/cmake/rexglue` of the Android package. |
| `The ReXGlue SDK package at ... has no rexglue tool at ...` | Run `cmake --build out/build/android-arm64 --config Release --target install` in the SDK folder on this computer. |
| `Unknown CMake command "rexglue_add_android_apk"` | CMake found an SDK package for another platform. Set `-Drexglue_DIR` to the Android package. |
| `Unsupported Android architecture` | Configure with `-DANDROID_ABI=arm64-v8a`. |

These messages start with `rexglue_add_android_apk:`

| Message | Solution |
|---|---|
| `the build does not target Android` | Configure with the toolchain file of the NDK, or put the call inside `if (ANDROID)`. |
| `TARGET, PACKAGE and LABEL are required` | Pass all three arguments. |
| `SDL built no SDL3.jar.` | Install a JDK and set `ANDROID_HOME`. Then configure the SDK again in an empty build folder. |
| `a JDK with javac, jar and keytool is required` | Install a JDK, version 17 or newer. A Java runtime does not include `javac`. |
| `ANDROID_HOME does not name the Android SDK folder` | Set `ANDROID_HOME` to the folder of the Android SDK. |
| `... android.jar is missing.` | Install the platform that the message names, such as `platforms;android-34`. |
| `no build tools with aapt2, d8, zipalign and apksigner in ...` | Install a build tools package, such as `build-tools;34.0.0`. |
