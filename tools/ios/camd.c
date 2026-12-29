/*
 * sweet-camd: runs the camera (kernel 0390, AppleH10CamIn client 'swcm'). iOS's camera service talks to a driver of Apple's camera
 * processor; the kernel hands on what it asks. This program sets up sensor, receiver, decoder, router and picture front end (the
 * order found with tools/sweet-cam.py), turns each raw picture into the format of iOS's buffers and hands them back.
 * Wiring, register tables and answers: /private/var/sweet-camera.conf (tools/mkcamera.py). Log: /private/var/sweet-camd.log.
 */
#include <mach/mach_time.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include "scale.h"

/* launchd ends unknown programs at 6 MB, whatever their job says. Command 7, SET_MEMLIMIT_PROPERTIES {active, flags, inactive, flags} */
extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);

static io_connect_t cam;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool show = true;

/* the card is slow: lines wait in memory for a thread of their own */
static char pending[1 << 18];
static size_t npending;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say(const char *f, ...)
{
	static uint32_t lines;
	char t[1024];
	va_list a;
	int n = snprintf(t, sizeof(t), "%9.3f ", clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9);
	va_start(a, f);
	n += vsnprintf(t + n, sizeof(t) - (size_t)n - 1, f, a);
	va_end(a);
	n = n > (int)sizeof(t) - 2 ? (int)sizeof(t) - 2 : n;
	t[n++] = '\n';
	pthread_mutex_lock(&log_lock);
	if (lines++ < 6000 && npending + (size_t)n <= sizeof(pending)) {
		memcpy(pending + npending, t, (size_t)n);
		npending += (size_t)n;
	}
	pthread_mutex_unlock(&log_lock);
}

static void *
writer(void *arg)
{
	static char t[sizeof(pending)];
	(void)arg;
	pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
	for (;;) {
		pthread_mutex_lock(&log_lock);
		const size_t n = npending;
		memcpy(t, pending, n);
		npending = 0;
		pthread_mutex_unlock(&log_lock);
		if (n != 0) {
			(void)write(STDOUT_FILENO, t, n);
		}
		usleep(300000);
	}
	return NULL;
}

/* ---- settings ---- */

struct reg { uint32_t reg, val, ms; };
struct mode { uint32_t w, h, line, frame, kbit; struct reg *r; uint32_t n; };
static struct {
	uint32_t port, lanes, bus, addr, wide, clkcmd, clkbr, clkpin, reset, high[2], vdig;
	uint32_t lines, gain, one, most, spare;
	char order[8];
	struct reg init[1024];
	uint32_t ninit, nmodes;
	struct mode mode[8];
	uint32_t lensbus, lens, low, high_, nlens;      /* the focus motor: its positions are 10 bits in registers 3 and 4 */
	struct reg lensinit[16];
	struct { double r, b; } white[8];               /* red/green and blue/green of white paper, from blue to yellow light */
	struct { double r, m[9]; } matrix[4];           /* sensor's colours -> sRGB in the light with that red/green */
	uint32_t nwhite, nmatrix;
} conf;

static bool
answer(uint32_t op, uint32_t off, const char *hex)
{
	struct { uint32_t op, off; uint8_t d[256]; } a = { op, off, { 0 } };
	size_t n = 0;
	for (unsigned v; n < sizeof(a.d) && sscanf(hex + 2 * n, "%2x", &v) == 1; n++) {
		a.d[n] = (uint8_t)v;
	}
	return IOConnectCallStructMethod(cam, 5, &a, 8 + n, NULL, NULL) == 0;
}

static bool
settings(void)
{
	FILE *f = fopen("/private/var/sweet-camera.conf", "r");
	char l[700], hex[520];
	struct reg r;
	struct mode *m = NULL;
	uint32_t op, off;
	while (f != NULL && fgets(l, sizeof(l), f) != NULL) {
		if (sscanf(l, "sensor %u %u %x %x %u", &conf.port, &conf.lanes, &conf.bus, &conf.addr, &conf.wide) == 5 ||
		    sscanf(l, "clock %x %x %u", &conf.clkcmd, &conf.clkbr, &conf.clkpin) == 3 ||
		    sscanf(l, "pins %u %u %u %x", &conf.reset, &conf.high[0], &conf.high[1], &conf.vdig) == 4 ||
		    sscanf(l, "expose %x %x %x %x %u %7s", &conf.lines, &conf.gain, &conf.one, &conf.most, &conf.spare, conf.order) == 6) {
			continue;
		}
		double d[10];
		if (sscanf(l, "lens %x %x %u %u", &conf.lensbus, &conf.lens, &conf.low, &conf.high_) == 4) {
			continue;
		}
		if (sscanf(l, "l %x %x %u", &r.reg, &r.val, &r.ms) == 3 && conf.nlens < 16) {
			conf.lensinit[conf.nlens++] = r;
			continue;
		}
		if (sscanf(l, "white %lf %lf", d, d + 1) == 2 && conf.nwhite < 8) {
			conf.white[conf.nwhite].r = d[0];
			conf.white[conf.nwhite++].b = d[1];
			continue;
		}
		if (sscanf(l, "matrix %lf %lf %lf %lf %lf %lf %lf %lf %lf %lf", d, d + 1, d + 2, d + 3, d + 4, d + 5, d + 6, d + 7, d + 8, d + 9) == 10 &&
		    conf.nmatrix < 4) {
			conf.matrix[conf.nmatrix].r = d[0];
			memcpy(conf.matrix[conf.nmatrix++].m, d + 1, 9 * sizeof(d[0]));
			continue;
		}
		if (sscanf(l, "answer %x %x %511s", &op, &off, hex) == 3) {
			if (!answer(op, off, hex)) {
				say("answer %x: refused", op);
			}
		} else if (sscanf(l, "i %x %x %u", &r.reg, &r.val, &r.ms) == 3 && conf.ninit < 1024) {
			conf.init[conf.ninit++] = r;
		} else if (strncmp(l, "mode ", 5) == 0 && conf.nmodes < 8) {
			m = &conf.mode[conf.nmodes++];
			m->r = calloc(1024, sizeof(r));
			(void)sscanf(l, "mode %u %u %u %u %u", &m->w, &m->h, &m->line, &m->frame, &m->kbit);
		} else if (m != NULL && m->n < 1024 && sscanf(l, "r %x %x %u", &r.reg, &r.val, &r.ms) == 3) {
			m->r[m->n++] = r;
		}
	}
	if (f != NULL) {
		fclose(f);
	}
	say("settings: %u modes, %u start-up registers, lens %x, %u whites, %u matrices", conf.nmodes, conf.ninit, conf.lens, conf.nwhite, conf.nmatrix);
	return conf.nmodes != 0;
}

/* ---- the hardware ---- */

enum { MMCC = 0xc8c0000, TLMM = 0x3100000, TLMM_N = 0x3900000, FRONT = 0xca10000, ROUTER = 0xca31000, SMMU = 0xcd00000, REGULATOR = 0x616f646c };
static char reply[2048];

