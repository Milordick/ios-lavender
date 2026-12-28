#!/bin/sh
# sweet-bluetool, BlueTool's stand-in. In WSL: sh tools/ios/build-bluetool.sh OUTDIR
set -e
D=${D:-$(dirname "$0")}
SDK=${SDK:-$HOME/theos-sdks/iPhoneOS16.5.sdk}
clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fblocks -fuse-ld=lld -Wl,-adhoc_codesign \
    -o "$1/bluetool" "$D/bluetool.c" -framework IOKit -framework CoreFoundation
