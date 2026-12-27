#!/bin/sh
# mkrootfs.sh OUTDIR HOSTBUILD
# Imports the Debian image as a fakefs in OUTDIR/root, precompiles its code into
# OUTDIR/packs* and packs it into OUTDIR/debian.lxar. HOSTBUILD is the meson
# build directory of runtime/ for this Mac. Builds the image with docker, unless
# HAVE_IMAGE is set and OUTDIR already has the files that image.sh makes.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"; out=$(cd "$1" && pwd); host=$2
[ -n "$HAVE_IMAGE" ] || "$here/tools/image.sh" "$out"
rm -rf "$out/root"
"$host/tools/fakefsify" "$out/rootfs.tar" "$out/root"
rm "$out/rootfs.tar"
: > "$out/root/data/etc/resolv.conf"
sqlite3 "$out/root/meta.db" 'pragma wal_checkpoint(truncate); pragma journal_mode=delete; vacuum;' >/dev/null
rm -f "$out/root"/meta.db-*
"$here/tools/repack.sh" "$out"
cc -O2 -Wall -o "$out/mkarchive" "$here/tools/mkarchive.c" "$here/app/Archive.c" -lcompression
"$out/mkarchive" "$out/root" "$out/debian.lxar"
