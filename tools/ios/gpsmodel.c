/*
 * sweet-gpsmodel.dylib, in locationd only (device tree: /baseband "sweet-inserted" and "sweet-var-locationd", kernel 0366).
 *
 * locationd picks its GPS driver by the model. For an iPhone X that is Apple's private modem service (PDS), which this modem does not
 * have; the models after it go through com.apple.gpsd, which sweet-gpsd serves. locationd finds the model by asking MobileGestalt
 * about each one it knows. Here the answer is the next model whose table entry is the same but for one location source.
 *
 * That model's modem is Intel's: for location requests from the network locationd registers with it (libICEClient) and waits for the
 * answer, for ever here, with everything else waiting behind it. So that client is not started.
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

extern void ice_start(void *) __asm("__ZN3ice6Client5startEv");

static void
no_ice_start(void *client)
{
	(void)client;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *new, *old; } changes[] = {
	{ (const void *)is_device_of_type, (const void *)MGIsDeviceOfType },
	{ (const void *)no_ice_start, (const void *)ice_start },
};
