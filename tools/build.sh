#!/bin/sh
# build.sh [simulator|ipa]: build everything. The ipa is signed ad hoc; the
# tool that installs it on a device has to sign it, including Frameworks/.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); cd "$here"; what=${1:-ipa}
tools/runtime.sh host
[ -f build/system/debian.lxar ] || tools/mkrootfs.sh build/system build/host
if [ "$what" = simulator ]; then
    xcodebuild -project Linuxios.xcodeproj -scheme Linuxios -sdk iphonesimulator -configuration Release -derivedDataPath build/xcode build -quiet
    echo "build/xcode/Build/Products/Release-iphonesimulator/Linuxios.app"
else
    [ -f build/gpu/iphoneos/libvulkan_kosmickrisp.dylib ] || tools/gpu/build.sh iphoneos
    xcodebuild -project Linuxios.xcodeproj -scheme Linuxios -sdk iphoneos -configuration Release -derivedDataPath build/xcode \
        CODE_SIGNING_ALLOWED=NO CODE_SIGN_ENTITLEMENTS= DEVELOPMENT_TEAM= build -quiet
    rm -rf build/ipa build/Linuxios.ipa; mkdir -p build/ipa/Payload
    cp -Rc build/xcode/Build/Products/Release-iphoneos/Linuxios.app build/ipa/Payload/
    app=build/ipa/Payload/Linuxios.app
    codesign -f -s - --timestamp=none "$app"/Frameworks/*.dylib
    codesign -f -s - --timestamp=none --entitlements app/linuxios.entitlements --generate-entitlement-der "$app"
    codesign --verify --deep --strict "$app"
    (cd build/ipa && zip -qr -1 ../Linuxios.ipa Payload)
    rm -rf build/ipa
    ls -lh build/Linuxios.ipa
fi
