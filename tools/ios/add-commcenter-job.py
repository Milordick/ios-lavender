#!/usr/bin/env python3
"""Put iOS's CommCenter back into launchd's job cache, for the modem library (SweetBaseband.c).

  add-commcenter-job.py IN.plist OUT.plist ROOT [off]

IN and OUT are /System/Library/xpc/launchd.plist (tools/sweet-file.py get/put), ROOT is an unpacked iOS root: the
jobs come from its LaunchDaemons. launchd starts CommCenter only if the device tree has a "baseband" node
(tools/mkadt.py); the same node names the library, which the kernel adds (0342). "off" takes the jobs out again.
"""
import plistlib, sys

JOBS = ('com.apple.CommCenter', 'com.apple.CommCenterRootHelper', 'com.apple.CommCenterMobileHelper')


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    src, dst, root = sys.argv[1:4]
    with open(src, 'rb') as f:
        plist = plistlib.load(f)
    daemons = plist['LaunchDaemons']
    for name in JOBS:
        path = '/System/Library/LaunchDaemons/%s.plist' % name
        daemons.pop(path, None)
        if sys.argv[4:] == ['off']:
            continue
        with open(root + path, 'rb') as f:
            job = plistlib.load(f)
        if name == 'com.apple.CommCenter':
            job['StandardOutPath'] = job['StandardErrorPath'] = '/dev/null'     # copied to the kernel log: boot-arg sweetnull
            job['ThrottleInterval'] = 30
        daemons[path] = job
    with open(dst, 'wb') as f:
        plistlib.dump(plist, f, fmt=plistlib.FMT_BINARY)
    print('%s: %d jobs' % (dst, len(daemons)))


main()