static const char *
command(const char *f, ...)
{
	char t[2048];
	va_list a;
	va_start(a, f);
	vsnprintf(t, sizeof(t), f, a);
	va_end(a);
	size_t n = sizeof(reply);
	reply[0] = 0;
	if (IOConnectCallStructMethod(cam, 0, t, strlen(t) + 1, reply, &n) != 0) {
		strlcpy(reply, "the kernel refuses", sizeof(reply));
	}
	return reply;
}

static uint32_t
rd(uint32_t pa)
{
	return (uint32_t)strtoul(command("r %x", pa), NULL, 16);
}

/* how: 'w' write, 's' set bits, 'c' clear bits; pairs of address and value */
static void
put(char how, unsigned n, const uint32_t *p)
{
	for (unsigned i = 0; i < n; i += 100) {
		char t[2048];
		int at = snprintf(t, sizeof(t), "%c", how);
		for (unsigned k = i; k < n && k < i + 100; k += 2) {
			at += snprintf(t + at, sizeof(t) - (size_t)at, " %x %x", p[k], p[k + 1]);
		}
		if (strncmp(command("%s", t), "ok", 2) != 0) {
			say("%.40s...: %s", t, reply);
		}
	}
}
#define WR(...)  put('w', sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ })
#define SET(...) put('s', sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ })
#define CLR(...) put('c', sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ })

static bool
until(uint32_t pa, uint32_t mask, uint32_t want, const char *what)
{
	uint32_t v = 0;
	for (int i = 0; i < 200; i++) {
		if (((v = rd(pa)) & mask) == want) {
			return true;
		}
	}
	say("%s: %08x", what, v);
	return false;
}

static void
branch(uint32_t off, bool on)
{
	put(on ? 's' : 'c', 2, (uint32_t[]){ MMCC + off, 1 });
	if (on) {
		(void)until(MMCC + off, 1u << 31, 0, "clock");
	}
}

static void
gdsc(uint32_t off)
{
	CLR(MMCC + off, 1);
	(void)until(MMCC + off, 1u << 31, 1u << 31, "power switch");
}

static void
rate(uint32_t off, uint32_t src, uint32_t div2, uint32_t m, uint32_t n)
{
	WR(MMCC + off + 8, m, MMCC + off + 12, ~(n - m) & 0xff, MMCC + off + 16, ~n & 0xff,
	    MMCC + off + 4, src << 8 | (div2 > 1 ? div2 - 1 : 0) | (m ? 2 << 12 : 0));
	SET(MMCC + off, 1);
	(void)until(MMCC + off, 1, 0, "root clock");
}

static void
pin(uint32_t g, uint32_t func, int out, uint32_t pull, uint32_t drive)
{
	const uint32_t base = (g == 62 ? TLMM_N : TLMM) + 0x1000 * g;
	if (out >= 0) {
		WR(base + 4, out ? 2 : 0);
	}
	WR(base, pull | func << 2 | drive << 6 | (out >= 0 ? 0x200 : 0));
}

static bool
i2c(const struct reg *r, uint32_t n)
{
	for (uint32_t i = 0; i < n;) {
		char t[2048];
		int at = snprintf(t, sizeof(t), "iw %x %x 2 %x", conf.bus, conf.addr, conf.wide);
		uint32_t ms = 0;
		for (uint32_t k = 0; i < n && k < 60 && ms == 0; k++, i++) {
			at += snprintf(t + at, sizeof(t) - (size_t)at, " %x %x", r[i].reg, r[i].val);
			ms = r[i].ms;
		}
		if (strncmp(command("%s", t), "ok", 2) != 0) {
			say("sensor: %s", reply);
			return false;
		}
		usleep(1000 * ms);
	}
	return true;
}

static void
sensor_power(bool on)
{
	pin(conf.reset, 0, 0, 0, 0);
	if (!on) {
		branch(conf.clkbr, false);
		pin(conf.clkpin, 0, -1, 1, 0);
		command("p %x 44 0", conf.vdig);
		pin(conf.high[0], 0, 0, 0, 0);
		pin(conf.high[1], 0, 0, 0, 0);
		return;
	}
	command("v 69786d6d 0 7a484b %x", 406000);
	branch(0x5024, true);
	gdsc(0x34a0);
	branch(0x3484, true);
	branch(0x348c, true);
	rate(0x3300, 6, 16, 0, 0);
	branch(0x3348, true);
	branch(0x3344, true);
	for (uint32_t g = 36; g < 40; g++) {
		pin(g, 1, -1, 3, 0);
	}
	say("I2C controller: %s", command("i"));
	pin(conf.high[0], 0, 1, 0, 0);
	pin(conf.high[1], 0, 1, 0, 0);
	static const uint8_t p[][2] = { { 0x40, 1 }, { 0x41, 0 }, { 0x42, 5 }, { 0x44, 0x80 }, { 0x45, 1 }, { 0x46, 0x80 } };
	for (unsigned i = 0; i < 6; i++) {
		command("p %x %x %x", conf.vdig, p[i][0], p[i][1]);
	}
	command("v %x b 7675 %x", REGULATOR, 1800000);
	command("v %x b 6e657773 1", REGULATOR);
	usleep(5000);
	pin(conf.clkpin, 1, -1, 0, 1);
	if ((rd(MMCC + 0x190) & 0x80000001) != 0x80000001) {            /* the PLL for its clock */
		SET(MMCC + 0x190, 2);
		SET(MMCC + 0x190, 4);
		(void)until(MMCC + 0x190, 1u << 31, 1u << 31, "PLL");
		SET(MMCC + 0x190, 1);
	}
	rate(conf.clkcmd, 3, 2, 1, 24);
	branch(conf.clkbr, true);
	usleep(5000);
	pin(conf.reset, 0, 1, 0, 0);
	usleep(20000);
}

static const uint32_t decoder_clocks[3][3] = { { 0x30bc, 0x30b4, 0x30d4 }, { 0x3128, 0x3124, 0x3144 }, { 0x3188, 0x3184, 0x31a4 } };

static void
receive(void)
{
	static const uint32_t dec[3] = { 0x3090, 0x3100, 0x3160 }, tim[3] = { 0x3000, 0x3030, 0x3060 };
	const uint32_t p = conf.port, *d = decoder_clocks[p];
	SET(MMCC + 0x1f0, 1);
	(void)until(MMCC + 0xc000, 1u << 31, 1u << 31, "MMPLL0");
	branch(0xe004, true);
	branch(0xe008, true);
	branch(0x3224, true);
	gdsc(0x3664);
	rate(dec[p], 1, 4, 0, 0);
	rate(tim[p], 5, 6, 0, 0);
	rate(0x3800, 1, 6, 0, 0);
	rate(0x3600, 1, 4, 0, 0);
	const uint32_t b[] = { d[0], d[1], d[1] + 0x30, d[2], 0x3024 + 0x30 * p, 0x3740 + 4 * p, 0x3730 + 4 * p, 0x374c,
		0x36a8, 0x3704, 0x36b8, 0x3668, 0x36bc, 0x3720, 0x3c3c };
	for (unsigned i = 0; i < sizeof(b) / 4; i++) {
		branch(b[i], true);
	}
}

