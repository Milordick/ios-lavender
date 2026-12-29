/*
 * sweet-camd: runs the camera (kernel 0390, AppleH10CamIn client 'swcm'). iOS's camera service talks to a driver of Apple's camera
 * processor; the kernel hands on what it asks. This program sets up sensor, receiver, decoder, router and picture front end (the
 * order found with tools/sweet-cam.py), turns each raw picture into the format of iOS's buffers and hands them back.
 * Wiring, register tables and answers: /private/var/sweet-camera.conf (tools/mkcamera.py). Log: /private/var/sweet-camd.log.
 */
#include <mach/mach_time.h>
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
	say("settings: %u modes, %u start-up registers", conf.nmodes, conf.ninit);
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

#define BLACK 16                                        /* of 255 */
static uint8_t *half[3];                                /* red, green, blue at half the sensor's size, balanced, gamma */
static uint8_t curve[3][256];
static double balance[3] = { 1.8, 1, 1.6 }, digital = 1;
static uint32_t means[3];

static void
curves(void)
{
	for (int c = 0; c < 3; c++) {
		for (int i = 0; i < 256; i++) {
			double x = (i - BLACK) / (255.0 - BLACK) * balance[c] * digital;
			x = x < 0 ? 0 : x > 1 ? 1 : x;
			x = x < 0.018 ? 4.5 * x : 1.099 * __builtin_pow(x, 0.45) - 0.099;
			curve[c][i] = (uint8_t)(255 * x + 0.5);
		}
	}
}

/* packed 10 bits: four high bytes and one with the low bits; one colour point for each 2 x 2 sensor points */
static void
develop(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride)
{
	int at[4];                                      /* which colour the points of a square are */
	for (int i = 0; i < 4; i++) {
		at[i] = conf.order[i] == 'R' ? 0 : conf.order[i] == 'G' ? 1 : 2;
	}
	const int g0 = at[0] == 1 ? 0 : 1, g1 = at[2] == 1 ? 2 : 3;
	int r = 0, b = 0;
	for (int i = 0; i < 4; i++) {
		r = at[i] == 0 ? i : r;
		b = at[i] == 2 ? i : b;
	}
	uint64_t sum[3] = { 0 };
	for (uint32_t y = 0; y + 1 < h; y += 2) {
		const uint8_t *l[4] = { raw + y * stride, NULL, raw + (y + 1) * stride, NULL };
		l[1] = l[0] + 1;
		l[3] = l[2] + 1;
		uint8_t *o[3];
		for (int c = 0; c < 3; c++) {
			o[c] = half[c] + (y / 2) * (w / 2);
		}
		uint32_t s[3] = { 0 };
		for (uint32_t x = 0, p = 0; x < w / 2; x += 2, p += 5) {
			for (uint32_t k = 0; k < 2; k++) {
				const uint32_t q = p + 2 * k, R = l[r][q], B = l[b][q], G = (l[g0][q] + l[g1][q] + 1u) / 2;
				o[0][x + k] = curve[0][R];
				o[1][x + k] = curve[1][G];
				o[2][x + k] = curve[2][B];
				s[0] += R;
				s[1] += G;
				s[2] += B;
			}
		}
		for (int c = 0; c < 3; c++) {
			sum[c] += s[c];
		}
	}
	for (int c = 0; c < 3; c++) {
		means[c] = (uint32_t)(sum[c] * 16 / (w / 2 * (h / 2)));
	}
}

/* the picture scaled to the buffer, its sides cut or its top and bottom, full range BT.601 as iOS's 420f has it */
static uint8_t *luma, *chroma;                          /* of the half-size picture: Y; Cb and Cr */

static void
colours(uint32_t n)
{
	const uint8_t *restrict r = half[0], *restrict g = half[1], *restrict b = half[2];
	uint8_t *restrict y = luma, *restrict c = chroma;
	for (uint32_t i = 0; i < n; i++) {
		y[i] = (uint8_t)((uint16_t)(r[i] * 77 + g[i] * 150 + b[i] * 29 + 128) >> 8);
	}
	for (uint32_t i = 0; i < n; i++) {              /* 32896 = 128.5 * 256; the factors leave them within 0...65535 */
		c[2 * i] = (uint8_t)((uint16_t)(32895 - 43 * r[i] - 84 * g[i] + 127 * b[i]) >> 8);
		c[2 * i + 1] = (uint8_t)((uint16_t)(32895 + 127 * r[i] - 106 * g[i] - 21 * b[i]) >> 8);
	}
}

