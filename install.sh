#!/bin/sh
# Build and install the PS3 XMB wallpaper for KDE Plasma 6 from this source checkout.
# (Prefer the prebuilt ps3-xmb-installer.run from the releases page: download, run.)
#
#   ./install.sh                           build and install (imports data into build/data-imported
#                                          on first run if missing)
#   ./install.sh /path/to/PS3UPDAT.PUP     import data from a local update file
set -e
root=$(cd "$(dirname "$0")" && pwd)
build=$root/build/release
data=$root/build/data-imported
command -v cmake >/dev/null 2>&1 || { echo "install.sh: cmake is missing (see README.md)" >&2; exit 1; }
if [ -n "$1" ] || [ ! -f "$data/cpu/renderer-image.bin" ]; then
    command -v python3 >/dev/null 2>&1 || { echo "install.sh: python3 is required" >&2; exit 1; }
    python3 "$root/native/tools/import_data.py" "$@" --output "$data"
fi
echo "Building..."
generator=
command -v ninja >/dev/null 2>&1 && generator="-G Ninja"
# shellcheck disable=SC2086
cmake -S "$root/native" -B "$build" $generator -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$build" --parallel --target moyou-qml moyou-preview
exec sh "$root/native/plasma/setup.sh" "$build/qml/PS3Xmb" "$root/native/plasma/package" "$data"