static void
receiver_off(void)
{
	const uint32_t p = conf.port, *d = decoder_clocks[p], v = FRONT;
	WR(ROUTER + 0x248, 0);
	usleep(100000);
	WR(ROUTER + 0x248, 2 << 8);
	WR(v + 0xcec, 1, v + 0x4ac, 2);
	usleep(20000);
	WR(v + 0x60, 1 << 8, v + 0x68, 0xffffffff, v + 0x58, 1, v + 0x400, 1);
	(void)until(v + 0x70, 1 << 8, 1 << 8, "front end bus halt");
	WR(v + 0x400, 0, v + 0x84, 0, v + 0x5c, 0, v + 0x60, 0, v + 0x18, 0x3ff);
	WR(0xca30010 + 0x400 * p, 0x7fff, ROUTER + 8, 0x000f1fff, 0xc824000 + 0x1000 * p + 0x818, 0);
	usleep(5000);
	const uint32_t b[] = { 0x3c3c, 0x3720, 0x36bc, 0x3668, 0x36b8, 0x3704, 0x36a8, 0x374c, 0x3730 + 4 * p, 0x3740 + 4 * p,
		0x3024 + 0x30 * p, d[2], d[1] + 0x30, d[1], d[0] };
	for (unsigned i = 0; i < sizeof(b) / 4; i++) {
		branch(b[i], false);
	}
	CLR(MMCC + 0x1f0, 1);
}

static void
receiver_on(const struct mode *m, uint32_t ping, uint32_t pong)
{
	const uint32_t p = conf.port, n = conf.lanes, b = 0xc824000 + 0x1000 * p, d = 0xca30000 + 0x400 * p, i = ROUTER, v = FRONT;
	const uint32_t settle = (uint32_t)((85000 + 6000000000ull / m->kbit) / 5000 - 6);
	/* receiver */
	WR(0xca00120 + 4 * p, p);
	WR(b + 0x800, 1);
	usleep(6000);
	WR(b + 0x800, 0, b + 0x814, 0x80 | (n == 4 ? 0x55 : 5), b + 0x818, 1, b + 0x81c, 2, b + 0x800, 0);
	for (uint32_t k = 0; k <= n; k++) {
		const uint32_t o = b + 0x100 * (k < n ? 2 * k : 7);
		WR(o, 0xd7, o + 4, 8, o + 8, settle, o + 0x10, 0x52, o + 0x2c, 1, o + 0x30, 2, o + 0x34, 3, o + 0x38, 1, o + 0x1c, 0xa,
		    o + 0x3c, 0xb8);
	}
	WR(b + 0x700, 0xc0, b + 0x70c, 0xa5, b + 0x728, 4);
	for (uint32_t k = 11; k < 22; k++) {
		WR(b + 0x800 + 4 * k, 0);
	}
	/* the front ends' streams go through the SMMU untranslated */
	WR(SMMU + 0x1010, 0x10003, SMMU + 0x24000, 0);
	for (uint32_t k = 0; k < 4; k++) {
		WR(SMMU + 0xc04 + 4 * k, 4, SMMU + 0x804 + 4 * k, 1u << 31 | (0xc00 + k));
	}
	/* decoder: 10 bits, passed on as they come; router */
	WR(d + 0x10, 0x7fff);
	usleep(2000);
	WR(d + 4, (n - 1) | 0x3210 << 4, d + 8, p << 17 | 9);
	WR(d + 0x14, 0x2b, d + 0x24, 3 | 2 << 4, d + 0x64, 0x7fffffff, d + 0x68, 0x7fffffff);
	WR(0xca00028, (rd(0xca00028) & ~0xfu) | p);
	WR(i + 8, 0x000f1fff);
	usleep(2000);
	WR(i + 0x244, (rd(i + 0x244) & ~0x30u) | p << 4, i + 0x264, 1, i + 0x208, 0x02492000, i + 0x230, 0x02492000, i + 0x1c, 1);
	/* front end 0 */
	WR(v + 0x5c, 1u << 31, v + 0x18, 0x3ff);
	usleep(2000);
	WR(v + 0x64, 0xffffffff, v + 0x68, 0xffffffff, v + 0x58, 1);
	WR(v + 0x5c, 1u << 31 | 1 << 8 | 1 << 5, v + 0x60, 1 << 7 | 1 << 8 | 1 << 9 | 1 << 29);
	WR(v + 0x84, 0x101);
	for (uint32_t k = 0; k < 8; k++) {
		WR(v + 0x404 + 4 * k, k < 3 ? 0xaaa5aaa5 : k == 3 ? 0xaa55aaa5 : k < 7 ? 0xaa55aa55 : 0x0005aa55);
	}
	for (uint32_t k = 0; k < 17; k++) {
		WR(v + 0x424 + 4 * k, k < 16 ? 0xcccc1111 : 0x110);
	}
	WR(v + 0xc4, 0xffffffff, v + 0xb4, 31 << 2, v + 0xa4, ping, v + 0xac, pong);
	SET(v + 0x46c, 3);
	SET(v + 0x46c, 4);
	SET(v + 0x90, 0xc << 8);
	WR(v + 0xc8, 0xffffffff);
	CLR(v + 0x46c, 0xf0);
	WR(v + 0xb8, 682);
	SET(v + 0xb4, 2);
	WR(v + 0xcec, 2);
	WR(v + 0x80, 1);
	WR(v + 0x4ac, 2);
	WR(ROUTER + 0x248, 1 << 8);
}

/* ---- iOS's buffers ---- */

#define POOLS 32
#define FREE  64
static struct pool { uint32_t id, n, given, w, h, fmt, planes; IOSurfaceRef free[FREE]; } pools[POOLS];
static uint32_t npools;
static int want = -1;                                   /* the camera is to run */

static void
take(const uint8_t *b)
{
	uint32_t v[14], i;
	memcpy(v, b, sizeof(v));
	IOSurfaceRef s = IOSurfaceLookup(v[4]);
	if (s == NULL) {
		say("buffer %u: no such surface", v[4]);
		return;
	}
	for (i = 0; i < npools && pools[i].id != v[8]; i++) {
	}
	if (i == POOLS) {
		CFRelease(s);
		return;
	}
	struct pool *p = &pools[i];
	if (i == npools) {
		npools++;
	}
	if (p->given++ == 0) {
		p->id = v[8];
		p->w = (uint32_t)IOSurfaceGetWidth(s);
		p->h = (uint32_t)IOSurfaceGetHeight(s);
		p->fmt = IOSurfaceGetPixelFormat(s);
		p->planes = (uint32_t)IOSurfaceGetPlaneCount(s);
		say("pool %x: %u x %u, format %08x '%c%c%c%c', %u planes, %zu bytes; words %x %x %x %x %x %x %x %x", p->id, p->w, p->h, p->fmt,
		    p->fmt >> 24, p->fmt >> 16 & 255, p->fmt >> 8 & 255, p->fmt & 255, p->planes, IOSurfaceGetAllocSize(s),
		    v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12]);
	}
	if (p->given <= 20) {
		say("  buffer %u for pool %x: surface %u, words %x %x %x %x %x %x %x %x %x", p->given, p->id, v[4], v[5], v[6], v[7], v[8], v[9],
		    v[10], v[11], v[12], v[13]);
	}
	if (p->n < FREE) {
		p->free[p->n++] = s;
	} else {
		CFRelease(s);
	}
}

