#!/bin/sh
# runtime.sh host|iphoneos|iphonesimulator: build runtime/ into build/PLATFORM.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); p=$1; dir=$here/build/$p
PATH=$PATH:/opt/homebrew/bin:/usr/local/bin
unset SDKROOT IPHONEOS_DEPLOYMENT_TARGET LIBRARY_SEARCH_PATHS
if [ ! -f "$dir/build.ninja" ]; then
    mkdir -p "$dir"
    if [ "$p" = host ]; then
        meson setup "$dir" "$here/runtime" -Dbuildtype=release
    else
        target=arm64-apple-ios16.0
        [ "$p" = iphoneos ] || target=$target-simulator
        cat > "$dir/cross.txt" <<X
[binaries]
c = ['xcrun', '--sdk', '$p', 'clang', '-target', '$target', '-isysroot', '$(xcrun --sdk "$p" --show-sdk-path)']
ar = 'ar'
strip = 'strip'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
needs_exe_wrapper = true
X
        meson setup "$dir" "$here/runtime" --cross-file "$dir/cross.txt" -Dbuildtype=release -Dvdso_required=true
    fi
fi
if [ "$p" = host ]; then ninja -C "$dir"; else ninja -C "$dir" libish.a libish_emu.a libfakefs.a; fi
