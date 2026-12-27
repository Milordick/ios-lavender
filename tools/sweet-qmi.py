#!/usr/bin/env python3
"""Talk QMI to the modem's services through the running iOS kernel (0337), over USB.

    python tools/sweet-qmi.py list                  # the services
    python tools/sweet-qmi.py status                # SIM, network, signal
    python tools/sweet-qmi.py watch SECS            # indications that arrive
    python tools/sweet-qmi.py raw SVC MSG [TLV=HEX ...]     # numbers in hex; add --show for the values
    python tools/sweet-qmi.py online|offline        # radio on, or flight mode
    python tools/sweet-qmi.py sms TEXT              # send a text to $SWEET_NUMBER
    python tools/sweet-qmi.py call SECS             # ring $SWEET_NUMBER, hang up after SECS
    python tools/sweet-qmi.py sim                   # use the SIM that is in the phone as the primary one
    python tools/sweet-qmi.py data on GOFILE [N]    # open mobile data on pdp_ipN (kernel 0340), write the go file
                                                    # ("net ...", tools/ios/nettest.c) that sets the address
    python tools/sweet-qmi.py data off [N]          # close it

SWEET_NUMBER is read from the environment only (+ and digits) and never printed.

The subscriber's numbers (IMSI, ICCID, IMEI, phone number, cell) are not printed:
"raw" gives lengths only unless --show. Keep such output out of git.
"""
import os, re, socket, struct, sys, time

PHONE = ('192.168.7.2', 5142)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(1)
seq = None
txn = int(time.time() * 10) % 60000 + 1
K = 1


def ask(pkt, want):
    for _ in range(6):
        s.sendto(pkt, PHONE)
        try:
            while True:
                d = s.recvfrom(2048)[0]
                if d[:4] == want:
                    return d[4:]
        except socket.timeout:
            pass
    sys.exit('no answer: is iOS running with kernel 0337 or later?')


def recv():
    """next message as (client, bytes), or None"""
    global seq
    if seq is None:
        seq = struct.unpack_from('<4I', ask(b'SQMR' + struct.pack('<2I', 0xffffffff, 0), b'SQMV'))[1]
    data = b''
    while True:
        r = ask(b'SQMR' + struct.pack('<2I', seq, len(data)), b'SQMV')
        num, nxt, client, total = struct.unpack_from('<4I', r)
        if total == 0:
            return None
        if num != seq:
            seq, data = num, b''
            continue
        data += r[16:]
        if len(data) >= total or len(r) == 16:
            seq += 1
            return client, data


def tlvs(d):
    o, r = 7, {}
    while o + 3 <= len(d):
        t, l = struct.unpack_from('<BH', d, o)
        r[t] = d[o + 3:o + 3 + l]
        o += 3 + l
    return r


def call(svc, msg, tl=(), timeout=5, k=K, quiet=False):
    """send a request, return (error, tlvs); error None = no answer"""
    global txn
    recv() if seq is None else None
    txn += 1
    body = b''.join(struct.pack('<BH', t, len(v)) + v for t, v in tl)
    c = k << 8 | svc
    e, = struct.unpack('<i', ask(b'SQMT' + struct.pack('<I', c) + struct.pack('<BHHH', 0, txn, msg, len(body)) + body, b'SQMU'))
    if e:
        sys.exit('the kernel refused the message: error %d' % e)
    end = time.time() + timeout
    while time.time() < end:
        m = recv()
        if m is None:
            time.sleep(0.03)
            continue
        cl, d = m
        if cl == c and d[0] == 2 and struct.unpack_from('<HH', d, 1) == (txn, msg):
            t = tlvs(d)
            res, err = struct.unpack('<HH', t[2][:4])
            return (err if res else 0), t
        if not quiet:
            show(cl, d)
    return None, {}


def show(cl, d, values=False):
    kind = {0: 'request', 2: 'answer', 4: 'indication'}.get(d[0], '?')
    print('  %s from service %02x message %04x:' % (kind, cl & 0xff, struct.unpack_from('<H', d, 3)[0]),
          ' '.join('%02x=%s' % (t, v.hex() if values else '%dB' % len(v)) for t, v in tlvs(d).items()))


CARD = ['absent', 'present', 'error']
APP = {0: 'unknown', 1: 'detected', 2: 'PIN needed', 3: 'PUK needed', 4: 'personalization check', 5: 'PIN blocked', 6: 'illegal', 7: 'ready'}
APPT = {0: 'unknown', 1: 'SIM', 2: 'USIM', 3: 'RUIM', 4: 'CSIM', 5: 'ISIM'}
MODE = {0: 'online', 1: 'low power', 2: 'factory test', 3: 'offline', 4: 'resetting', 5: 'shutting down', 6: 'persistent low power', 7: 'mode only low power'}
RADIO = {0: 'none', 1: 'cdma', 2: 'evdo', 4: 'gsm', 5: 'umts', 8: 'lte', 9: 'td-scdma'}
REG = {0: 'not registered', 1: 'registered', 2: 'searching', 3: 'denied', 4: 'unknown'}


