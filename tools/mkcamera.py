#!/usr/bin/env python3
"""The camera program's settings (tools/ios/camd.c): mkcamera.py SENSOR OUT.conf [test]     (test: the sensor's own colour bars)

Wiring from tools/sweet-cam.py, register tables from shim/out/camera/SENSOR.json (from the phone's own Android, NEVER in git),
answers to iOS's camera plug-in. Put it on the card as /private/var/sweet-camera.conf. All numbers in it are hexadecimal except
sizes, lines and rates.
"""
import importlib.util, json, os, struct, sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('sweetcam', os.path.join(here, 'sweet-cam.py'))
cam = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cam)

# registers of exposure (lines) and gain, gain 1, most gain, lines that must stay free at the end of a picture; colour of the first pixels
EXPOSURE = {'rear': (0x202, 0x204, 0x20, 0x200, 24, 'GRBG'), 'front': (None, 0x3508, 0x80, 0x780, 12, 'BGGR')}


def tuning(name):
    """The focus motor's start-up and the maker's white points and colour matrices, from the phone's own Android files."""
    if name != 'rear':
        return []
    where = os.path.join(here, '../shim/out/camera')
    d = open(os.path.join(where, 'libactuator_lavender_s5kgm1_ofilm_i_dw9800.so'), 'rb').read()
    base = 0x4000                                                       # .data; the address has 8 bits there, the kernel wants 7
    t = ['lens 1 %x %d %d' % (struct.unpack_from('<I', d, base + 0x90)[0] >> 1, 100, 1023)]
    for i in range(struct.unpack_from('<I', d, base + 0x16c)[0]):
        reg, _, val, _, _, ms = struct.unpack_from('<6I', d, base + 0x170 + 24 * i)
        t.append('l %x %x %d' % (reg, val, ms))
    d = open(os.path.join(where, 'chromatix/x/libchromatix_lavender_s5kgm1_ofilm_i_default_preview_3a.so'), 'rb').read()
    w = [struct.unpack_from('<2f', d, 0x4038 + 8 * i) for i in range(7)]  # D65, shade, A, TL84, cool white, horizon, D50
    t += ['white %.4f %.4f' % p for p in sorted(p for i, p in enumerate(w) if i != 4)]
    for at, i in ((0x5d5c, 0), (0x59cc, 2)):                            # daylight, light bulb
        m = struct.unpack_from('<9f', d, at)
        assert all(abs(sum(m[3 * r:3 * r + 3]) - 1) < 0.02 for r in range(3))
        t.append('matrix %.4f ' % w[i][0] + ' '.join('%.4f' % x for x in m))
    return t


def main():
    name, out = sys.argv[1:3]
    s = cam.SENSORS[name]
    j = json.load(open(os.path.join(here, '../shim/out/camera', name + '.json')))
    wide = 2 if j['addr'] == 0x10 else 1                                # bytes of a register's value
    lines, gain, one, most, spare, order = EXPOSURE[name]
    t = ['sensor %d %d %x %x %d' % (s['port'], s['lanes'], s['bus'], j['addr'], wide),
         'clock %x %x %d' % s['mclk'],
         'pins %d %d %d %x' % (s['reset'], s['high'][0], s['high'][-1], s['vdig']),
         'expose %x %x %x %x %d %s' % (lines or 0, gain, one, most, spare, order)]
    # iOS's plug-in: channel information (0x10d): crop and output widths go in steps of 2; pool number of a photo's data
    # each configuration (0x106): numbers of the buffer pools of preview, photo and second output; the pictures' data has 0
    # (a number used twice: iOS does not make the second pool)
    for op, off, data in ((0x10d, 0xf0, struct.pack('<2I', 2, 2)), (0x10d, 0xb4, struct.pack('<I', 8)), (0x106, 0x20, struct.pack('<I', 1)),
                          (0x106, 0x64, struct.pack('<I', 2)), (0x106, 0x6c, struct.pack('<I', 3))):
        t.append('answer %x %x %s' % (op, off, data.hex()))
    t += tuning(name)
    t += ['i %x %x %d' % tuple(r[:3]) for r in j['init']]
    for info, regs in zip(j['info'], j['modes']):
        t.append('mode %d %d %d %d %d' % (info['w'], info['h'], info['line'], info['frame'], info['op'] * 10 // s['lanes'] // 1000))
        t += ['r %x %x %d' % tuple(r[:3]) for r in regs]
        if sys.argv[3:] == ['test']:
            t.append('r %x 2 0' % (0x600 if wide == 2 else 0x601))
    open(out, 'w', newline='\n').write('\n'.join(t) + '\n')
    print('%s: %d modes, %d lines' % (name, len(j['modes']), len(t)))


if __name__ == '__main__':
    main()