/* iOS stopped the camera: it gives all buffers again at the next start; an old one is unknown to it and its picture lost */
static void
forget(void)
{
	pthread_mutex_lock(&lock);
	for (uint32_t i = 0; i < npools; i++) {
		while (pools[i].n != 0) {
			CFRelease(pools[i].free[--pools[i].n]);
		}
		pools[i].given = 0;
	}
	pthread_mutex_unlock(&lock);
}

/* ---- raw picture -> 420f ---- */

#define BLACK 64                                        /* of 1023 */
/* parts of the picture (0...1): what is measured (op 0x815, with zoom only the middle), and after a tap what the finger pointed at */
struct area { double x, y, w, h; };
static struct area view = { 0, 0, 1, 1 }, bright, sharp;
static uint32_t aim = 3;                                /* op 0x8206: 3 focus by itself, 2 where the finger pointed, else leave it */
static double balance[3] = { 1.8, 1, 1.6 };
static int32_t gains[3], matrix[9];                     /* 1024 = 1 */
static uint8_t gamma8[1024];
static double means[3];                                 /* measured, over black, of 1023 */
static uint8_t *luma, *chroma;                          /* Y; Cb and Cr */
static uint32_t across, down;                           /* their size */
static bool every;                                      /* a photo: colours for each 2 x 2 points; else for each point */
static int at_red, at_blue, at_g0, at_g1;               /* places in a square of 2 x 2 points */

static void
curves(void)
{
	const double full = 1023.0 / (1023 - BLACK);
	for (int c = 0; c < 3; c++) {
		gains[c] = (int32_t)(1024 * full * balance[c] / balance[1] + 0.5);
	}
	/* the matrix for the light, between those of the two nearest */
	const double at = balance[1] / balance[0];
	double m[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	if (conf.nmatrix != 0) {
		uint32_t k = 0;
		while (k + 1 < conf.nmatrix && conf.matrix[k + 1].r < at) {
			k++;
		}
		const uint32_t n = k + 1 < conf.nmatrix ? k + 1 : k;
		double f = n != k ? (at - conf.matrix[k].r) / (conf.matrix[n].r - conf.matrix[k].r) : 0;
		f = f < 0 ? 0 : f > 1 ? 1 : f;
		for (int i = 0; i < 9; i++) {
			m[i] = conf.matrix[k].m[i] * (1 - f) + conf.matrix[n].m[i] * f;
		}
	}
	for (int i = 0; i < 9; i++) {
		matrix[i] = (int32_t)(1024 * m[i] + (m[i] < 0 ? -0.5 : 0.5));
	}
	for (int i = 0; i < 1024 && gamma8[1023] == 0; i++) {
		const double x = i / 1023.0;
		gamma8[i] = (uint8_t)(255 * (x < 0.018 ? 4.5 * x : 1.099 * __builtin_pow(x, 0.45) - 0.099) + 0.5);
	}
	for (int i = 0; i < 4; i++) {
		at_red = conf.order[i] == 'R' ? i : at_red;
		at_blue = conf.order[i] == 'B' ? i : at_blue;
	}
	at_g0 = conf.order[0] == 'G' ? 0 : 1;
	at_g1 = conf.order[2] == 'G' ? 2 : 3;
}

/* a line of the sensor: packed 10 bits, four high bytes and one with the low bits */
static void
unpack(uint16_t *restrict o, const uint8_t *restrict p, uint32_t w)
{
	for (uint32_t x = 0; x + 3 < w; x += 4, p += 5) {
		const uint32_t low = p[4];
		o[x] = (uint16_t)(p[0] << 2 | (low & 3));
		o[x + 1] = (uint16_t)(p[1] << 2 | (low >> 2 & 3));
		o[x + 2] = (uint16_t)(p[2] << 2 | (low >> 4 & 3));
		o[x + 3] = (uint16_t)(p[3] << 2 | low >> 6);
	}
}

static inline int32_t
within(int32_t v)
{
	return v < 0 ? 0 : v > 1023 ? 1023 : v;
}

/* a line of points: white made white, the sensor's colours turned into sRGB, the curve of a screen; o: three lines of 8 bits */
static void
finish(const uint16_t *restrict r, const uint16_t *restrict g, const uint16_t *restrict b, uint8_t *restrict R, uint8_t *restrict G, uint8_t *restrict B, uint32_t n)
{
	enum { N = 256 };
	int32_t t[3][N];
	const int32_t *M = matrix;
	for (uint32_t x = 0; x < n; x += N) {
		const uint32_t k = n - x < N ? n - x : N;
		for (uint32_t i = 0; i < k; i++) {
			const int32_t a = within((r[x + i] - BLACK) * gains[0] >> 10), c = within((g[x + i] - BLACK) * gains[1] >> 10),
			    e = within((b[x + i] - BLACK) * gains[2] >> 10);
			t[0][i] = within((M[0] * a + M[1] * c + M[2] * e) >> 10);
			t[1][i] = within((M[3] * a + M[4] * c + M[5] * e) >> 10);
			t[2][i] = within((M[6] * a + M[7] * c + M[8] * e) >> 10);
		}
		for (uint32_t i = 0; i < k; i++) {
			R[x + i] = gamma8[t[0][i]];
			G[x + i] = gamma8[t[1][i]];
			B[x + i] = gamma8[t[2][i]];
		}
	}
}

/* full range BT.601 as iOS's 420f has it */
static void
brightness(uint8_t *restrict y, const uint8_t *restrict r, const uint8_t *restrict g, const uint8_t *restrict b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		y[i] = (uint8_t)((uint16_t)(r[i] * 77 + g[i] * 150 + b[i] * 29 + 128) >> 8);
	}
}

static void
colour(uint8_t *restrict c, const uint8_t *restrict r, const uint8_t *restrict g, const uint8_t *restrict b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {              /* 32896 = 128.5 * 256; the factors leave them within 0...65535 */
		c[2 * i] = (uint8_t)((uint16_t)(32895 - 43 * r[i] - 84 * g[i] + 127 * b[i]) >> 8);
		c[2 * i + 1] = (uint8_t)((uint16_t)(32895 + 127 * r[i] - 106 * g[i] - 21 * b[i]) >> 8);
	}
}

#define WIDEST 4096
enum { BANDS = 8 };

/* the preview: one point for each 2 x 2 sensor points */
static void
develop(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride)
{
	across = w / 2;
	down = h / 2;
	every = false;
	dispatch_apply(BANDS, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t band) {
		uint16_t two[2][WIDEST], c[3][WIDEST / 2];
		uint8_t o[3][WIDEST / 2];
		for (uint32_t y = (uint32_t)(down * band / BANDS); y < down * (band + 1) / BANDS; y++) {
			unpack(two[0], raw + 2 * y * stride, w);
			unpack(two[1], raw + (2 * y + 1) * stride, w);
			const uint16_t *R = two[at_red / 2] + at_red % 2, *B = two[at_blue / 2] + at_blue % 2, *G0 = two[0] + at_g0, *G1 = two[1] + at_g1 % 2;
			for (uint32_t x = 0; x < across; x++) {
				c[0][x] = R[2 * x];
				c[1][x] = (uint16_t)((G0[2 * x] + G1[2 * x] + 1) / 2);
				c[2][x] = B[2 * x];
			}
			finish(c[0], c[1], c[2], o[0], o[1], o[2], across);
			brightness(luma + y * across, o[0], o[1], o[2], across);
			colour(chroma + 2 * y * across, o[0], o[1], o[2], across);
		}
	});
}