def cards(t):
    v = t.get(0x10)
    if not v:
        return print('SIM: no card status', sorted(t))
    gw, x1, gw2, x2, n = struct.unpack_from('<4HB', v)
    print('primary application index %04x, secondary %04x' % (gw, gw2))
    o = 9
    for c in range(n):
        st, upin, up1, up2, err, na = struct.unpack_from('<6B', v, o)
        o += 6
        print('slot %d: %s%s' % (c + 1, CARD[st] if st < 3 else st, ' (error %d)' % err if st == 2 else ''))
        for _ in range(na):
            ty, ast, ps, feat, r1, r2, al = struct.unpack_from('<7B', v, o)
            o += 7 + al
            o += 7                      # univ pin, pin1 state/retries/puk, pin2 state/retries/puk
            print('   %s: %s' % (APPT.get(ty, ty), APP.get(ast, ast)))


def status():
    e, t = call(2, 0x2d)
    print('radio: %s' % (MODE.get(t[1][0], t[1][0]) if 1 in t else 'error %s' % e))
    e, t = call(0xb, 0x2f)
    cards(t) if e == 0 else print('SIM: error', e)
    for sub in (0, 1):
        e, _ = call(3, 0x45, [(1, bytes([sub]))], k=2 + sub)    # NAS bind subscription
        e, t = call(3, 0x24, k=2 + sub)
        if e != 0 or 1 not in t:
            print('subscription %d: error %s' % (sub + 1, e))
            continue
        v = t[1]
        print('subscription %d: %s, voice %s, data %s, radio %s, operator %s' % (
            sub + 1, REG.get(v[0], v[0]), 'yes' if v[1] == 1 else 'no', 'yes' if v[2] == 1 else 'no',
            '/'.join(RADIO.get(x, str(x)) for x in v[5:5 + v[4]]), 'known' if 0x12 in t else 'none'))
        e, t = call(3, 0x4f, k=2 + sub)
        if 0x14 in t:
            rssi, rsrq, rsrp, snr = struct.unpack('<bbhh', t[0x14])
            print('   LTE signal: rssi %d dBm, rsrp %d dBm, rsrq %d dB, snr %.1f dB' % (rssi, rsrp, rsrq, snr / 10))


def number():
    n = os.environ.get('SWEET_NUMBER', '')
    if not re.fullmatch(r'\+?\d{3,15}', n):
        sys.exit('set SWEET_NUMBER to the number first')
    return n


