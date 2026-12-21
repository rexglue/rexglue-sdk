#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 2 ]]; then
  echo "Usage: $0 <CMake build directory with Release built> <output directory>" >&2
  exit 2
fi
build_dir=$(cd "$1" && pwd)
mkdir -p "$2"
output_dir=$(cd "$2" && pwd)
work_dir=$(mktemp -d)
trap 'rm -rf -- "$work_dir"' EXIT
root="$work_dir/root"
prefix=/opt/rexglue
DESTDIR="$root" cmake --install "$build_dir" --config Release --prefix "$prefix"
sdk="$root$prefix"
test -x "$sdk/bin/rexglue"
test -f "$sdk/lib/cmake/rexglue/rexglueConfig.cmake"

version=$(sed -n 's/^#define REXGLUE_VERSION_STRING "\([^"]*\)"$/\1/p' "$sdk/include/rex/version.h")
dpkg --validate-version "$version" || { echo "Invalid Debian version: $version" >&2; exit 1; }
arch=$(dpkg --print-architecture)
case "$arch" in amd64|arm64) ;; *) echo "Unsupported architecture: $arch" >&2; exit 1;; esac

# Determine dependencies from every ELF executable and shared library in the SDK.
mkdir -p "$work_dir/debian" "$root/DEBIAN" "$root/usr/bin" "$root/usr/share/rexglue/cmake"
printf 'Source: rexglue-sdk\nSection: devel\nPriority: optional\nMaintainer: ReXGlue <maintainers@rexglue.org>\nStandards-Version: 4.7.0\n\nPackage: rexglue-sdk\nArchitecture: any\nDescription: ReXGlue SDK\n' > "$work_dir/debian/control"
elfs=()
while IFS= read -r -d '' path; do
  if file -b "$path" | grep -q '^ELF '; then elfs+=("$path"); fi
done < <(find "$sdk/bin" "$sdk/lib" -type f -print0)
(( ${#elfs[@]} > 0 )) || { echo 'No ELF files found in SDK.' >&2; exit 1; }
depends=$(cd "$work_dir" && dpkg-shlibdeps -O --ignore-missing-info -l"$sdk/lib" "${elfs[@]}")
depends=${depends#shlibs:Depends=}
# Vulkan is loaded dynamically, so it is not detected by dpkg-shlibdeps.
depends="${depends:+$depends, }libvulkan1"
size=$(du -sk "$root" | cut -f1)
cat > "$root/DEBIAN/control" <<EOF
Package: rexglue-sdk
Version: $version
Architecture: $arch
Maintainer: ReXGlue <maintainers@rexglue.org>
Section: devel
Priority: optional
Installed-Size: $size
Depends: $depends
Description: ReXGlue SDK
 Tools, libraries and headers for building ReXGlue projects.
EOF
ln -s /opt/rexglue/bin/rexglue "$root/usr/bin/rexglue"
printf 'include("/opt/rexglue/lib/cmake/rexglue/rexglueConfig.cmake")\n' > "$root/usr/share/rexglue/cmake/rexglueConfig.cmake"
printf 'include("/opt/rexglue/lib/cmake/rexglue/rexglueConfigVersion.cmake")\n' > "$root/usr/share/rexglue/cmake/rexglueConfigVersion.cmake"
package="$output_dir/rexglue-sdk-${version}-linux-${arch}.deb"
dpkg-deb --build --root-owner-group "$root" "$package"
printf '%s\n' "$package"
