/*
 * The start of a Qualcomm WCN3990's Bluetooth half over its UART: power pulses, version, speed, patch and settings files.
 * Written for ios-lavender from the protocol as the public Linux drivers and their documentation describe it (facts only).
 * The caller gives the serial port; nothing here knows which system it runs on. Files: crbtfwXX.tlv and crnvXX.bin of the phone.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

struct qca_port {
	int (*write)(const void *b, int n);             /* all of it, or < 0; returns when it has left */
	int (*read)(void *b, int n, int ms);            /* 1..n bytes; 0 = nothing in that time; < 0 error */
	int (*speed)(int baud);
	void (*flow)(int on);                           /* RTS/CTS by the hardware; off also holds the chip's data back */
	void (*sleep)(int ms);
	void *(*file)(const char *name, int *len);      /* malloc'd, or NULL */
	void (*say)(const char *line);
};

struct qca_info { uint32_t product, soc; uint16_t patch, rom; uint8_t ver; int baud; };

#define QCA_SAY(...) do { char l_[300]; snprintf(l_, sizeof(l_), __VA_ARGS__); p->say(l_); } while (0)

/* one HCI event into e (code, length, parameters): its size, 0 = none in time, < 0 = error. Other packets are left out */
static int
qca_event(const struct qca_port *p, uint8_t *e, int ms)
{
	uint8_t b = 0, junk[64];
	int r, n, junked = 0;
	for (;;) {
		if ((r = p->read(&b, 1, ms)) <= 0) {
			return r;
		}
		if (b == 4) {
			break;
		}
		if (b == 0xfd) {                        /* its sleep protocol: "wake up", until we say "awake" */
			b = 0xfc;
			p->write(&b, 1);
			continue;
		}
		if (b == 0xfc || b == 0xfe) {           /* "awake", "going to sleep" */
			continue;
		}
		if (junked < 64) {
			junk[junked] = b;
		}
		if (++junked > 4096) {
			QCA_SAY("4096 bytes without an event, first %02x %02x %02x %02x", junk[0], junk[1], junk[2], junk[3]);
			return -1;
		}
	}
	for (n = 0; n < 2; n += r) {
		if ((r = p->read(e + n, 2 - n, 200)) <= 0) {
			return -1;
		}
	}
	for (n = 0; n < e[1]; n += r) {
		if ((r = p->read(e + 2 + n, e[1] - n, 200)) <= 0) {
			return -1;
		}
	}
	return 2 + e[1];
}

static int
qca_cmd(const struct qca_port *p, uint16_t op, const void *d, int n)
{
	uint8_t c[4 + 255];
	c[0] = 1;
	c[1] = (uint8_t)op;
	c[2] = (uint8_t)(op >> 8);
	c[3] = (uint8_t)n;
	if (n > 0) {
		memcpy(c + 4, d, (size_t)n);
	}
	return p->write(c, 4 + n);
}

/* waits for the command's own "complete" (0) or, for the vendor commands, a vendor event (0) */
static int
qca_wait(const struct qca_port *p, uint16_t op, uint8_t *e, int ms)
{
	for (int i = 0; i < 20; i++) {
		int n = qca_event(p, e, ms);
		if (n <= 0) {
			return -1;
		}
		if (e[0] == 0x0e && n >= 6 && (e[3] | e[4] << 8) == op) {
			return 0;
		}
		if (e[0] == 0xff && op == 0xfc00) {
			return 0;
		}
	}
	return -1;
}

static int
qca_send_file(const struct qca_port *p, const uint8_t *f, int len, int quiet, const char *what)
{
	uint8_t c[2 + 243], e[260];
	for (int at = 0; at < len;) {
		int n = len - at > 243 ? 243 : len - at;
		c[0] = 0x1e;
		c[1] = (uint8_t)n;
		memcpy(c + 2, f + at, (size_t)n);
		if (qca_cmd(p, 0xfc00, c, 2 + n) < 0) {
			QCA_SAY("%s: write failed at %d", what, at);
			return -1;
		}
		at += n;
		if (quiet && at < len) {
			continue;
		}
		if (qca_wait(p, 0xfc00, e, quiet ? 1500 : 1000) != 0) {
			QCA_SAY("%s: no answer at %d of %d%s", what, at, len, quiet ? " (none may be normal here)" : "");
			if (!quiet) {
				return -1;
			}
		} else if (at == len) {
			QCA_SAY("%s: %d bytes sent, last answer %02x: %02x %02x %02x %02x", what, len, e[0], e[2], e[3], e[4], e[5]);
		}
	}
	return 0;
}

