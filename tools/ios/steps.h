/*
 * steps.h: counts steps from the accelerometer's size alone, so it does not matter how the phone is carried (sweet-sensord). On an
 * iPhone Apple's motion coprocessor does this. Steps only count once there is a row of eight alike in time and size: picking the phone
 * up, a bump or a shake is no walk. The row's steps are then added at once. steptest.c runs it on a PC.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define STEP_HZ 25
#define STEP_ROW 8

struct steps {
	double low[2], mean;            /* smoothed size and its slow mean, g */
	double t, top, top_at, dip;     /* s since the start; the peak being looked at and the dip before it */
	bool rising, ready;
	double last, beat, size;        /* time of the last step, usual time between two, usual height */
	unsigned row, odd;
	double row_at;                  /* when the row began */
	uint32_t count;
	double active, first, cadence;  /* s walked; time of the walk's first step; steps a second */
};

/* how long a step is, in m: people take longer ones the faster they step */
static inline double
st_stride(double cadence)
{
	double s = 0.70 + 0.45 * (cadence - 1.8);
	return s < 0.4 ? 0.4 : s > 1.25 ? 1.25 : s;
}

static inline void
st_step(struct steps *s, double at, double height)
{
	double gap = at - s->last;
	bool fits = gap < 1.2 && (s->row < 2 || (gap > 0.6 * s->beat && gap < 1.6 * s->beat && height > 0.35 * s->size && height < 2.8 * s->size));
	s->last = at;
	if (!fits) {
		/* one stumble does not end a walk */
		if (s->row >= STEP_ROW && gap < 1.2 && s->odd < 2) {
			s->odd++;
			s->count++;
			s->active += gap;
			return;
		}
		s->row = 1;
		s->odd = 0;
		s->row_at = at;
		s->size = height;
		s->beat = 0;
		return;
	}
	s->odd = 0;
	s->beat = s->row < 2 ? gap : s->beat + 0.25 * (gap - s->beat);
	s->size += 0.25 * (height - s->size);
	s->row++;
	if (s->row == STEP_ROW) {
		s->count += STEP_ROW;
		s->active += at - s->row_at;
		s->first = s->row_at;
	} else if (s->row > STEP_ROW) {
		s->count++;
		s->active += gap;
	}
	s->cadence = 1 / s->beat;
}

static inline bool
st_walking(const struct steps *s)
{
	return s->row >= STEP_ROW && s->t - s->last < 1.5;
}

/* one sample of the accelerometer, g; STEP_HZ a second */
static inline void
st_sample(struct steps *s, double x, double y, double z)
{
	double a = sqrt(x * x + y * y + z * z), dt = 1.0 / STEP_HZ;
	s->t += dt;
	if (!s->ready) {
		s->low[0] = s->low[1] = s->mean = a;
		s->ready = true;
		s->last = -9;
	}
	/* two low passes of 3 Hz: heels and cars rattle above that */
	double c = 1 - exp(-2 * 3.14159265 * 3 * dt);
	s->low[0] += c * (a - s->low[0]);
	s->low[1] += c * (s->low[0] - s->low[1]);
	s->mean += dt / 1.5 * (s->low[1] - s->mean);
	double v = s->low[1] - s->mean;
	if (s->rising) {
		if (v > s->top) {
			s->top = v;
			s->top_at = s->t;
		} else if (v < s->top - 0.02 && v < 0.6 * s->top) {
			/* over the peak: high enough, and not the same foot's second bump? */
			double height = s->top - s->dip;
			if (height > 0.055 && s->top_at - s->last > 0.27) {
				st_step(s, s->top_at, height);
			}
			s->rising = false;
			s->dip = v;
		}
	} else if (v < s->dip) {
		s->dip = v;
	} else if (v > 0.015 && v > s->dip + 0.02) {
		s->rising = true;
		s->top = v;
		s->top_at = s->t;
	}
	if (s->row != 0 && s->t - s->last > 2) {
		s->row = 0;
		s->cadence = 0;
	}
}
