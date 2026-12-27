# Debian 13 with a trimmed Plasma desktop. Exported as the app's root file
# system; every ELF in it is then precompiled by tools/elfpack.
FROM debian:trixie-slim AS base
ENV DEBIAN_FRONTEND=noninteractive
# slim images drop docs and translations of installed packages; keep the
# translations since the first-run wizard offers languages.
RUN rm -f /etc/dpkg/dpkg.cfg.d/docker
COPY dummy /dummy
RUN /dummy/make.sh && rm -r /dummy
RUN apt-get update && apt-get install -y --no-install-recommends \
    plasma-desktop plasma-workspace kwin-wayland xwayland systemsettings \
    konsole dolphin kate ark \
    plasma-discover packagekit polkitd polkit-kde-agent-1 pkexec \
    breeze breeze-icon-theme kde-config-gtk-style kio-extras kde-cli-tools xdg-desktop-portal-kde \
    pipewire pipewire-pulse wireplumber plasma-pa libspa-0.2-modules \
    qml6-module-org-kde-kirigami qml6-module-qtquick-controls qml6-module-qtquick-layouts \
    fonts-noto-core fonts-hack fonts-noto-color-emoji \
    dbus dbus-user-session dbus-x11 sudo locales tzdata ca-certificates curl wget nano less procps iproute2 iputils-ping \
    bash-completion man-db xdg-utils xdg-user-dirs file unzip openssh-client at-spi2-core \
    kde-spectacle gwenview kcalc firefox-esr \
    && apt-get clean

FROM base AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ make cmake pkg-config qt6-base-dev qt6-declarative-dev \
    libwayland-dev wayland-protocols libwayland-bin libxkbcommon-dev lld \
    libvulkan-dev libxcb1-dev libx11-dev vulkan-tools mesa-utils-bin
COPY src /src
RUN make -C /src DESTDIR=/out install && /src/icudata.sh /out && \
    install -D -t /out/usr/lib/linuxios/demo /usr/bin/vkcube "$(ls /usr/bin/glxgears.*-linux-gnu /usr/bin/glxgears | head -n 1)" && \
    { [ -f /out/usr/lib/linuxios/demo/glxgears ] || mv /out/usr/lib/linuxios/demo/glxgears.* /out/usr/lib/linuxios/demo/glxgears; }

# Runs x86_64 programs. The patch is for signed code, see signed_code.h in it.
FROM build AS box64
RUN apt-get install -y --no-install-recommends git ca-certificates python3 ninja-build \
    gcc-x86-64-linux-gnu libc6-dev-amd64-cross
COPY box64 /box64
RUN /box64/build.sh /out64

FROM base
COPY --from=build /out /
COPY --from=box64 /out64 /
COPY overlay /
# Made by tools/firefox.sh. Debian's own works as well, but needs far more
# address space than the iPad has.
COPY firefox /firefox
RUN [ ! -f /firefox/libxul.so ] || install -m 644 /firefox/libxul.so /usr/lib/firefox-esr/libxul.so; rm -r /firefox
ARG SOURCE_DATE
RUN /usr/lib/linuxios/finish-image && rm /usr/lib/linuxios/finish-image
