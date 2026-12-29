/* Scaling 8-bit pictures of one or two channels, for the camera (camd.c, camfix.c). */
#include <stdint.h>
#include <string.h>

#define SCALE_MOST 8192                 /* bytes of a line */

/*
 * w x h points of s to W x H of d: the point (x, y) of d is taken from x0 + x * step, y0 + y * step (16.16), between four points.
 * Each line of s is stretched once; two of them are mixed for each line of d.
 */
static void
scale(uint8_t *restrict d, size_t dstride, uint32_t W, uint32_t H, const uint8_t *restrict s, size_t sstride, uint32_t w, uint32_t h,
    int32_t x0, int32_t y0, uint32_t xstep, uint32_t ystep, uint32_t channels)
{
	static __thread uint8_t store[2][SCALE_MOST];
	static __thread uint16_t from[SCALE_MOST];
	static __thread uint8_t part[SCALE_MOST];
	uint8_t *line[2] = { store[0], store[1] };
	int32_t have[2] = { -1, -1 };

	if (W * channels > SCALE_MOST || w < 2 || h < 2) {
		return;
	}
	for (uint32_t x = 0; x < W; x++) {
		int64_t u = x0 + (int64_t)x * xstep;
		u = u < 0 ? 0 : u > ((int64_t)(w - 1) << 16) - 1 ? ((int64_t)(w - 1) << 16) - 1 : u;
		from[x] = (uint16_t)(u >> 16);
		part[x] = (uint8_t)(u >> 8);
	}
	for (uint32_t y = 0; y < H; y++) {
		int64_t v = y0 + (int64_t)y * ystep;
		v = v < 0 ? 0 : v > ((int64_t)(h - 1) << 16) - 1 ? ((int64_t)(h - 1) << 16) - 1 : v;
		const int32_t top = (int32_t)(v >> 16);
		const uint16_t f = (uint16_t)(v >> 8 & 255), e = 256 - f;
		if (have[1] == top) {
			uint8_t *t = line[0];
			line[0] = line[1];
			line[1] = t;
			have[0] = top;
			have[1] = -1;
		}
		for (int k = 0; k < 2; k++) {
			if (have[k] == top + k) {
				continue;
			}
			const uint8_t *r = s + (size_t)(top + k) * sstride;
			uint8_t *o = line[k];
			if (channels == 1) {
				for (uint32_t x = 0; x < W; x++) {
					const uint32_t i = from[x], p = part[x];
					o[x] = (uint8_t)((r[i] * (256 - p) + r[i + 1] * p) >> 8);
				}
			} else {
				for (uint32_t x = 0; x < W; x++) {
					const uint32_t i = 2 * from[x], p = part[x];
					o[2 * x] = (uint8_t)((r[i] * (256 - p) + r[i + 2] * p) >> 8);
					o[2 * x + 1] = (uint8_t)((r[i + 1] * (256 - p) + r[i + 3] * p) >> 8);
				}
			}
			have[k] = top + k;
		}
		const uint8_t *restrict a = line[0], *restrict b = line[1];
		uint8_t *restrict o = d + y * dstride;
		for (uint32_t x = 0; x < W * channels; x++) {
			o[x] = (uint8_t)((uint16_t)(a[x] * e + b[x] * f) >> 8);
		}
	}
}
