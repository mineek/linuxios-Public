#!/bin/sh
# firefox.sh: build rootfs/firefox/libxul.so (see rootfs/firefox/build.sh). Takes
# over an hour, 8 GB of memory for Docker and 15 GB of disk. Repeat when the
# version of firefox-esr in the image changes; the versions have to match.
set -e
cd "$(dirname "$0")/.."
docker build --platform linux/arm64 -t linuxios-rootfs --target base rootfs
docker run --name linuxios-firefox --platform linux/arm64 -e DEBIAN_FRONTEND=noninteractive -v "$PWD/rootfs/firefox/build.sh:/build.sh:ro" linuxios-rootfs sh -ec '
    sed -i "s/^Types: deb$/Types: deb deb-src/" /etc/apt/sources.list.d/debian.sources
    apt-get update; apt-get install -y dpkg-dev; cd /root
    version=$(dpkg-query -W -f "\${Version}" firefox-esr)
    apt-get source "firefox-esr=$version"; apt-get build-dep -y "firefox-esr=$version"
    cd firefox-esr-*/; sh /build.sh'
docker cp linuxios-firefox:/root/libxul.so rootfs/firefox/libxul.so
docker rm linuxios-firefox
