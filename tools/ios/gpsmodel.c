/*
 * sweet-gpsmodel.dylib, in locationd only (device tree: /baseband "sweet-inserted" and "sweet-var-locationd", kernel 0366).
 *
 * locationd picks its GPS driver by the model. For an iPhone X that is Apple's private modem service (PDS), which this modem does not
 * have; the models after it go through com.apple.gpsd, which sweet-gpsd serves. locationd finds the model by asking MobileGestalt
 * about each one it knows. Here the answer is the next model whose table entry is the same but for one location source.
 */
#include <stdbool.h>
#include <stdint.h>

struct model { uint8_t uuid[16]; uint32_t type; };      /* unaligned in locationd's constants */

extern bool MGIsDeviceOfType(const struct model *);

#define OURS    0xebe7f0d8u     /* iPhone10,3: number 0x67 in locationd */
#define SHOWN   0xf2256e99u     /* its number 0x6c */

static bool
is_device_of_type(const struct model *m)
{
	uint32_t t;
	if (m == 0) {
		return false;           /* a model this version leaves out */
	}
	__builtin_memcpy(&t, (const uint8_t *)m + 16, sizeof(t));
	return t == SHOWN ? true : t == OURS ? false : MGIsDeviceOfType(m);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *new, *old; } changes[] = {
	{ (const void *)is_device_of_type, (const void *)MGIsDeviceOfType },
};
