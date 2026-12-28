#!/usr/bin/env python3
"""A boot image for everyday use: no start-up text, no debug output, no control from the PC.

    python tools/mkrelease.py KERNEL TREE.adt TEST-PAYLOAD.bin OUT.img [--no-clock] [--debug]

Takes the command line of a test payload, drops what is only for tests and adds sweetquiet=1 (kernel 0369). The
log stays on the card and in ramoops. Start it with `fastboot boot OUT.img`: nothing is written to the phone.
The command line holds the clock offset of ONE phone (rtcoff): an image for others is made with --no-clock, and its
clock is right only after the first network. --debug keeps the test command line: start-up text, the log over USB, and
commands from the PC the phone is connected to.
"""
import os, re, subprocess, sys

DROP = ('sweetstderr', 'sweetstderrlines', 'sweetstderrmode', 'sweetiolog', 'sweetiolines', '-enable_kprintf_spam', 'sweetsurf_log')
a = [x for x in sys.argv[1:] if x not in ('--no-clock', '--debug')]
debug = '--debug' in sys.argv
if len(a) != 4:
    sys.exit(__doc__)
kernel, tree, test, out = a
b = open(test, 'rb').read()
i = b.index(b'sweetgpu=')
line = b[b.rindex(b'\0', 0, i) + 1:b.index(b'\0', i)].decode()
drop = (() if debug else DROP) + (('rtcoff',) if '--no-clock' in sys.argv else ())
words = [w for w in line.split() if w.split('=')[0] not in drop] + ([] if debug else ['sweetquiet=1'])
line = ' '.join(words)
if len(line) > 607:
    sys.exit('the command line is too long')
print(re.sub(r'rtcoff=\d+', 'rtcoff=(this phone)', line))
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
subprocess.run([sys.executable, 'tools/mkpayload.py', kernel, tree, 'shim/out/xnu/payload-release.bin', '--cmdline', line], check=True,
               stdout=subprocess.DEVNULL)
run = 'cd shim && ' + ('' if debug else 'LOADER_DEFS=-DCON_QUIET ') + './build_xnu.sh out/xnu/payload-release.bin | tail -1'
subprocess.run((['wsl', '--exec', 'bash', '-c', run] if os.name == 'nt' else ['bash', '-c', run]), check=True)
os.replace('shim/out/xnu/xnu-boot.img', out)
print(out, os.path.getsize(out), 'bytes')
