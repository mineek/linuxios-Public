#!/bin/sh
# Empty stand-ins for hard dependencies that are large and of no use here:
# Discover pulls in Chromium (QtWebEngine) for a login page, and Plasma pulls
# in a crash reporter with a debugger.
set -e
make() {
    d=$(mktemp -d)
    mkdir -p "$d/DEBIAN" "$d/usr/share/doc/$1"
    printf 'Package: %s\nVersion: %s\nArchitecture: arm64\nMaintainer: linuxios <root@localhost>\nDescription: placeholder for %s\n' "$1" "$2" "$1" > "$d/DEBIAN/control"
    echo "Placeholder package, see rootfs/dummy/make.sh in the linuxios sources." > "$d/usr/share/doc/$1/README"
    [ -z "$3" ] || { mkdir -p "$d$3"; cp "$4"/* "$d$3/"; }
    dpkg-deb --root-owner-group -b "$d" "/tmp/$1.deb"
}
make drkonqi 6.3.6-99
make qml6-module-qtwebview 6.8.2-99 /usr/lib/aarch64-linux-gnu/qt6/qml/QtWebView "$(dirname "$0")/QtWebView"
dpkg -i /tmp/drkonqi.deb /tmp/qml6-module-qtwebview.deb
rm /tmp/*.deb
