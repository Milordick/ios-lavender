#!/bin/sh
# Stand-ins for Apple programs: sweet-bluetool (BlueTool), sweet-gpsd (gpsd); sweet-sensord (the sensors). In WSL: sh tools/ios/build-daemons.sh OUTDIR
set -e
D=${D:-$(dirname "$0")}
SDK=${SDK:-$HOME/theos-sdks/iPhoneOS16.5.sdk}
for n in bluetool gpsd sensord; do
	clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fblocks -fuse-ld=lld -Wl,-adhoc_codesign \
	    -o "$1/$n" "$D/$n.c" -framework IOKit -framework CoreFoundation
done
# in locationd: the model that uses gpsd
clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fuse-ld=lld -Wl,-adhoc_codesign -dynamiclib \
    -install_name /private/var/sweet-gpsmodel.dylib -o "$1/gpsmodel.dylib" "$D/gpsmodel.c" "$D/libICEClient.tbd" -lMobileGestalt
# in SpringBoard: the flashlight button
clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fuse-ld=lld -Wl,-adhoc_codesign -dynamiclib \
    -install_name /private/var/sweet-flashlight.dylib -o "$1/flashlight.dylib" "$D/flashlight.c" -lobjc -framework CoreFoundation -framework IOKit
# in bluetoothd: turning off a serial port's chip
clang -target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -Wall -Wextra -fuse-ld=lld -Wl,-adhoc_codesign -dynamiclib \
    -install_name /private/var/sweet-bluefix.dylib -o "$1/bluefix.dylib" "$D/bluefix.c"