/*
 * A photo: every point. Green where the sensor has none comes from its neighbours along the smoother direction, helped by the
 * point's own colour; red and blue from their difference to green, which changes slowly.
 */
static void
develop_photo(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride)
{
	across = w;
	down = h;
	uint16_t *s = malloc(2ul * w * h), *g = malloc(2ul * w * h);
	if (s == NULL || g == NULL) {
		free(s);
		free(g);
		develop(raw, w, h, stride);
		return;
	}
	every = true;
	const dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
	dispatch_apply(BANDS, q, ^(size_t band) {
		for (uint32_t y = (uint32_t)(h * band / BANDS); y < h * (band + 1) / BANDS; y++) {
			unpack(s + y * w, raw + y * stride, w);
		}
	});
	dispatch_apply(BANDS, q, ^(size_t band) {
		for (uint32_t y = (uint32_t)(h * band / BANDS); y < h * (band + 1) / BANDS; y++) {
			const uint16_t *l = s + y * w;
			uint16_t *o = g + y * w;
			memcpy(o, l, 2 * w);
			if (y < 2 || y + 2 >= h) {
				for (uint32_t x = 0; x < w; x++) {
					o[x] = l[(x & ~1u) + (y % 2 ? at_g1 % 2 : at_g0)];
				}
				continue;
			}
			const uint32_t first = 1 - (uint32_t)(y % 2 ? at_g1 % 2 : at_g0);       /* the points that are not green */
			const uint16_t *u = l - w, *d = l + w, *uu = l - 2 * w, *dd = l + 2 * w;
			for (uint32_t x = first + 2; x + 2 < w; x += 2) {
				const int32_t ch = 2 * l[x] - l[x - 2] - l[x + 2], cv = 2 * l[x] - uu[x] - dd[x];
				const int32_t eh = abs(l[x - 1] - l[x + 1]) + abs(ch), ev = abs(u[x] - d[x]) + abs(cv);
				const int32_t vh = (l[x - 1] + l[x + 1]) / 2 + ch / 4, vv = (u[x] + d[x]) / 2 + cv / 4;
				o[x] = (uint16_t)within(eh < ev ? vh : ev < eh ? vv : (vh + vv) / 2);
			}
			o[first] = l[first + 1];
			o[w - 2 + first] = l[w - 3 + first];
		}
	});
	dispatch_apply(BANDS, q, ^(size_t band) {
		uint16_t c[2][WIDEST];
		uint8_t o[3][WIDEST], half[3][WIDEST / 2];
		for (uint32_t y = (uint32_t)(h * band / BANDS); y < h * (band + 1) / BANDS; y++) {
			const uint16_t *gl = g + y * w;
			for (int k = 0; k < 2; k++) {           /* red, blue */
				const uint32_t px = (uint32_t)(k ? at_blue : at_red) % 2, py = (uint32_t)(k ? at_blue : at_red) / 2;
				/* the lines above and below that have this colour, and in them the points left and right */
				uint32_t ya = y % 2 == py ? y : y > 0 ? y - 1 : y + 1, yb = y % 2 == py ? y : y + 1 < h ? y + 1 : y - 1;
				const uint16_t *sa = s + ya * w, *ga = g + ya * w, *sb = s + yb * w, *gb = g + yb * w;
				for (uint32_t x = 0; x < w; x++) {
					const uint32_t xa = x % 2 == px ? x : x > 0 ? x - 1 : x + 1, xb = x % 2 == px ? x : x + 1 < w ? x + 1 : x - 1;
					const int32_t e = (sa[xa] - ga[xa]) + (sa[xb] - ga[xb]) + (sb[xa] - gb[xa]) + (sb[xb] - gb[xb]);
					c[k][x] = (uint16_t)within(gl[x] + e / 4);
				}
			}
			finish(c[0], gl, c[1], o[0], o[1], o[2], w);
			brightness(luma + y * w, o[0], o[1], o[2], w);
			if (y % 2 == 0) {
				for (int k = 0; k < 3; k++) {
					for (uint32_t x = 0; x < w / 2; x++) {
						half[k][x] = (uint8_t)((o[k][2 * x] + o[k][2 * x + 1] + 1) / 2);
					}
				}
				colour(chroma + y / 2 * w, half[0], half[1], half[2], w / 2);
			}
		}
	});
	free(s);
	free(g);
}

