# Linuxios

Debian 13 with the KDE Plasma desktop as an iOS app, for stock iPhones and
iPads without JIT. Open it, answer a short setup wizard, and use the desktop.

<p>
<img src="docs/setup.jpg" height="380" alt="The setup wizard">
<img src="docs/desktop.jpg" height="380" alt="The desktop with the file manager">
<img src="docs/firefox.jpg" height="380" alt="Firefox">
</p>
<p>
<img src="docs/minecraft.jpg" width="49%" alt="Minecraft 1.12.2">
<img src="docs/supertuxkart.jpg" width="49%" alt="SuperTuxKart">
</p>

(Screenshots of the same system running in the test program on a Mac, at the size
of an iPhone's screen.)

> [!IMPORTANT]
> **This project is vibe coded**: an AI wrote it. I made it for my own use only, and
> share it because others may find it useful or cool. I do not give any support,
> and I do not accept pull requests, issues or feature requests. Use it at your
> own risk.

## Download

The ipa is on the [releases page](https://github.com/mineek/linuxios-Public/releases);
see [Install](#install). The source of each release is in the same place. Those
builds have Debian's own Firefox library (see [Build](#build)), so tabs can crash
more easily than in one you build yourself.

## Why it is fast

iPhones and Debian/arm64 use the same instruction set. So the app does not
emulate the programs in its image: at build time `tools/elfpack` rewrites the few
instructions that cannot run in an iOS app (system calls, the thread pointer,
x18, ...) in every program and library, and puts the result in signed dylibs.
The app maps that code directly into the Linux processes. KDE, Firefox, apt and
Python run as native code.

Programs you install later are not in the app's signature. Give the app the
certificate it was signed with (see below) and it does the same to them on the
device: the first start of a program rewrites and signs it, which takes a
fraction of a second, and it runs natively from then on (`runtime/native/late.h`).
Without the certificate they are interpreted, but the libraries they use from the
image (Qt, GTK, libc, ...) are native. The packages in the image are on hold in
apt; they are updated by building a new version of the app.

PC programs (x86_64) run too, through [box64](https://github.com/ptitSeb/box64):
start them like any other. The ARM code it makes is signed on the device in small
batches, so this needs the certificate as well. OpenGL and Vulkan go to the GPU.
Unity games work. Not possible are 32-bit programs and those with fixed addresses
(not position independent): iOS has no memory below 4 GB.

Programs with a JIT, such as Java, run too: the code they make starts out
interpreted, and what runs often is signed in batches and runs natively
(`runtime/native/jit.h`). Minecraft 1.12.2 runs at 40 to 60 FPS on an iPhone
17 Pro Max.

Always interpreted: programs that are not position independent, and files that
changed less than a minute ago.

## Build

Needs a Mac with Xcode, Docker, and `brew install meson ninja lld libarchive`.

    tools/firefox.sh         # once, over an hour; optional, see below
    tools/gpu/build.sh iphoneos   # done by the next one if needed; see tools/gpu/README.md
    tools/build.sh ipa       # build/Linuxios.ipa
    tools/build.sh simulator

`tools/firefox.sh` rebuilds Firefox's main library without its JIT and
WebAssembly sandboxes, which reserve gigabytes of address space per process. With
Debian's own library tabs can crash on a device.

3D programs use Vulkan, or OpenGL 4.6 on top of it (Mesa's Zink). The guest's
Vulkan driver (`rootfs/src/vulkan`) hands every call to the app
(`runtime/gpu`), where Mesa's KosmicKrisp carries it out with Metal. A
program's frames go to the screen without passing through the desktop
(`runtime/gpu/layers.h`).

After changing `rootfs/`, run `tools/mkrootfs.sh build/system build/host`.

## Install

Install the ipa with a tool that signs it with your Apple ID, such as
Sideloadly or AltStore. It must also sign `Frameworks/*.dylib`, since that is the
precompiled code. If iOS refuses it, the app says so at startup and falls back to
interpreting everything, which is slow.

To run programs you install at full speed, put the `.p12` file of the same
certificate in the app's folder in Files, or share it to the app, and enter its
password. The app keeps it in the device's keychain and deletes it from the folder.

The app needs about 4 GB of free space and iOS 16. The entitlements
`increased-memory-limit` and `extended-virtual-addressing` are used if your account
can have them, and not required.

Installing a new version keeps your files, but also the old system image. To get
the new one, delete the app first; that deletes your files too.

## Use

- One finger is touch, two fingers scroll, a two-finger tap is a right click.
- The keyboard appears when a text field has focus; a three-finger tap toggles it.
- Hardware keyboards and mice work.
- Allow the location request to keep Linux running in the background. The location
  itself is not used.
- `linuxios.log` in the Files app says what went wrong, if something did.

## Limits

- The GPU needs iOS 26 and an A14 or newer; elsewhere, and in the simulator,
  3D programs draw with the CPU. The desktop itself always does.
- There is no systemd, no containers and no Flatpak.
- Browsers run JavaScript without JIT and have no WebAssembly. Firefox's own
  sandbox is off; iOS's sandbox still surrounds the whole app.
- All programs together share one app's memory and address space. On devices with
  3 GB (iPad 7) the desktop fits; Firefox does not.

## Licence

`runtime/` is based on [LinuxRunner](https://github.com/mxhm11cr/LinuxRunner), which
is based on [iSH](https://github.com/ish-app/ish). Both are under the GPL version 3,
and so is this project; see `runtime/LICENSE.md` and `runtime/THIRD_PARTY_NOTICES.md`.
The programs in the image have their own licences, in `/usr/share/doc` inside it.
If you give the app to someone else, you have to offer them the source as well.
