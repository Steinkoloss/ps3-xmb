#!/bin/sh
# Pack a built tree and its imported data into ps3-xmb-installer.run: one file that installs the wallpaper.
#   native/package/make-installer.sh BUILD_DIR DATA_DIR OUTPUT.run
# Build on the oldest Qt and glibc you want to support (CI: Ubuntu 26.04, Qt 6.10); the plugin
# runs on that Qt version or newer.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$(cd "$1" && pwd) data=$(cd "$2" && pwd) output=$3
[ -f "$data/cpu/renderer-image.bin" ] || { echo "make-installer.sh: no renderer data in $data" >&2; exit 1; }
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
cp -r "$build/qml/PS3Xmb" "$stage/module"
cp -r "$root/native/plasma/package" "$stage/package"
cp -r "$data" "$stage/data"
cp "$root/native/plasma/setup.sh" "$root/LICENSE" "$stage/"
qt_version() {   # from the real file name of libQt6Core.so.6 (libQt6Core.so.6.9.1)
    lib=$(ldconfig -p 2>/dev/null | awk '/libQt6Core\.so\.6 /{print $NF; exit}')
    [ -n "$lib" ] && basename "$(readlink -f "$lib")" | sed -n 's/^libQt6Core\.so\.//p'
}
qt=$(qt_version)
[ -n "$qt" ] || { echo "make-installer.sh: cannot find libQt6Core" >&2; exit 1; }
{
    sed "s/@QT_VERSION@/$qt/" "$root/native/package/installer-header.sh"
    tar -C "$stage" -czf - .
} > "$output"
chmod +x "$output"
echo "$output (built against Qt $qt, $(du -h "$output" | cut -f1))"