static void
paint(IOSurfaceRef s)
{
	const uint32_t w = across, h = down;
	if (IOSurfaceGetPlaneCount(s) < 2 || IOSurfaceLock(s, 0, NULL) != 0) {
		return;
	}
	uint8_t *Y = IOSurfaceGetBaseAddressOfPlane(s, 0), *C = IOSurfaceGetBaseAddressOfPlane(s, 1);
	const uint32_t W = (uint32_t)IOSurfaceGetWidthOfPlane(s, 0), H = (uint32_t)IOSurfaceGetHeightOfPlane(s, 0);
	const uint32_t sx = (w << 16) / W, sy = (h << 16) / H, step = sx < sy ? sx : sy;
	const int32_t x0 = (int32_t)(((w << 16) - step * W) / 2), y0 = (int32_t)(((h << 16) - step * H) / 2);
	if (Y != NULL && C != NULL) {
		scale(Y, IOSurfaceGetBytesPerRowOfPlane(s, 0), W, H, luma, w, w, h, x0 + (int32_t)step / 2 - 32768, y0 + (int32_t)step / 2 - 32768, step, step, 1);
		if (every) {                            /* the colours' plane has half as many points: a photo */
			scale(C, IOSurfaceGetBytesPerRowOfPlane(s, 1), W / 2, H / 2, chroma, w, w / 2, h / 2, x0 / 2 + (int32_t)step / 2 - 32768,
			    y0 / 2 + (int32_t)step / 2 - 32768, step, step, 2);
		} else {
			scale(C, IOSurfaceGetBytesPerRowOfPlane(s, 1), W / 2, H / 2, chroma, 2 * w, w, h, x0 + (int32_t)step - 32768,
			    y0 + (int32_t)step - 32768, 2 * step, 2 * step, 2);
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
}

/* exposure: the measured part's brightness; first the time, then the gain */
static uint32_t lines, gain;                            /* as the sensor has them; 0: not told since it was switched on */

static void
expose(const struct mode *m)
{
	static double e = 400;                          /* lines at gain 1 */
	const double mean = means[1], aim = 190, top = m->frame - conf.spare;
	const double k = aim / (mean < 4 ? 4 : mean);
	if (k > 1.1 || k < 0.9) {
		e *= k > 2 ? 1.6 : k < 0.5 ? 0.6 : __builtin_pow(k, 0.5);
	}
	const double most = top * conf.most / conf.one;
	e = e < 4 ? 4 : e > most ? most : e;
	const uint32_t l = (uint32_t)(e < top ? e : top), g = (uint32_t)(e < top ? conf.one : conf.one * e / top);
	if (conf.lines != 0 && (l != lines || g != gain)) {
		(void)i2c((struct reg[]){ { conf.lines, l, 0 }, { conf.gain, g, 0 } }, 2);
		lines = l;
		gain = g;
	}
}

/*
 * Brightness of the measured part, and white: points whose red/green and blue/green are near those of white paper in some light
 * (the maker's list) are taken as white or grey, and their average is made grey. Without such points the last answer stays.
 */
static double from_line;                                /* distance to the line of whites, for the log */

static double
nearest(double r, double b, double *wr, double *wb)
{
	double best = 1e9;
	for (uint32_t i = 0; i + 1 < conf.nwhite; i++) {
		const double dr = conf.white[i + 1].r - conf.white[i].r, db = conf.white[i + 1].b - conf.white[i].b;
		double t = ((r - conf.white[i].r) * dr + (b - conf.white[i].b) * db) / (dr * dr + db * db);
		t = t < 0 ? 0 : t > 1 ? 1 : t;
		const double x = conf.white[i].r + t * dr, y = conf.white[i].b + t * db, d = (r - x) * (r - x) + (b - y) * (b - y);
		if (d < best) {
			best = d;
			*wr = x;
			*wb = y;
		}
	}
	return __builtin_sqrt(best);
}

static void
measure(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride)
{
	uint16_t two[2][WIDEST];
	double all[3] = { 0 }, part[3] = { 0 }, white[3] = { 0 };
	uint32_t n = 0, np = 0, nw = 0;
	const struct area a = aim != 3 && bright.w > 0 ? bright : view;
	const uint32_t x0 = (uint32_t)(a.x * w), x1 = (uint32_t)((a.x + a.w) * w), y0 = (uint32_t)(a.y * h), y1 = (uint32_t)((a.y + a.h) * h);
	for (uint32_t y = 0; y + 16 <= h; y += 16) {
		unpack(two[0], raw + y * stride, w);
		unpack(two[1], raw + (y + 1) * stride, w);
		for (uint32_t x = 0; x + 16 <= w; x += 16) {    /* four squares together: less noise */
			double c[3] = { 0 };
			uint32_t top = 0;
			for (uint32_t k = 0; k < 8; k += 2) {
				const uint32_t R = two[at_red / 2][x + k + at_red % 2], B = two[at_blue / 2][x + k + at_blue % 2], G = two[0][x + k + at_g0];
				c[0] += R;
				c[1] += G;
				c[2] += B;
				top = R > top ? R : top;
				top = G > top ? G : top;
				top = B > top ? B : top;
			}
			for (int i = 0; i < 3; i++) {
				c[i] = c[i] / 4 - BLACK;
				all[i] += c[i];
			}
			n++;
			if (x >= x0 && x < x1 && y >= y0 && y < y1) {
				part[1] += c[1];
				np++;
			}
			if (top < 960 && c[1] > 12 && c[0] > 2 && c[2] > 2) {
				double wr = 0, wb = 0;
				if (nearest(c[0] / c[1], c[2] / c[1], &wr, &wb) < 0.07) {
					for (int i = 0; i < 3; i++) {
						white[i] += c[i];
					}
					nw++;
				}
			}
		}
	}
	for (int i = 0; i < 3; i++) {
		means[i] = all[i] / n;
	}
	means[1] = np != 0 ? part[1] / np : means[1];
	if (conf.nwhite < 2) {                          /* no list: the average is grey */
		memcpy(white, all, sizeof(white));
		nw = n;
	}
	if (nw * 50 < n || white[0] <= 0 || white[1] <= 0 || white[2] <= 0) {
		return;
	}
	const double r = white[0] / white[1], b = white[2] / white[1];
	double wr, wb;
	from_line = conf.nwhite >= 2 ? nearest(r, b, &wr, &wb) : 0;     /* lamps are often greener than the list: r and b stay as measured */
	const double f = balance[1] * r * balance[0] > 1.25 || balance[1] * r * balance[0] < 0.8 ? 0.25 : 0.08;
	balance[0] += (1 / r - balance[0]) * f;
	balance[2] += (1 / b - balance[2]) * f;
	curves();
}

/*
 * Focus. The lens stops at places from near to far; at each the picture's fine differences are added up, and the place with the most
 * wins: first in big steps, then in small ones about the best. Again when iOS says a finger pointed somewhere, or when the picture
 * has changed and come to rest.
 */
static struct {
	int state;                                      /* 0 at rest, 1 big steps, 2 small steps */
	uint32_t place, best, wait, from, to, step, falling, quiet, moved;
	double most, rest, light, last;
} focus;
static bool pointed;                                    /* a finger, since the last search */

static bool
lens(uint32_t place)
{
	focus.place = place;
	return conf.lens != 0 && strncmp(command("iw %x %x 1 1 3 %x 4 %x", conf.lensbus, conf.lens, place >> 8, place & 255), "ok", 2) == 0;
}

static double
sharpness(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride)
{
	uint16_t l[WIDEST];
	double x0 = sharp.x, x1 = sharp.x + sharp.w, y0 = sharp.y, y1 = sharp.y + sharp.h, sum = 0, light = 0;
	if (aim == 3 || sharp.w <= 0) {                 /* the middle */
		x0 = view.x + 0.35 * view.w;
		x1 = view.x + 0.65 * view.w;
		y0 = view.y + 0.35 * view.h;
		y1 = view.y + 0.65 * view.h;
	}
	const uint32_t X0 = (uint32_t)(x0 * w) & ~3u, X1 = (uint32_t)(x1 * w), Y0 = (uint32_t)(y0 * h) & ~1u, Y1 = (uint32_t)(y1 * h);
	uint32_t n = 0;
	for (uint32_t y = Y0; y < Y1 && y < h; y += 4) {
		unpack(l, raw + y * stride, w);
		uint64_t a = 0, b = 0;
		for (uint32_t x = X0 + (uint32_t)at_g0; x + 4 < X1 && x + 4 < w; x += 2) {
			const int32_t d = l[x + 4] - l[x];
			a += (uint64_t)(d * d);
			b += l[x];
			n++;
		}
		sum += (double)a;
		light += (double)b;
	}
	if (n == 0) {
		return 0;
	}
	light = light / n - BLACK;
	focus.light = light < 1 ? 1 : light;
	return 1000 * sum / n / (focus.light * focus.light);
}

static void
search(uint32_t from, uint32_t to, uint32_t step, int state)
{
	focus.state = state;
	focus.from = from;
	focus.to = to;
	focus.step = step;
	focus.falling = 0;
	focus.wait = 4;                                 /* a long way to the first place */
	if (!lens(from)) {
		static bool told;
		if (!told) {
			say("lens: %s", reply);
			told = true;
		}
		focus.state = 0;
	}
}

static void
refocus(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride, uint32_t number)
{
	static double light;
	static char track[400];
	if (conf.lens == 0 || number < 24) {
		return;
	}
	const double v = sharpness(raw, w, h, stride);
	if (focus.state == 0) {
		const bool still = v < focus.last * 1.15 && v > focus.last * 0.87;
		const bool other = v > focus.rest * 1.5 || v < focus.rest * 0.67 || focus.light > light * 1.5 || focus.light < light * 0.67;
		focus.last = v;
		focus.quiet = still ? focus.quiet + 1 : 0;
		focus.moved = other ? focus.moved + 1 : 0;
		if (pointed || focus.rest == 0 || (focus.moved > 8 && focus.quiet > 5 && (aim == 2 || aim == 3))) {
			if (!pointed && aim == 2) {
				aim = 3;                /* what the finger pointed at is gone */
			}
			pointed = false;
			focus.most = 0;
			track[0] = 0;
			search(conf.low, conf.high_, (conf.high_ - conf.low) / 14, 1);
		}
		return;
	}
	if (focus.wait-- != 0) {                        /* the lens moves, and pictures from before are on their way */
		return;
	}
	snprintf(track + strlen(track), sizeof(track) - strlen(track), " %u:%.0f", focus.place, v);
	if (v > focus.most) {
		focus.most = v;
		focus.best = focus.place;
		focus.falling = 0;
	} else if (v < focus.most * 0.75) {
		focus.falling++;
	}
	if (focus.place + focus.step <= focus.to && focus.falling < 3) {
		focus.wait = 2;
		(void)lens(focus.place + focus.step);
		return;
	}
	if (focus.state == 1) {
		const uint32_t s = focus.step;
		focus.most = 0;
		search(focus.best > conf.low + s ? focus.best - s : conf.low, focus.best + s < conf.high_ ? focus.best + s : conf.high_, s / 4, 2);
		return;
	}
	(void)lens(focus.best);
	focus.state = 0;
	focus.rest = focus.last = focus.most;
	focus.quiet = focus.moved = 0;
	light = focus.light;
	say("focus %s at %u:%s", aim == 3 ? "in the middle" : "where the finger pointed", focus.best, track);
}

/* ---- the camera's own thread ---- */

static uint8_t *memory;
static uint32_t memory_pa, memory_size;

/*
 * Pools (the numbers iOS gets from tools/mkcamera.py's answers): 0 a picture's data, 1 preview, 2 photo, 8 a photo's data. A photo
 * goes back alone with data of pool 8: iOS drops it with data of pool 0.
 */
#define PHOTO(p) ((p)->id == 2 || (p)->id == 8)
static bool
photo_wanted(void)
{
	uint32_t ready = 0;
	pthread_mutex_lock(&lock);
	for (uint32_t i = 0; i < npools; i++) {
		ready += PHOTO(&pools[i]) && pools[i].n != 0;
	}
	pthread_mutex_unlock(&lock);
	return ready == 2;
}

static void
finished(uint32_t number, uint64_t when, bool photo)
{
	struct { uint32_t result, n; uint64_t v[16]; } a = { 0, 2, { 0 } };
	IOSurfaceRef got[14];
	uint32_t n = 0;
	pthread_mutex_lock(&lock);
	uint32_t ready = 0;
	for (uint32_t i = 0; i < npools; i++) {
		ready += PHOTO(&pools[i]) && pools[i].n != 0;
	}
	for (uint32_t i = 0; i < npools && n < 14 && (!photo || ready == 2); i++) {
		if (pools[i].n != 0 && PHOTO(&pools[i]) == photo) {
			got[n++] = pools[i].free[0];
			memmove(pools[i].free, pools[i].free + 1, --pools[i].n * sizeof(got[0]));
		}
	}
	pthread_mutex_unlock(&lock);
	for (uint32_t i = 0; i < n; i++) {
		a.v[a.n++] = IOSurfaceGetID(got[i]);
		if (IOSurfaceGetPlaneCount(got[i]) >= 2) {
			paint(got[i]);
		} else if (IOSurfaceLock(got[i], 0, NULL) == 0) {
			/* the frame's data: {u32, u64 time, u32 number, u32 sections, u32 offset of each section or 0} */
			uint8_t *d = IOSurfaceGetBaseAddress(got[i]);
			const uint32_t sections = 0x36;
			memset(d, 0, IOSurfaceGetAllocSize(got[i]) < 0x4000 ? IOSurfaceGetAllocSize(got[i]) : 0x4000);
			memcpy(d + 4, &when, 8);
			memcpy(d + 12, &number, 4);
			memcpy(d + 16, &sections, 4);
			IOSurfaceUnlock(got[i], 0, NULL);
		}
	}
	const kern_return_t e = n ? IOConnectCallStructMethod(cam, 2, &a, 8 + 8 * a.n, NULL, NULL) : 0;
	if (photo && n != 0) {
		say("photo: picture %u, %u buffers handed back, %x", number, n, e);
	} else if (!photo && (number < 5 || number % 300 == 0)) {
		say("picture %u: %u buffers handed back, %x; mean R %u G %u B %u, white %.2f %.2f (%.3f off), %u lines, gain %x, lens %u", number, n, e, (uint32_t)means[0], (uint32_t)means[1], (uint32_t)means[2],
		    balance[0], balance[2], from_line, lines, gain, focus.place);
	}
	for (uint32_t i = 0; i < n; i++) {
		CFRelease(got[i]);
	}
}

static void
run(const struct mode *m)
{
	const uint32_t stride = (m->w * 10 / 8 + 7) / 8 * 8, size = stride * m->h;
	const uint32_t bit = 1 << 8;
	if (memory == NULL || size * 2 > memory_size) {
		say("no memory for pictures");
		sleep(1);
		return;
	}
	free(luma);
	free(chroma);
	luma = calloc(1, m->w * m->h);                  /* room for a photo */
	chroma = calloc(1, m->w * m->h / 2);
	if (luma == NULL || chroma == NULL || m->w > WIDEST) {
		say("no room");
		sleep(1);
		return;
	}
	curves();
	sensor_power(true);
	lines = gain = 0;
	receive();
	receiver_on(m, memory_pa, memory_pa + size);
	const struct reg first = conf.init[0], go = { 0x100, conf.wide == 2 ? 0x100 : 1, 0 }, halt = { 0x100, 0, 0 };
	bool ok = i2c(&first, 1) && usleep(10000) == 0 && i2c(conf.init + 1, conf.ninit - 1) && i2c(m->r, m->n) && i2c(&go, 1);
	say("sensor started: %s", ok ? "yes" : "no");
	for (uint32_t i = 0; ok && i < conf.nlens; i++) {
		if (strncmp(command("iw %x %x 1 1 %x %x", conf.lensbus, conf.lens, conf.lensinit[i].reg, conf.lensinit[i].val), "ok", 2) != 0) {
			say("lens: %s", reply);
		}
		usleep(1000 + 1000 * conf.lensinit[i].ms);
	}
	focus.state = 0;
	focus.rest = 0;
	view = (struct area){ 0, 0, 1, 1 };
	aim = 3;
	pointed = false;
	uint32_t number = 0, late = 0;
	while (ok) {
		pthread_mutex_lock(&lock);
		ok = want == 1;
		pthread_mutex_unlock(&lock);
		uint64_t in[3] = { FRONT + 0x6c, bit, 500 }, out[2] = { 0 };
		uint32_t n = 2;
		const kern_return_t e = IOConnectCallScalarMethod(cam, 3, in, 3, out, &n);
		if (!ok) {
			break;
		}
		if (e != 0) {
			say("no picture (%x): front end %08x %08x", e, rd(FRONT + 0x6c), rd(FRONT + 0x70));
			if (++late > 6) {
				break;
			}
			continue;
		}
		WR(FRONT + 0x64, bit, FRONT + 0x58, 1);
		const uint32_t done = rd(FRONT + 0x338) & 1 ? 0 : 1;
		IOConnectCallScalarMethod(cam, 4, (uint64_t[]){ done * size, size }, 2, NULL, NULL);
		const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		const uint8_t *raw = memory + done * size;
		develop(raw, m->w, m->h, stride);
		const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		finished(number, out[1], false);
		if (photo_wanted()) {
			static uint8_t *copy;                   /* the sensor writes on meanwhile */
			static uint32_t copied;
			if (copied < size) {
				free(copy);
				copy = malloc(size);
				copied = copy != NULL ? size : 0;
			}
			if (copy != NULL) {
				memcpy(copy, raw, size);
				develop_photo(copy, m->w, m->h, stride);
			}
			const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			finished(number, out[1], true);
			say("  photo: copied and developed in %.1f ms", (t2 - t1) / 1e6);
		} else {
			refocus(raw, m->w, m->h, stride, number);
			if (number % 3 == 2 && focus.state == 0) {
				measure(raw, m->w, m->h, stride);
				expose(m);
			}
		}
		if (number < 5 || number % 300 == 0) {
			say("  half %u; developed in %.1f ms, handed on in %.1f ms", done, (t1 - t0) / 1e6,
			    (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t1) / 1e6);
		}
		number++;
	}
	(void)i2c(&halt, 1);
	receiver_off();
	sensor_power(false);
	say("camera off after %u pictures", number);
	pthread_mutex_lock(&lock);
	if (want == 1 && number == 0) {
		want = 0;
	}
	pthread_mutex_unlock(&lock);
}

static void *
camera(void *arg)
{
	(void)arg;
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (;;) {
		pthread_mutex_lock(&lock);
		while (want != 1) {
			pthread_cond_wait(&changed, &lock);
		}
		pthread_mutex_unlock(&lock);
		run(&conf.mode[conf.nmodes > 2 ? 2 : 0]);
	}
	return NULL;
}

static void
order(int on)
{
	pthread_mutex_lock(&lock);
	want = on;
	pthread_cond_signal(&changed);
	pthread_mutex_unlock(&lock);
}

static void
hex(const char *what, uint32_t a, uint32_t b, const uint8_t *d, size_t n)
{
	char t[3 * 192 + 1] = "";
	for (size_t i = 0; i < n && i < 192; i++) {
		snprintf(t + 2 * i + i / 4, 4, "%02x ", d[i]);
	}
	say("%s %x (%u) %s", what, a, b, t);
}

int
main(void)
{
	pthread_t t;
	(void)freopen("/private/var/sweet-camd.log", "w", stdout);
	pthread_create(&t, NULL, writer, NULL);
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	int32_t limit[4] = { 400, 0, 400, 0 };
	if (memorystatus_control(7, getpid(), 0, limit, sizeof(limit)) != 0) {
		say("memory limit: not set");
	}
	io_service_t s = 0;
	for (int i = 0; i < 100 && s == 0; i++) {
		s = IOServiceGetMatchingService(0, IOServiceMatching("AppleH10CamIn"));
		if (s == 0) {
			sleep(1);
		}
	}
	kern_return_t e = s ? IOServiceOpen(s, mach_task_self(), 0x7377636d, &cam) : -1;
	if (e != 0) {
		say("no camera driver: %x", e);
		sleep(60);
		return 1;
	}
	bool ok = settings();
	if (sscanf(command("m 1000000"), "%x %x", &memory_pa, &memory_size) == 2 && memory_size != 0) {
		mach_vm_address_t at = 0;
		mach_vm_size_t n = 0;
		e = IOConnectMapMemory64(cam, 0, mach_task_self(), &at, &n, kIOMapAnywhere);
		memory = e == 0 ? (uint8_t *)at : NULL;
		say("memory: %x bytes at %x, %x", memory_size, memory_pa, e);
	}
	pthread_create(&t, NULL, camera, NULL);
	uint32_t seen[64] = { 0 }, nseen = 0;
	for (;;) {
		uint8_t d[4096];
		size_t n = sizeof(d);
		uint64_t in = 5000, out[3] = { 0 };
		uint32_t no = 3;
		e = IOConnectCallMethod(cam, 1, &in, 1, NULL, 0, out, &no, d, &n);
		if (e != 0) {
			if (e != kIOReturnTimeout) {
				say("events: %x", e);
				sleep(1);
			}
			continue;
		}
		const uint32_t kind = (uint32_t)out[0], a = (uint32_t)out[1], b = (uint32_t)out[2];
		if (kind == 1) {
			hex("sel", a, b, d, n);
			if (a == 0x3a) {
				if (ok) {
					order(1);
				}
			} else if (a == 0x3b) {
				order(0);
				forget();
			}
		} else if (kind == 2) {
			uint16_t v[4] = { 0 };
			struct area r = { 0 };
			if (n >= 20) {                          /* in thousandths */
				memcpy(v, d + (a == 0x815 ? 12 : 16), n >= 24 || a == 0x815 ? sizeof(v) : 0);
				if (v[2] != 0 && v[3] != 0 && v[0] + v[2] <= 1000 && v[1] + v[3] <= 1000) {
					r = (struct area){ v[0] / 1000.0, v[1] / 1000.0, v[2] / 1000.0, v[3] / 1000.0 };
				}
			}
			if (a == 0x815 && r.w > 0) {
				view = r;
			} else if (a == 0x8200 && r.w > 0) {
				bright = r;
			} else if (a == 0x8401 && r.w > 0) {    /* one of 16 windows, by rows */
				if (d[12] == 0) {
					sharp = r;
				} else {
					sharp.w = r.x + r.w - sharp.x > sharp.w ? r.x + r.w - sharp.x : sharp.w;
					sharp.h = r.y + r.h - sharp.y > sharp.h ? r.y + r.h - sharp.y : sharp.h;
				}
			} else if (a == 0x8404) {               /* the windows are told */
				pointed = aim == 2;
			} else if (a == 0x8206 && n >= 16) {
				aim = d[12];
			}
			uint32_t k;
			for (k = 0; k < nseen && seen[k] != a; k++) {
			}
			if (show && (k == nseen || (a != 0x14 && a != 0x106 && a != 0x142))) {
				hex("op", a, b, d, n);
			}
			if (k == nseen && nseen < 64) {
				seen[nseen++] = a;
			}
		} else if (kind == 3) {
			pthread_mutex_lock(&lock);
			for (uint32_t i = 0; i < b && (i + 1) * 0x38 <= n; i++) {
				take(d + i * 0x38);
			}
			pthread_mutex_unlock(&lock);
		} else if (kind == 4) {
			say("a client of iOS's closed");
		}
	}
}
