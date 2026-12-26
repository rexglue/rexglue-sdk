# Native SDK installers

Build the SDK in Release configuration before running these commands. They stage an SDK without
registering it on the build machine. The installers are unsigned.

On Ubuntu or another Debian-based Linux system, install `dpkg-dev`, `file`, and `binutils`, then run:

```sh
bash tools/packaging/linux/build-deb.sh out/build/linux-amd64 out/install
sudo apt install ./out/install/rexglue-sdk-*-linux-amd64.deb
```

Use the `linux-arm64` build directory and package on ARM64. The package is built for the system
and architecture it is built on, and its dependencies are derived from that build. It installs the
SDK in `/opt/rexglue`, exposes `rexglue` in `/usr/bin`, and supplies a CMake discovery file in
`/usr/share/rexglue/cmake`. The package requires a Vulkan driver in addition to the Vulkan loader.
Remove it with `sudo apt remove rexglue-sdk`.

On 64-bit Windows, install NSIS and run in PowerShell:

```powershell
./tools/packaging/windows/build-installer.ps1 out/build/win-amd64 out/install
```

The installer installs for the current user under `%LOCALAPPDATA%\Programs\ReXGlue`. It adds the
SDK's `bin` directory to the user's PATH and registers the SDK with CMake. A new terminal picks up
the PATH change. Uninstall through Windows Settings or run `Uninstall.exe` in the SDK directory.

The reusable release workflow builds and tests these installers on the corresponding GitHub-hosted
Linux and Windows runners and uploads them alongside the existing ZIP artifacts. Run the release
workflow with **Actions → Release rexglue-sdk → Run workflow** to test a branch without a tag.
