#!/bin/sh
# mkpack.sh BINDIR OUTDIR SDK MINVERSION: wrap every packN.bin in a Mach-O
# dylib, so that iOS accepts pages of it as executable code once it is signed.
set -eu
bin=$1 dir=$2 sdk=$3 min=$4
mkdir -p "$dir"
for b in "$bin"/pack*.bin; do
    name=$(basename "$b" .bin)
    printf '.section __TEXT,__guest,regular,pure_instructions\n.p2align 14\n.incbin "%s"\n' "$b" > "$dir/$name.S"
    case $sdk in
        macosx) target=arm64-apple-macos$min ;;
        iphonesimulator) target=arm64-apple-ios$min-simulator ;;
        *) target=arm64-apple-ios$min ;;
    esac
    xcrun --sdk "$sdk" clang -target "$target" -dynamiclib \
        -install_name "@rpath/$name.dylib" "$dir/$name.S" -o "$dir/$name.dylib"
    codesign -f -s - "$dir/$name.dylib" 2>/dev/null
    rm "$dir/$name.S"
done
cp "$bin/native.idx" "$dir/"