static void
paint(IOSurfaceRef s, uint32_t w, uint32_t h)
{
	w /= 2;
	h /= 2;
	if (IOSurfaceGetPlaneCount(s) < 2 || IOSurfaceLock(s, 0, NULL) != 0) {
		return;
	}
	uint8_t *Y = IOSurfaceGetBaseAddressOfPlane(s, 0), *C = IOSurfaceGetBaseAddressOfPlane(s, 1);
	const uint32_t W = (uint32_t)IOSurfaceGetWidthOfPlane(s, 0), H = (uint32_t)IOSurfaceGetHeightOfPlane(s, 0);
	const uint32_t sx = (w << 16) / W, sy = (h << 16) / H, step = sx < sy ? sx : sy;
	const int32_t x0 = (int32_t)(((w << 16) - step * W) / 2), y0 = (int32_t)(((h << 16) - step * H) / 2);
	if (Y != NULL && C != NULL) {
		scale(Y, IOSurfaceGetBytesPerRowOfPlane(s, 0), W, H, luma, w, w, h, x0 + (int32_t)step / 2 - 32768, y0 + (int32_t)step / 2 - 32768, step, step, 1);
		scale(C, IOSurfaceGetBytesPerRowOfPlane(s, 1), W / 2, H / 2, chroma, 2 * w, w, h, x0 + (int32_t)step - 32768, y0 + (int32_t)step - 32768, 2 * step, 2 * step, 2);
	}
	IOSurfaceUnlock(s, 0, NULL);
}

/* exposure: the picture's middle brightness; first the time, then the gain. White: grey on average, slowly */
static uint32_t lines, gain;                            /* as the sensor has them; 0: not told since it was switched on */

static void
expose(const struct mode *m)
{
	static double e = 400;                          /* lines at gain 1 */
	const double mean = means[1] / 16.0 - BLACK, aim = 48, top = m->frame - conf.spare;
	const double k = aim / (mean < 1 ? 1 : mean);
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
	const double r = means[0] / 16.0 - BLACK, b = means[2] / 16.0 - BLACK;
	if (r > 2 && b > 2 && mean > 2) {
		const double wr = mean / r, wb = mean / b;
		balance[0] += ((wr < 0.8 ? 0.8 : wr > 3.5 ? 3.5 : wr) - balance[0]) * 0.1;
		balance[2] += ((wb < 0.8 ? 0.8 : wb > 3.5 ? 3.5 : wb) - balance[2]) * 0.1;
		curves();
	}
}

/* ---- the camera's own thread ---- */

static uint8_t *memory;
static uint32_t memory_pa, memory_size;

/*
 * Pools (the numbers iOS gets from tools/mkcamera.py's answers): 0 a picture's data, 1 preview, 2 photo, 8 a photo's data. A photo
 * goes back alone with data of pool 8: iOS drops it with data of pool 0.
 */
#define PHOTO(p) ((p)->id == 2 || (p)->id == 8)
static void
finished(uint32_t number, uint64_t when, const struct mode *m, bool photo)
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
			paint(got[i], m->w, m->h);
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
		say("picture %u: %u buffers handed back, %x; mean R %u G %u B %u", number, n, e, means[0] / 16, means[1] / 16, means[2] / 16);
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
	for (int c = 0; c < 3; c++) {
		free(half[c]);
		half[c] = calloc(1, m->w / 2 * (m->h / 2));
	}
	free(luma);
	free(chroma);
	luma = calloc(1, m->w / 2 * (m->h / 2));
	chroma = calloc(2, m->w / 2 * (m->h / 2));
	curves();
	sensor_power(true);
	lines = gain = 0;
	receive();
	receiver_on(m, memory_pa, memory_pa + size);
	const struct reg first = conf.init[0], go = { 0x100, conf.wide == 2 ? 0x100 : 1, 0 }, halt = { 0x100, 0, 0 };
	bool ok = i2c(&first, 1) && usleep(10000) == 0 && i2c(conf.init + 1, conf.ninit - 1) && i2c(m->r, m->n) && i2c(&go, 1);
	say("sensor started: %s", ok ? "yes" : "no");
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
		develop(memory + done * size, m->w, m->h, stride);
		colours(m->w / 2 * (m->h / 2));
		const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		finished(number, out[1], m, false);
		finished(number, out[1], m, true);
		if (number % 3 == 2) {
			expose(m);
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
