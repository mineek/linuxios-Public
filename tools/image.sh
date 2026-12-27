#!/bin/sh
# image.sh OUTDIR: build the Debian image with docker and save it as
# OUTDIR/rootfs.tar, with our own files in it as OUTDIR/update.tar. Needs a
# machine that runs arm64 containers; Linux will do.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"; out=$(cd "$1" && pwd)
docker build --platform linux/arm64 -t linuxios-rootfs "$here/rootfs"
id=$(docker create linuxios-rootfs)
trap 'docker rm "$id" >/dev/null' EXIT
rm -f "$out/rootfs.tar"
docker export "$id" -o "$out/rootfs.tar"
# For systems that were installed by an older version of the app.
docker run --rm --platform linux/arm64 linuxios-rootfs tar c --sort=name --mtime=@0 -C / usr/lib/linuxios usr/share/vulkan/icd.d/linuxios_icd.json \
    usr/share/applications/linuxios-3d.desktop usr/bin/box64 etc/box64.box64rc usr/lib/box64-x86_64-linux-gnu usr/share/doc/box64 > "$out/update.tar"
