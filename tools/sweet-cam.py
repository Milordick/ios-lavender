#!/usr/bin/env python3
"""Camera bring-up on lavender over the USB link (kernel 0387, bsd/dev/sweet_cam.c).

    python tools/sweet-cam.py raw "r c8c34a0"    one command
    python tools/sweet-cam.py probe              power the sensors one by one and read their identity
    python tools/sweet-cam.py off                everything off again
    python tools/sweet-cam.py test               a picture from the decoder's own pattern generator: DMA path, no sensor
    python tools/sweet-cam.py shot SENSOR OUT.raw [MODE]    a raw picture (needs shim/out/camera/SENSOR.json, never in git)

As a module: Cam() has r, w, s, c (registers), pmic, vote, ir, iw (I2C), mem, mr, mw.
"""
import json, os, socket, struct, sys, time

MMCC, TLMM, TLMM_N, CCI = 0xc8c0000, 0x3100000, 0x3900000, 0xca0c000
# name: I2C bus, master clock (command register, branch, pin), reset pin, pins to raise, PMIC pin of the core supply,
# {name: (address 7 bit, identity register, its bytes, value)}
SENSORS = {
    'rear': dict(bus=1, port=1, lanes=4, mclk=(0x33f0, 0x3414, 35), reset=52, high=(62, 50), vdig=0x2c3, ids={
        's5kgm1': (0x10, 0, 2, 0x8d1), 'imx486': (0x10, 0x16, 2, 0x486), 'ov12a10': (0x10, 0x300b, 2, 0x1241)}),
    'front': dict(bus=1, port=2, lanes=4, mclk=(0x3390, 0x33b4, 33), reset=47, high=(46, 45), vdig=0x2c2, ids={
        'ov13855': (0x36, 0x300b, 2, 0xd855)}),
    'depth': dict(bus=0, port=0, lanes=2, mclk=(0x3360, 0x3384, 32), reset=48, high=(46,), vdig=0x2c2, ids={
        's5k5e8': (0x18, 0, 2, 0x5e80), 'ov02a10': (0x3d, 2, 1, 0x25)}),
}


