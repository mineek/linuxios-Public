#!/bin/sh
# build.sh macosx|iphoneos: build the host's Vulkan driver into build/gpu.
# Needs Homebrew's meson, ninja, llvm, libclc, spirv-llvm-translator,
# spirv-tools, bison and pkgconf.
set -e
here=$(cd "$(dirname "$0")" && pwd); out=$here/../../build/gpu; platform=$1
commit=83f308a58e9c16c5730690944be77f639149bb1d
mkdir -p "$out"; out=$(cd "$out" && pwd); src=$out/mesa
[ "$platform" = macosx ] || [ "$platform" = iphoneos ] || { echo "usage: $0 macosx|iphoneos"; exit 2; }
brew=$(brew --prefix)
[ -d "$out/venv" ] || { python3 -m venv "$out/venv"; "$out/venv/bin/pip" -q install mako pyyaml packaging; }
export PATH=$out/venv/bin:$out/mac/bin:$brew/opt/llvm/bin:$brew/opt/bison/bin:$PATH
export PKG_CONFIG_PATH=$brew/opt/llvm/lib/pkgconfig:$brew/opt/libclc/share/pkgconfig
if [ ! -f "$src/.patched" ]; then
    rm -rf "$src"; git init -q "$src"
    git -C "$src" fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git $commit
    git -C "$src" checkout -q FETCH_HEAD
    for p in ios transform-feedback transform-feedback-fs-link rgb32-texel-buffers pause-in-background reset-command-allocators quads-without-geometry-shader fit-image-views; do git -C "$src" apply -3 "$here/patches/kosmickrisp-$p.patch"; done
    git -C "$src" apply -3 "$here/patches/linuxios.patch"
    touch "$src/.patched"
fi
common="-Dbuildtype=release -Dvulkan-drivers=kosmickrisp -Dgallium-drivers= -Dplatforms= -Dopengl=false -Dglx=disabled -Degl=disabled
    -Dgles1=disabled -Dgles2=disabled -Dzstd=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled
    -Dshader-cache=enabled -Dvulkan-layers= -Dtools= -Dbuild-tests=false"
lib=src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib
# The Mac build also makes the shader compilers that the iOS build uses.
if [ ! -f "$out/mac/bin/mesa_clc" ] || [ "$platform" = macosx ]; then
    [ -f "$out/build-mac/build.ninja" ] || meson setup "$out/build-mac" "$src" $common --prefix "$out/mac" \
        -Dllvm=enabled -Dshared-llvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true
    ninja -C "$out/build-mac" install
    mkdir -p "$out/macosx"; cp "$out/build-mac/$lib" "$out/macosx/"
fi
[ "$platform" = iphoneos ] || exit 0
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
flags="'-target', 'arm64-apple-ios16.0', '-isysroot', '$sdk', '-Wno-unguarded-availability-new', '-Wno-unguarded-availability'"
frameworks="'-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'CoreGraphics', '-framework', 'IOSurface', '-framework', 'Foundation'"
{
    echo '[binaries]'
    for t in c:clang cpp:clang++ objc:clang objcpp:clang++ ar:ar strip:strip; do echo "${t%:*} = ['xcrun', '--sdk', 'iphoneos', '${t#*:}']"; done
    echo "pkg-config = 'false'"
    echo '[built-in options]'
    for l in c cpp objc objcpp; do echo "${l}_args = [$flags]"; echo "${l}_link_args = [$flags, $frameworks]"; done
    echo '[properties]'; echo 'needs_exe_wrapper = true'
    echo '[host_machine]'
    printf "system = 'darwin'\nsubsystem = 'ios'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n"
} > "$out/iphoneos.txt"
[ -f "$out/build-iphoneos/build.ninja" ] || meson setup "$out/build-iphoneos" "$src" --cross-file "$out/iphoneos.txt" $common \
    -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system -Dspirv-tools=disabled
ninja -C "$out/build-iphoneos" "$lib"
mkdir -p "$out/iphoneos"; cp "$out/build-iphoneos/$lib" "$out/iphoneos/"
strip -x "$out/iphoneos/$(basename "$lib")"
