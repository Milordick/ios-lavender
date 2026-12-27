#!/usr/bin/env python3
"""Make the volume table for calls (kernel 0351) and put it on the phone.

    python tools/sweet-voltable.py OUT.bin [--start N] [--db 0,3,6,9,12] [--wide]
    python tools/sweet-file.py put OUT.bin /private/var/sweet-call-volume.bin 644
    python tools/sweet-adsp.py --cmd "call table"       # read it again (also done at every start)
    python tools/sweet-adsp.py --cmd "call step N"      # choose a step, also during a call

The ADSP takes the voice's volume only from such a table: rows of column values, then the length of the
row's settings and the settings {module, parameter, u16 size, u16 0, value}. The volume module's value is
16 bits (1.0 = 0x2000, at most +12 dB); --wide uses the newer one, in hundredths of a dB
(the ADSP has a table for it, -100 to +20 dB; more than +18 does not fit in its 32 bits).
It looks a row up by network, both sample rates and step, so the table must have all four; the first three are
"any" in every row.
"""
import argparse, struct

p = argparse.ArgumentParser()
p.add_argument('out')
p.add_argument('--start', type=int, default=3)
p.add_argument('--db', default='0,3,6,9,12')
p.add_argument('--wide', action='store_true')
a = p.parse_args()
db = [float(x) for x in a.db.split(',')]
NETWORK, TX_RATE, RX_RATE, STEP, UINT32, ANY = 0x11350, 0x11351, 0x11352, 0x11358, 0x1135C, 0xffffffff
ids = [NETWORK, TX_RATE, RX_RATE, STEP]
# an entry is as long as its "any" value makes it; the kernel sends 16 bytes for each, the rest is not looked at
cols = b''.join(struct.pack('<3I', c, UINT32, ANY) for c in ids).ljust(16 * len(ids), b'\0')
rows = b''
for i, x in enumerate(db):
    g = 10 ** (x / 20)
    if a.wide:
        assert -100 <= x <= 18
        s = struct.pack('<IIHHi', 0x112D6, 0x112D7, 4, 0, round(x * 100))
    else:
        s = struct.pack('<IIHHHH', 0x10EF5, 0x10E12, 4, 0, min(int(g * 0x2000 + .5), 0x7fff), 0)
    key = [ANY] * (len(ids) - 1) + [i]
    rows += struct.pack('<%dI' % len(key), *key) + struct.pack('<I', len(s)) + s
assert 0 <= a.start < len(db) <= 10
open(a.out, 'wb').write(struct.pack('<4s7I', b'SVCT', len(ids), len(rows), len(db), a.start, 0, 0, 0) + cols + rows)
print('%d steps, %d bytes of rows, starts with step %d (%+g dB)' % (len(db), len(rows), a.start, db[a.start]))
