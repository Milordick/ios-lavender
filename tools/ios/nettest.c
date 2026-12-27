/*
 * sweet-gputest's "net" command: mobile data over a pdp_ip interface (kernel 0340), without CommCenter.
 *     net pdp_ip0 ADDRESS DNS      set the address, add a default route for this interface only,
 *                                  ask DNS for example.com and fetch its front page
 *     net pdp_ip0 off ADDRESS      take the address away
 * tools/sweet-qmi.py "data on" opens the connection and writes the go file. Addresses are not logged.
 */
#include "sgpu.h"
extern int snprintf(char *, unsigned long, const char *, ...);
extern int socket(int, int, int), ioctl(int, unsigned long, ...), close(int);
extern int setsockopt(int, int, int, const void *, unsigned), connect(int, const void *, unsigned);
extern long sendto(int, const void *, unsigned long, int, const void *, unsigned);
extern long recvfrom(int, void *, unsigned long, int, void *, unsigned *);
extern long write(int, const void *, unsigned long);
extern unsigned if_nametoindex(const char *);
extern int *__error(void);
extern uint64_t mach_absolute_time(void);

struct sin { uint8_t len, fam; uint16_t port; uint32_t addr; uint8_t zero[8]; };
struct aliasreq { char name[16]; struct sin addr, dst, mask; };
struct rtmsg {
	uint16_t len; uint8_t ver, type; uint16_t index, pad;
	int32_t flags, addrs, pid, seq, err, use; uint32_t inits, metrics[14];
	struct sin dst;
	struct { uint8_t len, fam; uint16_t index; uint8_t rest[16]; } gw;
	struct sin mask;
};
#define SIOCAIFADDR     0x8040691aul
#define SIOCDIFADDR     0x80206919ul

static const char *
word(const char *p, char *out, unsigned room)
{
	unsigned n = 0;
	while (*p == ' ') {
		p++;
	}
	while (*p > ' ') {
		if (n + 1 < room) {
			out[n++] = *p;
		}
		p++;
	}
	out[n] = 0;
	return p;
}

