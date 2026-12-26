#!/bin/bash
# Builds the Arch package for the GitHub release from the checked-out commit, then installs it and
# loads the QML module. Run as root in a clean Arch system (release.yml uses archlinux:base-devel):
# the package records the build machine's paths and installed packages.
# Usage: packaging/arch-package.sh VERSION OUTPUT_DIRECTORY [DATA_DIRECTORY]
set -euo pipefail
version=$1
output=$(realpath "$2")
data_arg=${3:-}
cd "$(dirname "$0")/.."
package=ps3-xmb-$version-1-x86_64.pkg.tar.zst
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# The PKGBUILD pins GitHub's archive of the previous tag. makepkg takes this file instead of
# downloading one, so the package is always built from this commit.
source=ps3-xmb-$version.tar.gz
git -c safe.directory="$PWD" archive --prefix="ps3-xmb-$version/" -o "$work/$source" HEAD
sum=$(sha256sum "$work/$source" | cut -d' ' -f1)
cp packaging/aur/PKGBUILD packaging/aur/ps3-xmb.install "$work"
sed -i "s/^pkgver=.*/pkgver=$version/; s/^pkgrel=.*/pkgrel=1/; s/^sha256sums=.*/sha256sums=('$sum')/" "$work/PKGBUILD"

extra_env=()
if [ -n "$data_arg" ]; then
    cp -r "$(realpath "$data_arg")" "$work/bundled-data"
    extra_env=(PS3_XMB_DATA="$work/bundled-data")
fi

# makepkg refuses to run as root. --nodeps: Plasma is needed to run the wallpaper, not to build it.
id builder &>/dev/null || useradd -m builder
chown -R builder "$work"
packager=$(sed -n 's/^# Maintainer: //p' "$work/PKGBUILD")
runuser -u builder -- env -C "$work" PACKAGER="$packager" "${extra_env[@]}" makepkg --nodeps --noconfirm

pacman -U --print "$work/$package" >/dev/null   # fails if a dependency doesn't exist
pacman -Udd --noconfirm "$work/$package"
test -f /usr/share/ps3-xmb/cpu/renderer-image.bin # fails if the bundled data is missing
cat >"$work/load.qml" <<'QML'
import QtQuick
import PS3Xmb
Item {
    XmbBackground {}
    Component.onCompleted: Qt.exit(0)
}
QML
QT_QPA_PLATFORM=offscreen timeout 60 /usr/lib/qt6/bin/qml "$work/load.qml"

cp "$work/$package" "$output/"
echo "$package: built, installed and loaded"
