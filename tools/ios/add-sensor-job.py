#!/usr/bin/env python3
"""sweet-sensord in launchd's job cache: add-sensor-job.py IN.plist OUT.plist [show]   (show: it logs the sensors' values)"""
import os, plistlib, sys

src, dst = sys.argv[1:3]
p = plistlib.load(open(src, 'rb'))
p['LaunchDaemons']['/System/Library/LaunchDaemons/sweet.sensord.plist'] = {
    'Label': 'sweet.sensord', 'ProgramArguments': ['/private/var/sweet-sensord'] + sys.argv[3:4], 'RunAtLoad': True, 'KeepAlive': True,
    'UserName': 'root', 'StandardOutPath': '/private/var/sweet-sensord.log', 'StandardErrorPath': '/private/var/sweet-sensord.log'}
size = os.path.getsize(src)
p['SweetPad'] = ''
n = len(plistlib.dumps(p, fmt=plistlib.FMT_BINARY))
for pad in range(max(0, size - n - 8), max(0, size - n) + 1):
    p['SweetPad'] = 'x' * pad
    out = plistlib.dumps(p, fmt=plistlib.FMT_BINARY)
    if len(out) == size:
        break
open(dst, 'wb').write(out)
print('%d jobs, %d -> %d bytes' % (len(p['LaunchDaemons']), size, len(out)))
