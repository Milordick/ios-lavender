/*
 * sweet-bluefix.dylib, in bluetoothd only (device tree: /baseband "sweet-inserted" and "sweet-var-bluetoothd").
 *
 * bluetoothd has a table of transports; a serial port's ("H4") has no function for "stop", and the daemon calls it all the same
 * when Bluetooth is turned off (an iPhone's transport has one). It gets one that does nothing.
 */
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct transport {                      /* bluetoothd of iOS 16.7 */
	uint32_t kind, zero;
	const char *name;
	void *f[16];                    /* 0x10 up; 0x60 = stop */
};
#define KIND_H4 1
#define STOP    ((0x60 - 0x10) / 8)

static int
nothing(void)
{
	return 0;
}

__attribute__((constructor)) static void
sweet_bluefix(void)
{
	const struct mach_header_64 *mh = NULL;
	for (uint32_t i = 0; i < _dyld_image_count() && mh == NULL; i++) {      /* not always the first: this library is inserted */
		const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(i);
		mh = h != NULL && h->filetype == MH_EXECUTE ? h : NULL;
	}
	if (mh == NULL) {
		return;
	}
	unsigned long ts = 0, ds = 0;
	const uint8_t *text = getsegmentdata(mh, "__TEXT", &ts);
	uint8_t *data = getsegmentdata(mh, "__DATA", &ds);
	unsigned found = 0;
	for (unsigned long i = 0; text && data && i + sizeof(struct transport) <= ds; i += 8) {
		struct transport *t = (struct transport *)(data + i);
		const uint8_t *n = (const uint8_t *)t->name;
		if (t->kind != KIND_H4 || t->zero != 0 || n < text || n >= text + ts - 3 || strcmp(t->name, "H4") != 0) {
			continue;
		}
		/* its first functions are the program's own */
		if ((uint8_t *)t->f[0] < text || (uint8_t *)t->f[0] >= text + ts || (uint8_t *)t->f[1] < text ||
		    (uint8_t *)t->f[1] >= text + ts || t->f[STOP] != NULL) {
			continue;
		}
		t->f[STOP] = (void *)nothing;
		found++;
	}
	fprintf(stderr, "sweet-bluefix: %u transport(s) without a stop function\n", found);
}
