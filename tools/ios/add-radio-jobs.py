#!/usr/bin/env python3
"""Bluetooth and GPS in launchd's job cache: bluetoothd talks to the kernel's socket (0363), sweet-bluetool is com.apple.BlueTool,
sweet-gpsd is com.apple.gpsd.

  add-radio-jobs.py IN.plist OUT.plist [client]

client: also gives bluetoothd its service com.apple.bluetooth.xpc back (CoreBluetooth in apps; without a running bluetoothd the
Share sheet hangs on it). The file keeps its size where it can (entry SweetPad): the kernel writes it in place.
"""
import os, plistlib, sys

src, dst = sys.argv[1:3]
p = plistlib.load(open(src, 'rb'))
d = p['LaunchDaemons']
job = lambda label: next(v for v in d.values() if v.get('Label') == label)
b = job('com.apple.bluetoothd')
b.setdefault('EnvironmentVariables', {})['BT_HCI_TRANSPORT'] = 'H4:POSIX:com.sweet.bluetooth,3000000'
if 'client' in sys.argv[3:]:
    b['MachServices']['com.apple.bluetooth.xpc'] = True
t = job('com.apple.BlueTool')
t.update(ProgramArguments=['/private/var/sweet-bluetool'], UserName='root',
         StandardOutPath='/private/var/sweet-bluetool.log', StandardErrorPath='/private/var/sweet-bluetool.log')
t.pop('EnablePressuredExit', None)
g = job('com.apple.gpsd')
g.update(ProgramArguments=['/private/var/sweet-gpsd'], UserName='root', GroupName='wheel',
         StandardOutPath='/private/var/sweet-gpsd.log', StandardErrorPath='/private/var/sweet-gpsd.log')
size = os.path.getsize(src)
p['SweetPad'] = ''
n = len(plistlib.dumps(p, fmt=plistlib.FMT_BINARY))
for pad in range(max(0, size - n - 8), max(0, size - n) + 1):
    p['SweetPad'] = 'x' * pad
    out = plistlib.dumps(p, fmt=plistlib.FMT_BINARY)
    if len(out) == size:
        break
open(dst, 'wb').write(out)
print('%d jobs, %d -> %d bytes' % (len(d), size, len(out)))