static uint32_t
ip4(const char *p)                      /* network order; 0 if it is none */
{
	uint8_t b[4] = { 0 };
	for (int i = 0; i < 4; i++) {
		unsigned v = 0, d = 0;
		for (; *p >= '0' && *p <= '9'; p++, d++) {
			v = v * 10 + (unsigned)(*p - '0');
		}
		if (d == 0 || v > 255 || (i < 3 && *p++ != '.')) {
			return 0;
		}
		b[i] = (uint8_t)v;
	}
	return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

static struct sin
sin(uint32_t addr, unsigned port)
{
	struct sin s = { sizeof(s), 2, (uint16_t)(port >> 8 | port << 8), addr, { 0 } };
	return s;
}

static int
bound(int type, unsigned idx)           /* a socket on this interface only, 10 s timeouts */
{
	int s = socket(2, type, 0);
	const long tv[2] = { 10, 0 };
	if (s >= 0) {
		setsockopt(s, 0, 25, &idx, 4);          /* IP_BOUND_IF */
		setsockopt(s, 0xffff, 0x1005, tv, 16);
		setsockopt(s, 0xffff, 0x1006, tv, 16);
	}
	return s;
}

void
net_test(struct sg_device *d, const char *go)
{
	static uint8_t q[] = { 0x51, 0x7e, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
	static const char get[] = "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";
	static uint8_t r[2048];
	char ifn[16], a[24], b[24], t[200];
	word(word(word(go, ifn, sizeof(ifn)), a, sizeof(a)), b, sizeof(b));
	unsigned idx = if_nametoindex(ifn);
	int s = socket(2, 2, 0);
	if (idx == 0 || s < 0) {
		sg_log(d, "net: FAIL no such interface");
		return;
	}
	if (a[0] == 'o') {
		struct aliasreq del = { { 0 }, sin(ip4(b), 0), sin(0, 0), sin(0, 0) };
		for (int i = 0; i < 16; i++) {
			del.name[i] = ifn[i];
		}
		int e = ioctl(s, SIOCDIFADDR, &del);
		snprintf(t, sizeof(t), "net: %s address removed: %s", ifn, e ? "FAIL" : "PASS");
		sg_log(d, t);
		close(s);
		return;
	}
	struct { char name[16]; int16_t flags; uint8_t rest[14]; } fl = { { 0 }, 0, { 0 } };
	for (int i = 0; i < 16; i++) {
		fl.name[i] = ifn[i];
	}
	int f = ioctl(s, 0xc0206911UL, &fl);            /* SIOCGIFFLAGS */
	fl.flags |= 1;
	f = f ? f : ioctl(s, 0x80206910UL, &fl);        /* SIOCSIFFLAGS: up (iOS's configd does this for its own) */
	snprintf(t, sizeof(t), "net: %s up: %s (errno %d)", ifn, f ? "FAIL" : "PASS", f ? *__error() : 0);
	sg_log(d, t);
	uint32_t me = ip4(a), dns = ip4(b);
	struct aliasreq al = { { 0 }, sin(me, 0), sin(me, 0), sin(0xffffffff, 0) };
	for (int i = 0; i < 16; i++) {
		al.name[i] = ifn[i];
	}
	int e = me && dns ? ioctl(s, SIOCAIFADDR, &al) : -1;
	e = e && me && dns && *__error() == 17 ? 0 : e;         /* it has it already */
	snprintf(t, sizeof(t), "net: %s index %u address set: %s (errno %d)", ifn, idx, e ? "FAIL" : "PASS", e ? *__error() : 0);
	sg_log(d, t);
	close(s);

	struct rtmsg m = { sizeof(m), 5, 1, (uint16_t)idx, 0, 1 | 0x800 | 0x1000000, 7, 0, 1, 0, 0, 0, { 0 },
		sin(0, 0), { 20, 18, (uint16_t)idx, { 0 } }, sin(0, 0) };      /* up, static, this interface only */
	s = socket(17, 3, 0);
	e = write(s, &m, sizeof(m)) == sizeof(m) ? 0 : *__error();
	close(s);
	snprintf(t, sizeof(t), "net: route for the interface: %s (errno %d)", e && e != 17 ? "FAIL" : "PASS", e);
	sg_log(d, t);

	struct sin to = sin(dns, 53);
	uint32_t host = 0;
	s = bound(2, idx);
	for (int k = 0; k < 3 && host == 0; k++) {
		uint64_t t0 = mach_absolute_time();
		long n = sendto(s, q, sizeof(q), 0, &to, sizeof(to));
		int e1 = n < 0 ? *__error() : 0;
		n = n < 0 ? n : recvfrom(s, r, sizeof(r), 0, 0, 0);
		uint64_t ms = (mach_absolute_time() - t0) / 24000;
		if (n >= 12 + 17 + 16) {        /* first A record: name, type 1, class, ttl, length 4 */
			for (long i = 29; i + 16 <= n;) {
				unsigned l = r[i + 10] << 8 | r[i + 11];
				if (r[i + 3] == 1 && l == 4) {
					host = r[i + 12] | r[i + 13] << 8 | r[i + 14] << 16 | (uint32_t)r[i + 15] << 24;
					break;
				}
				i += 12 + l;
			}
		}
		snprintf(t, sizeof(t), "net: DNS try %d: %ld bytes in about %llu ms, send errno %d: %s", k + 1, n, (unsigned long long)ms, e1, host ? "PASS" : "FAIL");
		sg_log(d, t);
	}
	close(s);
	if (host == 0) {
		return;
	}
	to = sin(host, 80);
	s = bound(1, idx);
	e = connect(s, &to, sizeof(to)) ? *__error() : 0;
	long total = 0, n = 0;
	if (e == 0 && write(s, get, sizeof(get) - 1) > 0) {
		while ((n = recvfrom(s, r, sizeof(r) - 1, 0, 0, 0)) > 0) {
			if (total == 0) {
				r[n < 15 ? n : 15] = 0;
				snprintf(t, sizeof(t), "net: example.com says: %s", (char *)r);
				sg_log(d, t);
			}
			total += n;
		}
	}
	close(s);
	snprintf(t, sizeof(t), "net: web page over mobile data: %ld bytes, errno %d: %s", total, e, total > 0 ? "PASS" : "FAIL");
	sg_log(d, t);
}