class Cam:
    def __init__(self, addr=('192.168.7.2', 5142)):
        self.addr, self.s = addr, socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def cmd(self, text, timeout=8):
        if any(t.startswith('c8cd0') for t in text.split()):
            raise ValueError('that clock belongs to the firmware; touching it stops the phone')
        self.s.settimeout(timeout)
        self.s.sendto(b'SCMDcam ' + text.encode(), self.addr)
        while True:
            d = self.s.recvfrom(2048)[0]
            if d[:4] == b'SCMA':
                return d[4:].decode(errors='replace')

    def r(self, pa, n=1):
        v = [int(x, 16) for x in self.cmd('r %x %x' % (pa, n)).split()]
        return v[0] if n == 1 else v

    def _put(self, op, pairs):
        a = self.cmd(op + ''.join(' %x %x' % p for p in pairs))
        if a != 'ok %d' % len(pairs):
            raise RuntimeError(a)

    def w(self, *p): self._put('w', list(zip(p[::2], p[1::2])))
    def set(self, *p): self._put('s', list(zip(p[::2], p[1::2])))
    def clr(self, *p): self._put('c', list(zip(p[::2], p[1::2])))
    def pmic(self, ppid, reg, v=None): return self.cmd('p %x %x' % (ppid, reg) + ('' if v is None else ' %x' % v))
    def vote(self, kind, i, key, v): return self.cmd('v %x %x %x %x' % (kind, i, key, v))
    def ir(self, bus, addr, reg, n, rl=2): return self.cmd('ir %x %x %x %x %x' % (bus, addr, rl, reg, n))
    def iw(self, bus, addr, regs, dl=1, rl=2): return self.cmd('iw %x %x %x %x' % (bus, addr, rl, dl) + ''.join(' %x %x' % p for p in regs))

    def wait(self, pa, mask, want, what):
        for _ in range(50):
            v = self.r(pa)
            if v & mask == want:
                return v
        raise RuntimeError('%s: %08x' % (what, v))

    def gdsc(self, off, on=True):
        """power switch: bit 0 is collapse, bit 31 says it is on"""
        (self.clr if on else self.set)(MMCC + off, 1)
        return self.wait(MMCC + off, 1 << 31, (1 << 31) if on else 0, 'power switch %x' % off)

    def branch(self, off, on=True):
        (self.set if on else self.clr)(MMCC + off, 1)
        if on:
            self.wait(MMCC + off, 1 << 31, 0, 'clock %x' % off)

    def rate(self, off, src, div2, m=0, n=0):
        """root clock: source number, divider in halves, M/N"""
        cfg = src << 8 | (div2 - 1 if div2 > 1 else 0) | ((2 << 12) if m else 0)
        self.w(MMCC + off + 8, m, MMCC + off + 12, ~(n - m) & 0xff, MMCC + off + 16, ~n & 0xff, MMCC + off + 4, cfg)
        self.set(MMCC + off, 1)
        self.wait(MMCC + off, 1, 0, 'root clock %x' % off)

    def pll(self, off):
        """a PLL that the boot loader has set up but not started"""
        p = MMCC + off
        if self.r(p) >> 31 and self.r(p) & 1:
            return
        self.set(p, 2)
        self.set(p, 4)
        self.wait(p, 1 << 31, 1 << 31, 'PLL %x' % off)
        self.set(p, 1)

    def pin(self, g, func=0, out=None, pull=0, drive=0):
        base = (TLMM_N if g == 62 else TLMM) + 0x1000 * g
        if out is not None:
            self.w(base + 4, 2 if out else 0)
        self.w(base, pull | func << 2 | drive << 6 | (0x200 if out is not None else 0))

    def core(self):
        """bus, power and clocks of the camera block, and its I2C controller. NEVER read 0xc8cd000 (bus clock): the phone stops."""
        print('bus clock vote', self.vote(0x69786d6d, 0, 0x7a484b, 406000))
        self.branch(0x5024)
        self.gdsc(0x34a0)
        for b in (0x3484, 0x348c):
            self.branch(b)
        self.rate(0x3300, 6, 16)
        for b in (0x3348, 0x3344):
            self.branch(b)
        for g in (36, 37, 38, 39):
            self.pin(g, 1, pull=3)
        print('I2C controller:', self.cmd('i'))

    def sensor(self, name, on=True):
        d = SENSORS[name]
        cmdr, br, mpin = d['mclk']
        self.pin(d['reset'], out=0)
        if not on:
            self.branch(br, False)
            self.pin(mpin, 0, pull=1)
            self.pmic(d['vdig'], 0x44, 0)
            for g in d['high']:
                self.pin(g, out=0)
            return
        for g in d['high']:
            self.pin(g, out=1)
        for reg, v in ((0x40, 1), (0x41, 0), (0x42, 5), (0x44, 0x80), (0x45, 1), (0x46, 0x80)):
            a = self.pmic(d['vdig'], reg, v)
            if a.startswith('error'):
                raise RuntimeError('PMIC pin: ' + a)
        self.vote(0x616f646c, 11, 0x7675, 1800000)
        print('  I/O voltage', self.vote(0x616f646c, 11, 0x6e657773, 1))
        time.sleep(0.005)
        self.pin(mpin, 1, drive=1)
        self.pll(0x190)
        self.rate(cmdr, 3, 2, 1, 24)
        self.branch(br)
        time.sleep(0.005)
        self.pin(d['reset'], out=1)
        time.sleep(0.02)


    def receive(self, port, test=False):
        """clocks of receiver, decoder, router and picture front end 0; port = receiver = decoder"""
        self.set(MMCC + 0x1f0, 1)                                       # a vote for MMPLL0 (808 MHz)
        self.wait(MMCC + 0xc000, 1 << 31, 1 << 31, 'MMPLL0')
        for b in (0xe004, 0xe008, 0x3224):
            self.branch(b)
        self.gdsc(0x3664)
        self.rate((0x3090, 0x3100, 0x3160)[port], 1, 4)                 # decoder: 404 MHz
        self.rate((0x3000, 0x3030, 0x3060)[port], 5, 6)                 # receiver's timer: 200 MHz
        self.rate(0x3800, 1, 6)                                         # receivers: 269 MHz
        self.rate(0x3600, 1, 4)                                         # front end: 404 MHz
        ahb, clk, rdi = ((0x30bc, 0x30b4, 0x30d4), (0x3128, 0x3124, 0x3144), (0x3188, 0x3184, 0x31a4))[port]
        for b in (ahb, clk, clk + 0x30, rdi, 0x3024 + 0x30 * port, 0x3740 + 4 * port, 0x3730 + 4 * port, 0x374c,
                  0x36a8, 0x3704, 0x36b8, 0x3668, 0x36bc, 0x3720, 0x3c3c):
            self.branch(b)

    def pass_through(self):
        """streams 0xc00-0xc03 (the front ends) through context 4 with translation off, as the display's go through context 0"""
        m = 0xcd00000
        self.w(m + 0x1010, 0x10003, m + 0x24000, 0)
        for i in range(4):                                              # entries with a mask are not taken
            self.w(m + 0xc04 + 4 * i, 4, m + 0x804 + 4 * i, 1 << 31 | 0xc00 + i)
        got = self.r(m + 0x804, 4) + self.r(m + 0xc04, 4) + [self.r(m + 0x1010)]
        if got != [0x80000c00, 0x80000c01, 0x80000c02, 0x80000c03, 4, 4, 4, 4, 0x10003]:
            raise RuntimeError('the SMMU did not take it: ' + ' '.join('%x' % x for x in got))

    def phy(self, port, lanes, settle):
        b = 0xc824000 + 0x1000 * port
        self.w(0xca00120 + 4 * port, port)
        self.w(b + 0x800, 1)
        time.sleep(0.006)
        self.w(b + 0x800, 0, b + 0x814, 0x80 | sum(1 << (2 * i) for i in range(lanes)), b + 0x818, 1, b + 0x81c, 2, b + 0x800, 0)
        for n in [2 * i for i in range(lanes)] + [7]:
            o = b + 0x100 * n
            self.w(o, 0xd7, o + 4, 8, o + 8, settle, o + 0x10, 0x52, o + 0x2c, 1, o + 0x30, 2, o + 0x34, 3, o + 0x38, 1,
                   o + 0x1c, 0xa, o + 0x3c, 0xb8)
        o = b + 0x700
        self.w(o, 0xc0, o + 0xc, 0xa5, o + 0x28, 4)
        for i in range(11, 22):
            self.w(b + 0x800 + 4 * i, 0)

    def route(self, port, lanes, dt, test=None, assign=0x3210):
        """decoder -> router -> front end 0, raw input 0; dt: the CSI data type (0x2b: 10 bits)"""
        d, i = 0xca30000 + 0x400 * port, 0xca31000
        self.w(d + 0x10, 0x7fff)
        time.sleep(0.002)
        if test:
            width, height = test
            self.w(d + 0xac, 0x7f << 24 | 0x3ff << 13, d + 0xb4, (width * 10 // 8) << 16 | height, d + 0xb8, dt, d + 0xbc, 0)
        else:
            self.w(d + 4, (lanes - 1) | assign << 4, d + 8, port << 17 | 9)
        fmt = {0x2a: 1, 0x2b: 2, 0x2c: 3}[dt]
        self.w(d + 0x14, dt, d + 0x24, 3 | fmt << 4, d + 0x64, 0x7fffffff, d + 0x68, 0x7fffffff)
        self.w(0xca00028, self.r(0xca00028) & ~0xf | port)              # its clock first: the reset below needs it
        self.w(i + 8, 0x000f1fff)                                       # router reset
        time.sleep(0.002)
        self.w(i + 0x244, self.r(i + 0x244) & ~0x30 | port << 4, i + 0x264, 1, i + 0x208, 0x02492000, i + 0x230, 0x02492000, i + 0x1c, 1)

    def front(self, ping, pong):
        """front end 0: raw input 0 -> bus writer 0, whole frames, alternating between two addresses"""
        v = 0xca10000
        self.w(v + 0x5c, 1 << 31, v + 0x18, 0x3ff)
        time.sleep(0.002)
        print('front end %08x, reset %08x' % (self.r(v), self.r(v + 0x6c)))
        self.w(v + 0x64, 0xffffffff, v + 0x68, 0xffffffff, v + 0x58, 1)
        self.w(v + 0x5c, 1 << 31 | 1 << 8 | 1 << 5, v + 0x60, 1 << 7 | 1 << 8 | 1 << 9 | 1 << 29)
        self.w(v + 0x84, 0x101)
        for k, x in enumerate([0xaaa5aaa5] * 3 + [0xaa55aaa5] + [0xaa55aa55] * 3 + [0x0005aa55]):
            self.w(v + 0x404 + 4 * k, x)
        for k, x in enumerate([0xcccc1111] * 16 + [0x110]):
            self.w(v + 0x424 + 4 * k, x)
        self.w(v + 0xc4, 0xffffffff, v + 0xb4, 31 << 2, v + 0xa4, ping, v + 0xac, pong)
        self.set(v + 0x46c, 3)
        self.set(v + 0x46c, 4)
        self.set(v + 0x90, 0xc << 8)
        self.w(v + 0xc8, 0xffffffff)
        self.clr(v + 0x46c, 0xf0)
        self.w(v + 0xb8, 682)
        self.set(v + 0xb4, 2)
        self.w(v + 0xcec, 2)
        self.w(v + 0x80, 1)
        self.w(v + 0x4ac, 2)

    def start(self):
        """the router lets raw input 0 through from the next frame on"""
        self.w(0xca31248, 1 << 8)

    def stop(self, port):
        """router off, writer off, bus halted, everything reset, then its clocks off.
        The front end keeps its power: after a power cycle its writer stays stuck (seen on boot534, cause not known)"""
        v, i = 0xca10000, 0xca31000
        self.w(i + 0x248, 0)                                            # after this frame
        time.sleep(0.1)
        self.w(i + 0x248, 2 << 8)
        self.w(v + 0xcec, 1, v + 0x4ac, 2)
        time.sleep(0.02)
        self.w(v + 0x60, 1 << 8, v + 0x68, 0xffffffff, v + 0x58, 1, v + 0x400, 1)
        self.wait(v + 0x70, 1 << 8, 1 << 8, 'front end bus halt')
        self.w(v + 0x400, 0, v + 0x84, 0, v + 0x5c, 0, v + 0x60, 0, v + 0x18, 0x3ff)
        self.w(0xca30010 + 0x400 * port, 0x7fff, i + 8, 0x000f1fff, 0xc824000 + 0x1000 * port + 0x818, 0)
        time.sleep(0.005)
        ahb, clk, rdi = ((0x30bc, 0x30b4, 0x30d4), (0x3128, 0x3124, 0x3144), (0x3188, 0x3184, 0x31a4))[port]
        for b in (0x3c3c, 0x3720, 0x36bc, 0x3668, 0x36b8, 0x3704, 0x36a8, 0x374c, 0x3730 + 4 * port, 0x3740 + 4 * port,
                  0x3024 + 0x30 * port, rdi, clk + 0x30, clk, ahb):
            self.branch(b, False)
        self.clr(MMCC + 0x1f0, 1)

    def state(self, port):
        v = 0xca10000
        return 'decoder %08x router %08x front %08x %08x violation %x pingpong %x' % (
            self.r(0xca3006c + 0x400 * port), self.r(0xca3121c), self.r(v + 0x6c), self.r(v + 0x70), self.r(v + 0x7c), self.r(v + 0x338))


    def memory(self, need):
        """room for two pictures in one piece: physical address, size of one half; the first answer stays until a restart"""
        for size in (0x2000000, 0x1800000, 0x1000000, 0xc00000, 0x900000, 0x400000):
            pa, n = (int(x, 16) for x in self.cmd('m %x' % size).split())
            if n:
                break
        if n // 2 < need:
            raise RuntimeError('only %d bytes of memory in one piece' % n)
        return pa, n // 2

    def fetch(self, off, size, words=150):
        """pictures from the phone's memory; answers that get lost are asked for again"""
        out, todo, tries = bytearray(size), list(range(0, size, words * 4)), 0
        while todo and tries < 20:
            tries += 1
            again = []
            for o in todo:
                try:
                    a = self.cmd('mr %x %x' % (off + o, min(words, (size - o + 3) // 4)), 0.3)
                    d = struct.pack('<%dI' % (len(a) // 8), *[int(a[i:i + 8], 16) for i in range(0, len(a), 8)])
                    out[o:o + len(d)] = d[:size - o]
                except (socket.timeout, ValueError):
                    again.append(o)
            todo = again
        return bytes(out)


def picture(c, sensor=None, out=None, mode=None):
    port, lanes, W, H = 0, 4, 640, 480
    if sensor:
        d = SENSORS[sensor]
        port, lanes = d['port'], d['lanes']
        J = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../shim/out/camera', sensor + '.json')))
        k = int(mode or 0)
        W, H, op = J['info'][k]['w'], J['info'][k]['h'], J['info'][k]['op']
    size = (W * 10 // 8 + 7) // 8 * 8 * H                               # packed 10 bits, lines filled up to 8 bytes
    pa, half = c.memory(size)
    c.core()
    if sensor:
        c.sensor(sensor)
    try:
        c.receive(port)
        if sensor:
            rate = op * 10 // lanes                                         # bits per second on a lane
            c.phy(port, lanes, (85000 + 6 * 10**12 // rate) // 5000 - 6)
        c.pass_through()
        c.route(port, lanes, 0x2b, None if sensor else (W, H))
        c.front(pa, pa + half)
        c.start()
        if sensor:
            dl = 2 if J['addr'] == 0x10 else 1
            for name, t in (('start-up', J['init']), ('mode', J['modes'][k])):
                if t[0][2]:
                    c.iw(d['bus'], J['addr'], [tuple(t[0][:2])], dl)
                    time.sleep(0.01)
                    t = t[1:]
                for i in range(0, len(t), 60):
                    a = c.iw(d['bus'], J['addr'], [tuple(x[:2]) for x in t[i:i + 60]], dl)
                    if not a.startswith('ok'):
                        raise RuntimeError(name + ': ' + a)
                    time.sleep(0.01)
            for p in os.environ.get('REGS', '').split():                # e.g. REGS="3501=c8 3502=0 3508=7"
                c.iw(d['bus'], J['addr'], [tuple(int(v, 16) for v in p.split('='))], dl)
            c.iw(d['bus'], J['addr'], [(0x100, 0x100 if dl == 2 else 1)], dl)
        else:
            c.w(0xca300a8, 0xa06437)
        for _ in range(4):
            time.sleep(0.15)
            print(c.state(port))
        if os.environ.get('SHOW'):
            for r in (0xca31208, 0xca31244, 0xca31264, 0xca312d0, 0xca00028, 0xca0046c + 0x10000, 0xca30014 + 0x400 * port, 0xca30024 + 0x400 * port, 0xca00120 + 4 * port):
                print('  %x = %08x' % (r, c.r(r)), flush=True)
        if sensor:
            c.iw(d['bus'], J['addr'], [(0x100, 0)], dl)
        else:
            c.w(0xca300a8, 0xa06436)
    except Exception as e:
        print('stopped by:', e)
        raise
    finally:                                                            # left running, the phone resets within seconds
        c.stop(port)
        if sensor:
            c.sensor(sensor, False)
    head = c.fetch(0, 64)
    print('%d x %d, %d bytes, start %s' % (W, H, size, head.hex(' ', 4)))
    if out:
        open(out, 'wb').write(c.fetch(0, size))


def main():
    c = Cam()
    if sys.argv[1:2] == ['raw']:
        for t in sys.argv[2:]:
            print(t, '->', c.cmd(t))
        return
    if sys.argv[1:] == ['off']:
        for n in SENSORS:
            c.sensor(n, False)
        return
    if sys.argv[1:2] == ['test']:
        return picture(c, None, *sys.argv[2:3])
    if sys.argv[1:2] == ['shot']:
        return picture(c, *sys.argv[2:5])
    c.core()
    for n in sys.argv[2:] or SENSORS:
        d = SENSORS[n]
        print(n)
        c.sensor(n)
        for k, (addr, reg, cnt, want) in d['ids'].items():
            v = c.ir(d['bus'], addr, reg, cnt, 1 if cnt == 1 else 2)
            print('  %s: identity %s%s' % (k, v, '  <== it is this one' if v == '%0*x' % (2 * cnt, want) else ''))
        c.sensor(n, False)


if __name__ == '__main__':
    main()