def pdu(num, text):
    """SMS-SUBMIT, 7-bit, with the SIM's own message centre (leading 00)"""
    if len(text) > 160 or not re.fullmatch(r"[A-Za-z0-9 .,:;!?'()+/-]*", text):
        sys.exit('plain text up to 160 characters only')
    d = num.lstrip('+')
    e = d + 'F' * (len(d) % 2)
    addr = bytes([len(d), 0x91 if num[0] == '+' else 0x81]) + bytes(int(e[i + 1] + e[i], 16) for i in range(0, len(e), 2))
    bits = sum(ord(c) << 7 * i for i, c in enumerate(text))
    return b'\x00\x01\x00' + addr + bytes([0, 0, len(text)]) + bits.to_bytes((7 * len(text) + 7) // 8, 'little')


def sms(text):
    m = pdu(number(), text)
    e, t = call(5, 0x20, [(1, struct.pack('<BH', 6, len(m)) + m)], timeout=60)
    cause = ' '.join('%02x=%s' % (k, v.hex()) for k, v in t.items() if k in (0x10, 0x11, 0x12))
    print('text sent' if e == 0 else 'text not sent: error %s %s' % (e, cause))


CALL = {1: 'originating', 2: 'incoming', 3: 'in conversation', 4: 'progressing', 5: 'ringing there', 6: 'on hold', 7: 'waiting', 8: 'disconnecting', 9: 'ended', 10: 'setup'}


def ring(secs):
    e, t = call(9, 0x20, [(1, number().encode())], timeout=30)
    if e != 0 or 0x10 not in t:
        return print('call not started: error', e)
    cid, last, end = t[0x10][0], None, time.time() + secs
    print('call started')
    try:
        while time.time() < end and last != 9:
            m = recv()
            if m is None:
                time.sleep(0.05)
                continue
            d = m[1]
            v = tlvs(d).get(1, b'')
            if m[0] & 0xff == 9 and d[0] == 4 and struct.unpack_from('<H', d, 3)[0] == 0x2e and v:
                for i in range(v[0]):
                    c = v[1 + 7 * i:8 + 7 * i]
                    if c[0] == cid and c[1] != last:
                        last = c[1]
                        print('  %s' % CALL.get(last, last))
    finally:
        if last != 9:
            print('hung up' if call(9, 0x21, [(1, bytes([cid]))], timeout=15, quiet=True)[0] == 0 else 'HANGING UP FAILED')


def sim():
    """the first slot with a SIM or USIM application becomes the primary one"""
    e, t = call(0xb, 0x2f)
    v, o = t[0x10], 9
    for c in range(v[8]):
        na = v[o + 5]
        o += 6
        for _ in range(na):
            ty, al = v[o], v[o + 6]
            aid = v[o + 7:o + 7 + al]
            o += 14 + al
            if ty in (1, 2):
                e, t = call(0xb, 0x38, [(1, bytes([0, 1])), (0x10, bytes([c + 1, len(aid)]) + aid)], timeout=10)
                return print('slot %d is the primary SIM' % (c + 1) if e == 0 else 'slot %d: error %s' % (c + 1, e))
    print('no SIM found')


EP = struct.pack('<2I', 4, 1)           # endpoint: embedded (the IPA), interface 1


def step(what, r):
    if r[0] != 0:
        end = ' '.join('%02x=%s' % (k, v.hex()) for k, v in r[1].items() if k in (0x10, 0x11))
        sys.exit('%s: error %s %s' % (what, r[0], end))
    print('%s: ok' % what)
    return r[1]


def data_on(out, n):
    """IPv4 with the modem's own default profile; WDS client 4 + n keeps the connection"""
    u, k = struct.Struct('<I').pack, 4 + n
    # the modem takes no format before its data port is open: IPA pipes 4 (to it) and 5 (from it)
    step('data port', call(0x2f, 0x20, [(0x11, b'\1' + EP + struct.pack('<2I', 4, 5))]))
    step('data format', call(0x1a, 0x20, [(0x10, b'\0'), (0x11, u(2)), (0x12, u(5)), (0x13, u(5)), (0x15, u(1)), (0x16, u(1504)), (0x17, EP)]))
    step('channel %d' % (n + 1), call(1, 0xa2, [(0x10, EP), (0x11, bytes([n + 1])), (0x13, u(1))], k=k))
    # after the channel, which puts the client back on the other SIM: the primary subscription ("sim")
    step('primary SIM', call(1, 0xaf, [(1, u(1))], k=k))
    step('IPv4', call(1, 0x4d, [(1, b'\x04')], k=k))
    e, t = call(1, 0x49, [(1, b'\0\0')], k=k)      # default 3GPP profile
    prof = [(0x31, t[1][:1])] if e == 0 and 1 in t else []
    t = step('connection (%s profile)' % ('default' if prof else 'no'), call(1, 0x20, [(0x19, b'\x04')] + prof, k=k, timeout=60))
    t = step('settings', call(1, 0x2d, [(0x10, u(0xffffffff))], k=k))
    ip = lambda x: '.'.join(map(str, reversed(t[x]))) if x in t else None
    print('address %s, DNS %s, MTU %s' % ('given' if ip(0x1e) else 'MISSING', 'given' if ip(0x15) else 'MISSING',
                                          struct.unpack('<I', t[0x29])[0] if 0x29 in t else '?'))
    if ip(0x1e) and ip(0x15):
        open(out, 'w', newline='').write('net pdp_ip%d %s %s\n' % (n, ip(0x1e), ip(0x15)))


if __name__ == '__main__':
    a = [x for x in sys.argv[1:] if x != '--show']
    vals = '--show' in sys.argv
    if a[:1] == ['list']:
        r = ask(b'SQML', b'SQMM')
        for o in range(0, len(r) - 15, 16):
            print('service %x instance %x node %u port %x' % struct.unpack_from('<4I', r, o))
    elif a[:1] == ['status']:
        status()
    elif a[:1] == ['watch']:
        end = time.time() + float(a[1])
        while time.time() < end:
            m = recv()
            show(*m, values=vals) if m else time.sleep(0.05)
    elif a[:1] in (['online'], ['offline']):
        e, t = call(2, 0x2e, [(1, bytes([0 if a[0] == 'online' else 1]))])
        print('ok' if e == 0 else 'error %s' % e)
    elif a[:1] == ['sms'] and len(a) == 2:
        sms(a[1])
    elif a[:1] == ['call'] and len(a) == 2:
        ring(min(float(a[1]), 60))
    elif a[:1] == ['sim']:
        sim()
    elif a[:2] == ['data', 'on'] and len(a) in (3, 4):
        data_on(a[2], int(a[3]) if len(a) == 4 else 0)
    elif a[:2] == ['data', 'off']:
        n = int(a[2]) if len(a) == 3 else 0
        e = struct.unpack('<i', ask(b'SQMT' + struct.pack('<I', (4 + n) << 8 | 1), b'SQMU'))[0]    # its client goes away
        print('closed' if e == 0 else 'error %d' % e)
    elif a[:1] == ['raw']:
        e, t = call(int(a[1], 16), int(a[2], 16), [(int(x.split('=')[0], 16), bytes.fromhex(x.split('=')[1])) for x in a[3:]])
        print('error', e, ' '.join('%02x=%s' % (k, v.hex() if vals else '%dB' % len(v)) for k, v in t.items()))
    else:
        sys.exit(__doc__)
