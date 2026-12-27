#!/bin/sh
# Runs in a debian:trixie container with the firefox-esr source package unpacked
# in the current directory and its build dependencies installed. Builds the same
# libxul.so as Debian's, except that the libraries Firefox normally confines
# with WebAssembly are compiled directly: every such sandbox wants 8 GB of
# address space at a multiple of 8 GB, and an iOS app has a few GB in all. It
# also has no JIT, which cannot work on iOS and reserves 2 GB in each process.
set -e
sed -i 's/^%if DIST == bullseye || DEB_HOST_ARCH_ENDIAN == big$/%if 1/' debian/browser.mozconfig.in
grep -q '^%if 1$' debian/browser.mozconfig.in
grep -q 'disable-debug-symbols # linuxios' debian/browser.mozconfig.in ||
    echo 'ac_add_options --disable-debug-symbols # linuxios' >> debian/browser.mozconfig.in
grep -q '^ac_add_options --disable-jit' debian/browser.mozconfig.in || echo 'ac_add_options --disable-jit' >> debian/browser.mozconfig.in
# Rust link-time optimisation takes more memory than Docker usually has.
export DEBIAN_RUST_LTO=-Clto=off
export DEB_BUILD_OPTIONS="nocheck noautodbgsym parallel=${JOBS:-4}"
debian/rules stamps/build-browser
strip -o /root/libxul.so build-browser/dist/bin/libxul.so
