#!/bin/sh
# Xcode build phase: put the system image and the signed packs in the app.
set -e
sys=$SRCROOT/build/system; packs=$sys/packs-$PLATFORM_NAME
app=$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH; fw=$TARGET_BUILD_DIR/$FRAMEWORKS_FOLDER_PATH
if [ ! -f "$sys/debian.lxar" ] || [ ! -d "$packs" ]; then echo "error: run tools/build.sh first; it makes the Debian image"; exit 1; fi
mkdir -p "$fw"
for f in "$sys/debian.lxar" "$sys/update.tar" "$packs/native.idx"; do [ "$app/$(basename "$f")" -nt "$f" ] || cp -c "$f" "$app/"; done
gpu=$SRCROOT/build/gpu/$PLATFORM_NAME/libvulkan_kosmickrisp.dylib   # not for the simulator, which lacks Metal 4
[ -f "$gpu" ] || gpu=
for p in "$packs"/pack*.dylib $gpu; do
    to=$fw/$(basename "$p")
    [ "$to" -nt "$p" ] && continue
    cp -c "$p" "$to"
    codesign -f -s "${EXPANDED_CODE_SIGN_IDENTITY:--}" --timestamp=none "$to"
done
