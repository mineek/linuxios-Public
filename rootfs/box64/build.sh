#!/bin/sh
# build.sh DESTDIR: box64 with our patch, and the PC libraries it comes with
set -e
here=$(cd "$(dirname "$0")" && pwd)
commit=87c8784
git clone -q --filter=blob:none https://github.com/ptitSeb/box64.git /tmp/box64
cd /tmp/box64
git checkout -q $commit
git apply "$here/signed-code.patch"
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release -DARM64=ON -DARM_DYNAREC=ON -DSIGNED_CODE=ON -DBOX32=OFF -DNOLOADADDR=ON -DNOGIT=ON \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_EXE_LINKER_FLAGS='-pie -Wl,--build-id' > /dev/null
ninja -C build
strip build/box64
install -D build/box64 "$1/usr/bin/box64"
install -D -m 644 system/box64.box64rc "$1/etc/box64.box64rc"
install -d "$1/usr/lib/box64-x86_64-linux-gnu"
install -m 644 x64lib/libstdc++.so.6 x64lib/libgcc_s.so.1 x64lib/libunwind.so.8 x64lib/libpng12.so.0 "$1/usr/lib/box64-x86_64-linux-gnu"
install -D -m 644 LICENSE "$1/usr/share/doc/box64/LICENSE"
"$here/unity.sh" "$1/usr/lib/box64-x86_64-linux-gnu/unity-player"
chmod 644 "$1/usr/lib/box64-x86_64-linux-gnu/unity-player"
