#!/bin/sh
# SweetBaseband, CommCenter's way to the modem. In WSL:
#   sh tools/ios/build-baseband.sh OUTDIR      (OUTDIR absolute)
set -e
D=${D:-$(dirname "$0")}
SDK=${SDK:-$HOME/theos-sdks/iPhoneOS16.5.sdk}
clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fblocks -fvisibility=hidden -fuse-ld=lld \
    -Wl,-adhoc_codesign -dynamiclib -install_name /private/var/sweet-SweetBaseband.dylib \
    -o "$1/SweetBaseband.dylib" "$D/SweetBaseband.c" -framework IOKit -framework CoreFoundation -lPCITransport -lBBUpdaterDynamic -lBasebandCapabilities \
    -F"$SDK/System/Library/PrivateFrameworks" -framework ApplePDPHelper
