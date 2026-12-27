#!/bin/sh
# repack.sh OUTDIR: precompile OUTDIR/root again, for every platform.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); out=$(cd "$1" && pwd)
rm -rf "$out/bin" "$out"/packs*; mkdir -p "$out/bin"
cc -O2 -Wall -o "$out/elfpack" "$here/tools/elfpack/elfpack.c"
find "$out/root/data" -type f -size +3k > "$out/files.txt"
"$out/elfpack" --fix-align "$out/bin" < "$out/files.txt"
for p in ${PLATFORMS:-macosx:14.0 iphoneos:16.0 iphonesimulator:16.0}; do
    sdk=${p%:*}
    [ "$sdk" = macosx ] && dir=$out/packs || dir=$out/packs-$sdk
    "$here/tools/elfpack/mkpack.sh" "$out/bin" "$dir" "$sdk" "${p#*:}" 2>&1 | grep -v "branch island" || true
done
rm -rf "$out/bin"