/* the settings file: in-band sleep as it is, our speed, our address (6 bytes, last byte first, or NULL) */
static int
qca_settings(const struct qca_port *p, uint8_t *f, int len, uint8_t speed, const uint8_t *addr)
{
	if (len > 8 && f[0] == 4) {                     /* a box with several parts, Bluetooth's settings first */
		f += 4;
		len -= 4;
	}
	int body = len < 4 ? 0 : f[1] | f[2] << 8 | f[3] << 16, seen = 0;
	if (len < 4 || f[0] != 2 || body + 4 > len) {
		QCA_SAY("settings: not such a file");
		return -1;
	}
	for (int o = 4; o + 12 <= 4 + body;) {
		int id = f[o] | f[o + 1] << 8, n = f[o + 2] | f[o + 3] << 8;
		uint8_t *d = f + o + 12;
		if (o + 12 + n > 4 + body) {
			break;
		}
		if (id == 17 && n >= 3) {
			d[2] = speed;
			seen |= 1 | (d[0] >> 6 & 2);
		} else if (id == 2 && n == 6 && addr != NULL) {
			memcpy(d, addr, 6);
			seen |= 4;
		}
		o += 12 + n;
	}
	QCA_SAY("settings: speed %s, sleep %s, address %s", seen & 1 ? "set" : "NOT FOUND", seen & 2 ? "on" : "off",
	    addr == NULL ? "left" : seen & 4 ? "set" : "NOT FOUND");
	return 0;
}

/* the supplies are on. 0 = the chip answers at i->baud with its patch in it */
static int
qca_start(const struct qca_port *p, struct qca_info *i, const uint8_t *addr, int baud)
{
	uint8_t e[260], b, code = baud == 3000000 ? 14 : baud == 3200000 ? 17 : baud == 2000000 ? 13 : 0;
	char name[32];
	int len, r;
	memset(i, 0, sizeof(*i));
	if (code == 0) {
		baud = 115200;
	}
	p->flow(0);                                     /* off, then on: it may still run from before */
	p->speed(2400);
	b = 0xc0;
	p->write(&b, 1);
	p->sleep(10);
	p->speed(115200);
	b = 0xfc;
	p->write(&b, 1);
	p->flow(1);
	p->sleep(100);
	while (p->read(e, sizeof(e), 1) > 0) {
	}
	b = 0x19;                                       /* who are you */
	r = -1;
	for (int k = 0; k < 3 && r != 0; k++) {
		qca_cmd(p, 0xfc00, &b, 1);
		r = qca_wait(p, 0xfc00, e, 700);
	}
	if (r != 0 || e[0] != 0xff || e[1] < 14) {
		QCA_SAY("no version (%d), event %02x, %u bytes", r, e[0], e[1]);
		return -1;
	}
	memcpy(&i->product, e + 4, 4);
	memcpy(&i->patch, e + 8, 2);
	memcpy(&i->rom, e + 10, 2);
	memcpy(&i->soc, e + 12, 4);
	i->ver = (uint8_t)((i->rom >> 4 & 0xf0) | (i->rom & 0xf));
	QCA_SAY("chip: product 0x%x, patch 0x%x, ROM 0x%x, SOC 0x%x -> files %02x", i->product, i->patch, i->rom, i->soc, i->ver);
	i->baud = 115200;
	if (code != 0) {                                /* it answers this at the new speed, if at all */
		p->flow(0);
		qca_cmd(p, 0xfc48, &code, 1);
		p->sleep(10);
		p->speed(baud);
		p->sleep(300);
		p->flow(1);
		while (p->read(e, sizeof(e), 5) > 0) {
		}
		i->baud = baud;
	}
	snprintf(name, sizeof(name), "crbtfw%02x.tlv", i->ver);
	uint8_t *f = p->file(name, &len);
	if (f == NULL || len < 40 || f[0] != 1) {
		QCA_SAY("%s: not there, or not such a file", name);
		free(f);
		return -1;
	}
	QCA_SAY("%s: %d bytes, answers mode %u, product 0x%x, ROM 0x%x, patch 0x%x", name, len, f[14], f[16] | f[17] << 8, f[18] | f[19] << 8,
	    f[20] | f[21] << 8);
	r = qca_send_file(p, f, len, f[14] != 0, name);
	free(f);
	if (r != 0) {
		return -1;
	}
	snprintf(name, sizeof(name), "crnv%02x.bin", i->ver);
	f = p->file(name, &len);
	if (f == NULL) {
		QCA_SAY("%s: not there", name);
		return -1;
	}
	r = qca_settings(p, f, len, code, addr);
	if (r == 0) {
		r = qca_send_file(p, f, len, 0, name);
	}
	free(f);
	if (r != 0) {
		return -1;
	}
	qca_cmd(p, 0x0c03, NULL, 0);                    /* reset: the settings count from here */
	r = qca_wait(p, 0x0c03, e, 2000);
	QCA_SAY("reset: %s, status %u", r == 0 ? "answered" : "NO ANSWER", r == 0 ? e[5] : 0);
	return r != 0 || e[5] != 0 ? -1 : 0;
}

static void
qca_stop(const struct qca_port *p)
{
	uint8_t b = 0xc0;
	p->flow(0);
	p->speed(2400);
	p->write(&b, 1);
	p->sleep(10);
}
