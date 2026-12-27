# The GPU

`build.sh` builds KosmicKrisp, Mesa's Vulkan driver on top of Metal 4, for the
Mac and for iOS. It becomes `Frameworks/libvulkan_kosmickrisp.dylib` in the app.
Without it, or on a device without Metal 4, Linux draws with the CPU.

`patches/kosmickrisp-*.patch` come from
[LinuxRunner](https://github.com/mxhm11cr/LinuxRunner) (`scripts/gpu`);
`patches/linuxios.patch` adds what our swapchains need, and
`patches/kosmickrisp-pause-in-background.patch` holds back GPU work while the
app is in the background, where iOS would fail it.

`genvk.py` makes the two ends of the guest's driver from Mesa's copy of the
Vulkan registry; run it again after changing the Mesa version.
