#!/usr/bin/env python3
"""The phone as an iPhone on USB (kernel 0352), and what its lockdownd says.

    python tools/sweet-usb.py                    # state
    python tools/sweet-usb.py iphone SERIAL [keep]   # until the next start; back to plain after 90 s without network
    python tools/sweet-usb.py plain | keep
    python tools/sweet-usb.py devices            # what Apple's service on this PC sees
    python tools/sweet-usb.py ask KEY...         # lockdownd's values, through Apple's service on this PC
    python tools/sweet-usb.py serial             # is the USB serial number the phone's own (its UDID)? sets it if not

SERIAL should be the phone's UDID: iTunes knows a phone by it. Values that name the phone are printed as lengths only.
"""
import plistlib, socket, struct, sys

PHONE, MUXD = ('192.168.7.2', 5142), ('127.0.0.1', 27015)
SECRET = ('Unique', 'Serial', 'Address', 'Identity', 'Number', 'ECID', 'ChipID', 'Key', 'Name')


def cmd(text):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(3)
    s.sendto(b'SCMD' + text.encode(), PHONE)
    try:
        return s.recv(2048)[4:].decode(errors='replace')
    except OSError as e:
        return 'no answer (%s)' % e


def rx(s, n):
    b = b''
    while len(b) < n:
        x = s.recv(n - len(b))
        if not x:
            raise EOFError('closed after %d bytes' % len(b))
        b += x
    return b


def muxd(req):
    s = socket.create_connection(MUXD, 5)
    s.settimeout(10)
    p = plistlib.dumps(dict(req, ClientVersionString='sweet-usb', ProgName='sweet-usb', kLibUSBMuxVersion=3))
    s.sendall(struct.pack('<4I', 16 + len(p), 1, 8, 1) + p)
    n = struct.unpack('<4I', rx(s, 16))[0]
    return s, plistlib.loads(rx(s, n - 16))


def devices():
    return muxd({'MessageType': 'ListDevices'})[1].get('DeviceList', [])


def lockdown(dev, port=62078):
    s, r = muxd({'MessageType': 'Connect', 'DeviceID': dev, 'PortNumber': socket.htons(port)})
    if r.get('Number') != 0:
        sys.exit('connect: error %s' % r.get('Number'))
    return s


def ask(s, req):
    p = plistlib.dumps(dict(req, Label='sweet-usb'))
    s.sendall(struct.pack('>I', len(p)) + p)
    return plistlib.loads(rx(s, struct.unpack('>I', rx(s, 4))[0]))


def ours():
    for d in devices():
        p = d['Properties']
        if p.get('ConnectionType') == 'USB' and p.get('ProductID') == 0x12a8:
            return d
    sys.exit('Apple\'s service sees no phone')


def value(s, key):
    r = ask(s, {'Request': 'GetValue', 'Key': key})
    return r.get('Value', 'error: %s' % r.get('Error'))


if __name__ == '__main__':
    a = sys.argv[1:]
    if not a or a[0] in ('iphone', 'plain', 'keep'):
        print(cmd(('usb ' + ' '.join(a)).strip()))
    elif a[0] == 'devices':
        for d in devices():
            p = d['Properties']
            print('device %s: %s, product 0x%x, speed %s, serial of %d characters' % (d['DeviceID'], p.get('ConnectionType'),
                  p.get('ProductID', 0), p.get('ConnectionSpeed'), len(p.get('SerialNumber', ''))))
        print('%d devices' % len(devices()))
    elif a[0] == 'ask':
        s = lockdown(ours()['DeviceID'])
        print(ask(s, {'Request': 'QueryType'}))
        for k in a[1:]:
            v = value(s, k)
            print('%s: %s' % (k, '%d long' % len(v) if any(x in k for x in SECRET) and hasattr(v, '__len__') and not str(v).startswith('error') else v))
    elif a[0] == 'serial':
        d = ours()
        s = lockdown(d['DeviceID'])
        u = value(s, 'UniqueDeviceID')
        if u.startswith('error'):
            sys.exit(u)
        if u.replace('-', '') == d['Properties']['SerialNumber'].replace('-', ''):
            print('it is')
        else:
            open(sys.argv[2] if len(sys.argv) > 2 else 'usb-iphone.txt', 'w').write(u)
            print('it was not; the right one is written to the file')
    else:
        sys.exit(__doc__)
