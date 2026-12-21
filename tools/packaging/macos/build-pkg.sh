#!/bin/bash
set -euo pipefail

if [[ $# -ne 2 ]]; then
  echo "Usage: $0 <CMake build directory with Release built> <output directory>" >&2
  exit 2
fi

build_dir=$1
output_dir=$2
work_dir=$(mktemp -d "${TMPDIR:-/tmp}/rexglue-pkg.XXXXXXXX")
trap 'rm -rf -- "$work_dir"' EXIT

prefix=/usr/local/rexglue
root="$work_dir/root"
DESTDIR="$root" cmake --install "$build_dir" --config Release --prefix "$prefix"
sdk="$root$prefix"

if [[ ! -x "$sdk/bin/rexglue" || ! -f "$sdk/lib/cmake/rexglue/rexglueConfig.cmake" ||
      ! -f "$sdk/lib/libvulkan.1.dylib" || ! -f "$sdk/lib/libMoltenVK.dylib" ||
      ! -f "$sdk/share/vulkan/icd.d/MoltenVK_icd.json" ]]; then
  echo "The staged Release SDK is missing the CLI, CMake exports, or Vulkan runtime." >&2
  exit 1
fi

version_header="$sdk/include/rex/version.h"
version=$(sed -n 's/^#define REXGLUE_VERSION_NUMERIC "\([0-9.]*\)"$/\1/p' "$version_header")
release=$(sed -n 's/^#define REXGLUE_VERSION_STRING "\([A-Za-z0-9._+-]*\)"$/\1/p' "$version_header")
if [[ -z "$version" || -z "$release" ]]; then
  echo "Could not read the release version from $version_header." >&2
  exit 1
fi
architectures=$(/usr/bin/lipo -archs "$sdk/bin/rexglue")
host_architectures=${architectures// /,}
package_architectures=${architectures// /-}
package_name="rexglue-sdk-$release-mac-$package_architectures.pkg"

mkdir -p "$root/private/etc/paths.d" "$work_dir/resources"
printf '%s\n' "$prefix/bin" > "$root/private/etc/paths.d/rexglue"

cp "$sdk/licenses/LICENSE" "$work_dir/resources/License.txt"
cat > "$work_dir/resources/Welcome.html" <<HTML
<!doctype html>
<html lang="en">
<meta charset="utf-8">
<h1>RexGlue SDK</h1>
<p>Install RexGlue $release, including the command-line tool, CMake package, headers, and libraries.</p>
<p>The SDK will be installed at <code>$prefix</code>.</p>
</html>
HTML
cat > "$work_dir/resources/Conclusion.html" <<'HTML'
<!doctype html>
<html lang="en">
<meta charset="utf-8">
<h1>RexGlue is installed</h1>
<p>Open a new Terminal window and run <code>rexglue --help</code>.</p>
<p>Building projects also requires Xcode, CMake, and Ninja.</p>
</html>
HTML
cat > "$work_dir/Distribution.xml" <<XML
<?xml version="1.0" encoding="UTF-8"?>
<installer-gui-script minSpecVersion="2">
  <title>RexGlue SDK</title>
  <options customize="never" hostArchitectures="$host_architectures"/>
  <domains enable_anywhere="false" enable_currentUserHome="false" enable_localSystem="true"/>
  <welcome file="Welcome.html"/>
  <license file="License.txt"/>
  <conclusion file="Conclusion.html"/>
  <choices-outline>
    <line choice="sdk"/>
  </choices-outline>
  <choice id="sdk" visible="false">
    <pkg-ref id="org.rexglue.sdk"/>
  </choice>
  <pkg-ref id="org.rexglue.sdk" version="$version">sdk.pkg</pkg-ref>
</installer-gui-script>
XML

/usr/bin/pkgbuild --root "$root" --install-location / --identifier org.rexglue.sdk \
  --version "$version" "$work_dir/sdk.pkg"
/usr/bin/productbuild --distribution "$work_dir/Distribution.xml" \
  --resources "$work_dir/resources" --package-path "$work_dir" "$work_dir/$package_name"
mkdir -p "$output_dir"
mv "$work_dir/$package_name" "$output_dir/$package_name"
printf '%s\n' "$output_dir/$package_name"
