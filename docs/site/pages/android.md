# Android

An SDK built for Android packages a project as an Android app, an APK. This page builds the SDK for Android, adds the APK to a project, and installs and runs the app on a device.

This page uses two terms. The build machine is the PC that runs CMake, and the device is the Android phone or tablet that runs the app. Start from a project that builds and runs on the build machine, as [Getting Started](getting-started.md) shows.

## Supported Devices

- The device has an ARM64 processor (the `arm64-v8a` ABI). The SDK configure stops for any other Android architecture.
- The device runs Android 14 (API level 34) or newer. The APK requires the API level of the build, which is 34 in the `android-arm64` preset.
- Graphics run on Vulkan.

## Install the Tools

The build machine runs Linux or macOS. Install these tools on it:

| Tool | Requirement |
|---|---|
| The tools of [Getting Started](getting-started.md#install-the-tools) | The Android build of the SDK builds `rexglue` for the build machine, with the compiler of the build machine. |
| Android NDK | An NDK with Clang 20 or newer. The environment variable `ANDROID_NDK_HOME` holds its folder. |
| JDK | Version 17 or newer, with `javac`, `jar` and `keytool`. |
| Android SDK | The environment variable `ANDROID_HOME` holds its folder. It has the platform `platforms;android-34` and one build tools package with `aapt2`, `d8`, `zipalign` and `apksigner`, such as `build-tools;34.0.0`. |
| `zip` | On the `PATH`. |
| `adb` | From the `platform-tools` package of the Android SDK, to install and run the app. |

With the command line tools of the Android SDK, this command installs the three SDK packages:

```
sdkmanager "platforms;android-34" "build-tools;34.0.0" "platform-tools"
```

When several build tools packages are installed, the build uses the newest one that has all four tools.

## Build and Install the SDK

1. Set the two environment variables in the shell you build from.

    ```
    export ANDROID_NDK_HOME=<NDK folder>
    export ANDROID_HOME=<Android SDK folder>
    ```

2. Configure, build and install the SDK from the SDK source folder.

    ```
    cmake --preset android-arm64
    cmake --build out/build/android-arm64 --target install
    ```

    The build prints `Building the rexglue tool for the build machine` while it builds `rexglue` with the preset of the build machine, such as `linux-amd64`. The install writes the Android package to `out/install/android-arm64`.

### Package Layout

An Android package differs from the package of a desktop system in these folders:

| Folder | Content |
|---|---|
| `host/bin` | `rexglue` for the build machine, with the libraries it loads. The package has no `rexglue` for Android and no `bin` folder with the tool. Only an install of the Release configuration writes this folder. |
| `lib` | The SDK libraries and modules for Android. |
| `lib/cmake/rexglue` | The CMake package. It has `rexglue_android.cmake` with [`rexglue_add_android_apk`](reference/cmake.md#rexglue_add_android_apk), and the `android` folder with the manifest template and the Java source of the activity. |
| `share/java/SDL3` | The jar file with the Java classes of SDL3, which every APK includes. |

A project build runs `host/bin/rexglue` for codegen, so the package works only on a build machine of the system and processor that built it.

## Add the APK to the Project

An Android app loads the program as a shared library. The steps use the project `foobar` from [Getting Started](getting-started.md#create-a-project).

1. In `CMakeLists.txt`, build the program as a shared library when the build targets Android. Replace the `add_executable` lines with these:

    ```cmake
    if (ANDROID)
      add_library(foobar SHARED src/main.cpp)
    elseif (WIN32)
      add_executable(foobar WIN32 src/main.cpp)
    else ()
      add_executable(foobar src/main.cpp)
    endif ()
    ```

    `src/main.cpp` needs no change. On Android, `REX_TITLE_APP` and the other entry macros define the `SDL_main` function that the app calls.

2. After the `rexglue_setup_target(foobar)` line, add the APK target:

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

    `PACKAGE` is the Android package name of the app, and `LABEL` is the name that the device shows. See [`rexglue_add_android_apk`](reference/cmake.md#rexglue_add_android_apk) for every argument.

3. Configure the project for Android from the project folder. `rexglue init` writes no Android preset, so pass the settings on the command line. `rexglue_DIR` is the `lib/cmake/rexglue` folder of the Android package.

    ```
    cmake -S . -B out/build/android-arm64 -G "Ninja Multi-Config" \
      -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
      -Drexglue_DIR=<SDK folder>/out/install/android-arm64/lib/cmake/rexglue
    ```

4. Build the APK.

    ```
    cmake --build out/build/android-arm64 --config Debug --target foobar_android
    ```

    The build runs codegen, compiles the program and ends with `Packaging foobar_android.apk`. The APK is `out/build/android-arm64/foobar_android/Debug/foobar_android.apk`.

### Signing

The build signs every APK with a debug key.

- When `~/.android/debug.keystore` exists, the build signs with that key. The Android SDK tools create and use the same file.
- Otherwise the build creates a key in `rexglue_android/debug.keystore` under the build folder, and the configure prints `Android APKs are signed with a new debug key at` with the path.

The build has no option for a release key.

Every APK is debuggable. `adb shell run-as <package>` reads the private files of the app, and Android loads GPU debug layers, such as the Vulkan validation layer, into it.

## Install and Run

Connect the device with USB debugging on.

1. Install the APK.

    ```
    adb install -r out/build/android-arm64/foobar_android/Debug/foobar_android.apk
    ```

2. Copy the game files into the [files folder of the app](#files-on-the-device) and make them readable to the app. Files that `adb` copies belong to the shell user, and the app reads them only after the `chmod`.

    ```
    adb push <game folder> /storage/emulated/0/Android/data/com.example.foobar/files/game
    adb shell chmod -R 777 /storage/emulated/0/Android/data/com.example.foobar/files/game
    ```

3. Start the app with the game root, the folder of step 2.

    ```
    adb shell am start -n com.example.foobar/dev.rexglue.app.ReXActivity \
      --esa args --title.game_root=/storage/emulated/0/Android/data/com.example.foobar/files/game
    ```

    The app opens full screen in landscape.

The activity of every app is `dev.rexglue.app.ReXActivity`. The string array `args` of the start command holds the command line of the program. A comma separates two arguments, as in `--esa args --title.game_root=<folder>,--gpu.vsync=false`. Without `args` the program starts with an empty command line. The activity reads `args` once, when Android creates it.

### Files on the Device

The app keeps its files in its external files folder, the folder that Android assigns to the app on the shared storage of the device.

- The [app folder](filesystem/folders-and-storage.md#app-folder) is the folder named after the app inside it, such as `foobar`. The config file, the `logs` folder and the `user` folder are in the app folder by default.
- The temporary folder of the program is the cache folder of the app.

See [Settings](app/logging.md#settings) on the logging page for the name of the log file.

### File Dialogs

The file dialog of an app is the Android file picker. The app has no storage permission and opens only the documents that the user chooses in the picker. It keeps this access after a restart, until the document is moved or removed.

`IUISystem::ShowFileDialog` returns the content URI of each document, such as `content://com.android.externalstorage.documents/document/primary%3ADownload%2Fgame.iso`. These functions and settings accept a content URI:

- `rex::platform::GetHostFileInfo`, which returns the file name and size
- `rex::platform::ReadHostFile` and `rex::platform::WriteHostFile`
- `rex::memory::MappedMemory::Open`
- `IFileSystemFactory::OpenContainer` and `IFileSystemFactory::ReadPackageHeader`
- the game root, the update root and a VFS overlay, for a package or a disc image

`std::filesystem` and file streams cannot open a content URI, and the URI does not hold the file name. `rex::platform::IsContentURI` reports whether a path is one.

The dialog returns an error for the folder modes. A document that the app cannot read at offsets, such as a file of some cloud providers, does not open. Copy such a file to the device storage first.

A package that keeps its data in a separate `.data` folder, as Games on Demand packages do, does not open from the picker. Copy the package and its folder to the [files folder of the app](#files-on-the-device) and give the path of the package instead.

## Limits

- The log goes to the log file only. The SDK writes no log lines to logcat.
- The app runs in landscape only. It turns between the two landscape directions with the device.
- The command line comes from the start command only. An app started from the launcher of the device has an empty command line, so set the game root in `OnConfigure` or in the config file for such a start.
- The APK holds no game files.
- The build signs with a debug key only, and every APK is debuggable.
- After the SDK writes its crash report, the crash handler of Android runs and writes its own report.

## Troubleshooting

| Message | Fix |
|---|---|
| `Could not find a package configuration file provided by "rexglue"` | Pass `-Drexglue_DIR=<Android package>/lib/cmake/rexglue` at configure. |
| `The ReXGlue SDK package at ... has no rexglue tool at ...` | The SDK was installed without the Release configuration, or on another build machine. Build the `install` target of the SDK again on this machine. |
| `rexglue_add_android_apk: the build does not target Android` | Configure with the NDK toolchain file, or put the call inside `if (ANDROID)`. |
| `Unknown CMake command "rexglue_add_android_apk"` | The SDK package that CMake found is not an Android package. Set `rexglue_DIR` to the Android package. |
| `rexglue_add_android_apk: TARGET, PACKAGE and LABEL are required` | Pass all three arguments. |
| `rexglue_add_android_apk: SDL built no SDL3.jar. It needs a JDK and the Android SDK in ANDROID_HOME at configure time.` | Install the JDK, set `ANDROID_HOME` and configure the SDK again in an empty build folder. |
| `rexglue_add_android_apk: a JDK with javac, jar and keytool is required` | Install a JDK, version 17 or newer. A Java runtime alone lacks `javac`. |
| `rexglue_add_android_apk: ANDROID_HOME does not name the Android SDK folder` | Set the environment variable `ANDROID_HOME` to the Android SDK folder. |
| `rexglue_add_android_apk: ... android.jar is missing` | Install the platform that the message gives, such as `platforms;android-34`. |
| `rexglue_add_android_apk: no build tools with aapt2, d8, zipalign and apksigner in ...` | Install a build tools package, such as `build-tools;34.0.0`. |
| `rexglue_add_android_apk: zip is required` | Install `zip`. |
| `Unsupported Android architecture` | Configure with `-DANDROID_ABI=arm64-v8a`. |
