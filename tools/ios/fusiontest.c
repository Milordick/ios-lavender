/* fusiontest: fusion.h on a PC with a made-up phone: cc -O2 -o fusiontest fusiontest.c -lm && ./fusiontest */
#include <stdio.h>
#include <stdlib.h>
#include "fusion.h"

static double noise(double s) { double r = 0; for (int i = 0; i < 12; i++) { r += rand() / (double)RAND_MAX; } return (r - 6) * s; }

/* one run: the phone's own field, how far it is turned to and fro (degrees, for z and for tilting); worst heading error at the end */
static int
one(const char *name, const double *own, double yaw, double tilt, bool known, double most, bool upright)
{
	struct fusion f;
	const double field[3] = { 35, 0, -30 }, gb[3] = { 0.02, -0.015, 0.01 };
	double q[4] = { 0, 0, sin(0.6), cos(0.6) }, R[3][3], worst = 0, tip = 0, sure = 0;
	fu_start(&f, known ? own : NULL, known ? 5 : 100);
	if (upright) {
		double u[4] = { sin(0.7), 0, 0, cos(0.7) };
		fu_mul(q, u, q);
	}
	for (int i = 0; i < 100 * 60; i++) {
		double t = i / 100.0, on = t > 3 && t < 35 ? 1 : 0, w[3], a[3], m[3], v[3];
		w[0] = on * tilt / DEG * cos(1.3 * (t - 3)) * 1.3;
		w[1] = on * tilt / DEG * sin(1.1 * (t - 3)) * 1.1;
		w[2] = on * yaw / DEG * cos(0.9 * (t - 3)) * 0.9 + (most > 0 && t > 40 && t < 42 ? 0.785 : 0);
		double d[4] = { w[0] / 200, w[1] / 200, w[2] / 200, 1 };
		fu_mul(q, d, q);
		fu_matrix(q, R);
		for (int k = 0; k < 3; k++) {
			a[k] = -R[2][k] + noise(0.004) + (on ? noise(0.02) : 0);
			v[k] = w[k] + gb[k] + noise(0.003);
			m[k] = R[0][k] * field[0] + R[1][k] * field[1] + R[2][k] * field[2] + own[k] + noise(0.6);
		}
		fu_accel(&f, a);
		fu_gyro(&f, v, 0.01);
		if (i % 5 == 0) {
			fu_mag(&f, m, 0.05);
		}
		if (t > 43) {
			double p[4], h = fu_north(&f, p), n = R[0][1] - R[0][2] * R[2][1], e = R[1][1] - R[1][2] * R[2][1];
			double err = fabs(remainder(h - atan2(-e, n) * DEG, 360)), S[3][3];
			fu_matrix(f.q, S);
			double g = acos(fmin(1, S[2][0] * R[2][0] + S[2][1] * R[2][1] + S[2][2] * R[2][2])) * DEG;
			worst = fmax(worst, err);
			tip = fmax(tip, g);
			sure = fu_sure(&f);
		}
	}
	bool ok = tip < 1.5 && (most < 0 ? sure > 25 : worst < most && sure < 25);
	printf("%s %-34s heading off by %5.1f, says %5.1f; tilt off by %.2f; gyro bias off by %.4f\n", ok ? "PASS" : "FAIL", name, worst, sure, tip,
	    fabs(f.bias[0] - gb[0]) + fabs(f.bias[1] - gb[1]) + fabs(f.bias[2] - gb[2]));
	return ok ? 0 : 1;
}

int
main(void)
{
	const double none[3] = { 0, 0, 0 }, big[3] = { 120, -80, 60 }, some[3] = { 20, 10, -15 };
	int bad = 0;
	bad += one("no field of its own, all ways", none, 90, 40, false, 5, false);
	bad += one("strong own field, all ways", big, 90, 40, false, 6, false);
	bad += one("strong own field, flat turns", big, 90, 0, false, 8, false);
	bad += one("strong own field, held upright", big, 60, 30, false, 8, true);
	bad += one("small turns", some, 25, 15, false, 12, false);
	bad += one("known from before, not moved", big, 0, 0, true, 14, false);
	bad += one("not known, not moved: must say so", big, 0, 0, false, -1, false);
	return bad;
}
