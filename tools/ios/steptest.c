/* steptest: steps.h on a PC with made-up walks: cc -O2 -o steptest steptest.c -lm && ./steptest */
#include <stdio.h>
#include <stdlib.h>
#include "steps.h"

static double noise(double s) { double r = 0; for (int i = 0; i < 12; i++) { r += rand() / (double)RAND_MAX; } return (r - 6) * s; }

/* secs of steps at `rate`, body's up and down `up` g, `lame`: every other step smaller, `heel`: second harmonic; swinging arm; then rest */
static int
walk(const char *name, double secs, double rate, double up, double lame, double heel, double swing, int lowest, int most)
{
	struct steps s = { 0 };
	double p = 0;
	for (int i = 0; i < (secs + 20) * STEP_HZ; i++) {
		double t = i / (double)STEP_HZ - 5, on = t > 0 && t < secs, r = rate * (1 + 0.04 * sin(0.7 * t));
		p += on ? r / STEP_HZ : 0;
		int n = (int)p;
		double v = on * up * (1 - (n & 1) * lame) * (sin(6.28318 * p) + heel * sin(12.56637 * p + 1)), h = on * swing * sin(3.14159 * p);
		st_sample(&s, h + noise(0.01), 0.6 * (1 + v) + noise(0.01), -0.8 * (1 + v) + noise(0.01));
	}
	bool ok = (int)s.count >= lowest && (int)s.count <= most;
	printf("%s %-32s %4.0f steps, counted %u, walked %.0f s\n", ok ? "PASS" : "FAIL", name, p, s.count, s.active);
	return !ok;
}

/* no walk at all */
static int
other(const char *name, double hum, double hz, double bump, double every, int most)
{
	struct steps s = { 0 };
	double next = 3, until = 0;
	for (int i = 0; i < 300 * STEP_HZ; i++) {
		double t = i / (double)STEP_HZ, b = 0;
		if (t > next) {
			until = t + 0.3;
			next = t + every * (0.3 + 1.4 * rand() / (double)RAND_MAX);
		}
		if (t < until) {
			b = bump * sin((until - t) * 10.5);
		}
		st_sample(&s, noise(0.01), noise(0.01) + b * 0.3, -1 - b - hum * sin(6.28318 * hz * t) + noise(0.01));
	}
	printf("%s %-32s counted %u\n", (int)s.count <= most ? "PASS" : "FAIL", name, s.count);
	return (int)s.count > most;
}

int
main(void)
{
	int bad = 0;
	bad += walk("walk", 120, 1.8, 0.25, 0, 0.2, 0, 206, 222);
	bad += walk("slow walk", 120, 1.3, 0.12, 0, 0.3, 0, 148, 162);
	bad += walk("quick walk, phone in the hand", 120, 2.1, 0.3, 0.2, 0.2, 0.2, 240, 260);
	bad += walk("limping", 120, 1.7, 0.25, 0.45, 0.2, 0, 194, 212);
	bad += walk("hard heels", 120, 1.8, 0.25, 0, 0.6, 0, 206, 224);
	bad += walk("run", 120, 2.8, 0.9, 0, 0.2, 0.3, 320, 345);
	bad += walk("four steps to the fridge", 2.2, 1.8, 0.25, 0, 0.2, 0, 0, 0);
	bad += other("lies still", 0, 1, 0, 9, 0);
	bad += other("car, engine and road", 0.05, 9, 0.12, 4, 8);
	bad += other("picked up and put down", 0, 1, 0.5, 6, 8);
	return bad;
}
